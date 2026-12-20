#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <stdbool.h>
#include "fs/proc.h"
#include "fs/netlink.h"
#include "fs/fd.h"
#include "fs/sock.h"
#include "kernel/task.h"

// /proc/net/dev - one line per interface the host has, with the host's own
// counters. The same snapshot answers RTM_GETLINK (fs/netlink.c), so `ip
// link`, getifaddrs() and this file name the same interfaces.
static int proc_show_net_dev(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "Inter-|   Receive                                                |  Transmit\n");
    proc_printf(buf, " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n");

    struct netlink_host_link *links;
    struct netlink_host_addr *addrs;
    size_t n_links, n_addrs;
    netlink_host_snapshot(&links, &n_links, &addrs, &n_addrs);
    for (size_t i = 0; i < n_links; i++) {
        const struct netlink_host_link *l = &links[i];
        proc_printf(buf, "%6s: %7llu %7llu %4llu %4llu    0     0          0 %9llu",
                    l->name, (unsigned long long) l->rx_bytes, (unsigned long long) l->rx_packets,
                    (unsigned long long) l->rx_errs, (unsigned long long) l->rx_drop,
                    (unsigned long long) l->rx_multicast);
        proc_printf(buf, " %8llu %7llu %4llu    0    0 %5llu       0          0\n",
                    (unsigned long long) l->tx_bytes, (unsigned long long) l->tx_packets,
                    (unsigned long long) l->tx_errs, (unsigned long long) l->collisions);
    }
    netlink_host_free(links, addrs);
    return 0;
}

// /proc/net/if_inet6 - the host's IPv6 addresses, in Linux's format:
// address ifindex prefixlen scope flags name
static int proc_show_net_if_inet6(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct netlink_host_link *links;
    struct netlink_host_addr *addrs;
    size_t n_links, n_addrs;
    netlink_host_snapshot(&links, &n_links, &addrs, &n_addrs);
    for (size_t i = 0; i < n_addrs; i++) {
        const struct netlink_host_addr *a = &addrs[i];
        if (a->family != 10)
            continue;
        for (int b = 0; b < 16; b++)
            proc_printf(buf, "%02x", a->local[b]);
        // Linux's scope byte here: 0x10 host, 0x20 link, 0x00 global.
        unsigned scope = a->scope == 254 ? 0x10 : a->scope == 253 ? 0x20 : 0x00;
        proc_printf(buf, " %02x %02x %02x 80 %8s\n", a->index & 0xff, a->prefixlen, scope, a->name);
    }
    netlink_host_free(links, addrs);
    return 0;
}

// There is deliberately no /proc/net/route: the host's routing table is not
// available to us, and a made-up one would be read as the truth.

// The sockets that programs in here have open, with a reference to each

struct sock_list {
    struct fd **socks;
    size_t count, capacity;
};

static void sock_list_add(struct sock_list *list, struct fd *sock) {
    for (size_t i = 0; i < list->count; i++)
        if (list->socks[i] == sock)
            return; // also open in another process
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2 : 16;
        struct fd **socks = realloc(list->socks, capacity * sizeof(*socks));
        if (socks == NULL)
            return;
        list->socks = socks;
        list->capacity = capacity;
    }
    list->socks[list->count++] = fd_retain(sock);
}

static struct sock_list sock_list_get(int domain, int type) {
    struct sock_list list = {};
    for (pid_t_ pid = 1; pid <= MAX_PID; pid++) {
        // Same as for /proc/pid/fd: don't hold pids_lock and files->lock at the same time
        lock(&pids_lock);
        struct task *task = pid_get_task(pid);
        struct fdtable *files = NULL;
        if (task != NULL && !task->exiting && task->group != NULL && task_is_leader(task))
            files = task->files;
        if (files != NULL)
            files->refcount++;
        unlock(&pids_lock);
        if (files == NULL)
            continue;
        lock(&files->lock);
        for (unsigned f = 0; f < files->size; f++) {
            struct fd *fd = files->files[f];
            if (fd != NULL && fd->ops == &socket_fdops && fd->socket.domain == domain &&
                    (type == 0 || fd->socket.type == type))
                sock_list_add(&list, fd);
        }
        unlock(&files->lock);
        fdtable_release(files);
    }
    return list;
}

static void sock_list_free(struct sock_list *list) {
    for (size_t i = 0; i < list->count; i++)
        fd_close(list->socks[i]);
    free(list->socks);
}

// The numbers Linux uses for the state of a connection
enum { ESTABLISHED_ = 1, CLOSED_ = 7, LISTEN_ = 10 };

static int inet_sock_state(struct fd *sock) {
    int listening = 0;
    socklen_t size = sizeof(listening);
    if (getsockopt(sock->real_fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &size) == 0 && listening)
        return LISTEN_;
#if __APPLE__
    struct tcp_connection_info info;
    size = sizeof(info);
    if (sock->socket.type == SOCK_STREAM_ && getsockopt(sock->real_fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &size) == 0) {
        static const uint8_t states[] = {CLOSED_, LISTEN_, 2, 3, ESTABLISHED_, 8, 4, 11, 9, 5, 6};
        if (info.tcpi_state < sizeof(states))
            return states[info.tcpi_state];
    }
#endif
    struct sockaddr_storage peer;
    size = sizeof(peer);
    return getpeername(sock->real_fd, (void *) &peer, &size) == 0 ? ESTABLISHED_ : CLOSED_;
}

// Returns the port
static unsigned show_inet_address(struct proc_data *buf, struct sockaddr_storage *address, int domain) {
    uint32_t words[4] = {};
    int count = domain == AF_INET6_ ? 4 : 1;
    unsigned port = 0;
    if (address->ss_family == AF_INET) {
        struct sockaddr_in *in = (void *) address;
        memcpy(&words[count - 1], &in->sin_addr, 4);
        if (count == 4)
            words[2] = htonl(0xffff);
        port = ntohs(in->sin_port);
    } else if (address->ss_family == AF_INET6 && count == 4) {
        struct sockaddr_in6 *in6 = (void *) address;
        memcpy(words, &in6->sin6_addr, 16);
        port = ntohs(in6->sin6_port);
    }
    for (int i = 0; i < count; i++)
        proc_printf(buf, "%08X", words[i]);
    proc_printf(buf, ":%04X ", port);
    return port;
}

static int show_inet_sockets(struct proc_data *buf, int domain, int type) {
    int width = domain == AF_INET6_ ? 37 : 13;
    proc_printf(buf, "  sl  %-*s %-*s st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n",
            width, "local_address", width, "rem_address");
    struct sock_list list = sock_list_get(domain, type);
    int line = 0;
    for (size_t i = 0; i < list.count; i++) {
        struct fd *sock = list.socks[i];
        struct sockaddr_storage local = {}, remote = {};
        socklen_t size = sizeof(local);
        if (getsockname(sock->real_fd, (void *) &local, &size) < 0)
            continue;
        // Linux doesn't show the ones without a port either
        unsigned port = local.ss_family == AF_INET6 ? ((struct sockaddr_in6 *) &local)->sin6_port :
            local.ss_family == AF_INET ? ((struct sockaddr_in *) &local)->sin_port : 0;
        if (port == 0)
            continue;
        size = sizeof(remote);
        if (getpeername(sock->real_fd, (void *) &remote, &size) < 0)
            remote = (struct sockaddr_storage) {};
        proc_printf(buf, "%4d: ", line++);
        show_inet_address(buf, &local, domain);
        show_inet_address(buf, &remote, domain);
        proc_printf(buf, "%02X 00000000:00000000 00:00000000 00000000 %5d %8d %lu 1 0000000000000000\n",
                inet_sock_state(sock), sock->stat.uid, 0, (unsigned long) sock->stat.inode);
    }
    sock_list_free(&list);
    return 0;
}

static int proc_show_net_tcp(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    return show_inet_sockets(buf, AF_INET_, SOCK_STREAM_);
}
static int proc_show_net_tcp6(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    return show_inet_sockets(buf, AF_INET6_, SOCK_STREAM_);
}
static int proc_show_net_udp(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    return show_inet_sockets(buf, AF_INET_, SOCK_DGRAM_);
}
static int proc_show_net_udp6(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    return show_inet_sockets(buf, AF_INET6_, SOCK_DGRAM_);
}

static int proc_show_net_unix(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "Num       RefCount Protocol Flags    Type St Inode Path\n");
    struct sock_list list = sock_list_get(AF_LOCAL_, 0);
    for (size_t i = 0; i < list.count; i++) {
        struct fd *sock = list.socks[i];
        int state = inet_sock_state(sock);
        proc_printf(buf, "0000000000000000: %08X %08X %08X %04X %02X %5lu", 2, 0, state == LISTEN_ ? 0x10000 : 0,
                sock->socket.type, state == ESTABLISHED_ ? 3 : 1, (unsigned long) sock->stat.inode);
        size_t len = sock->socket.unix_name_len;
        if (len > 0) {
            const char *name = sock->socket.unix_name;
            // The names that aren't files start with a null byte
            proc_printf(buf, name[0] == '\0' ? " @%.*s" : " %.*s", (int) (name[0] == '\0' ? len - 1 : len),
                    name[0] == '\0' ? name + 1 : name);
        }
        proc_printf(buf, "\n");
    }
    sock_list_free(&list);
    return 0;
}

// /proc/net directory entries
// Exported /proc/net directory entry
struct proc_children proc_net_children = PROC_CHILDREN({
    {"dev", .show = proc_show_net_dev},
    {"if_inet6", .show = proc_show_net_if_inet6},
    {"tcp", .show = proc_show_net_tcp},
    {"tcp6", .show = proc_show_net_tcp6},
    {"udp", .show = proc_show_net_udp},
    {"udp6", .show = proc_show_net_udp6},
    {"unix", .show = proc_show_net_unix},
});
