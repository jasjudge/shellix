// Accept queues for listening TCP sockets.
//
// iOS caps a listening socket's queue of not yet accepted connections at
// kern.ipc.somaxconn (128), whatever backlog the program asks for, and when
// that queue is full XNU resets new connections. On Linux the backlog a
// program asks for is honored (up to 4096), and a full queue drops the
// handshake so the client tries again. So a burst of connections to a server
// that's busy (300 requests at once to a Node server with backlog 511) lost
// 5-37% of them with ECONNRESET or ETIMEDOUT on the iPhone.
//
// Here one host thread watches the listening TCP sockets with kqueue and
// accepts their connections as soon as they arrive, into a queue as long as
// the backlog the program asked for. The program's accept() takes from that
// queue, and poll/epoll see the socket ready while it isn't empty. When the
// queue is full, the thread stops accepting for that socket and the host's
// own queue fills, as before.

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include "debug.h"
#include "fs/acceptq.h"
#include "fs/fd.h"
#include "fs/poll.h"
#include "fs/sock.h"
#include "kernel/errno.h"
#include "util/sync.h"

#if defined(__APPLE__)
#include <sys/event.h>

#define ACCEPTQ_MAX 4096

struct acceptq_conn {
    int fd;
    struct sockaddr_storage addr;
    socklen_t addr_len;
};

struct acceptq {
    lock_t lock;
    cond_t cond;
    int real_fd;
    unsigned cap, head, count;
    struct acceptq_conn *conns;
    bool armed; // the kqueue reports new connections
    bool closed; // the socket was closed: freed by the last waiter
    unsigned waiters;
    uintptr_t id;
    struct fd *sock; // valid while it's on the list
    struct list link;
};

// The list and the ids keep the thread from using a queue that was freed after
// kevent returned an event for it
static lock_t queues_lock = LOCK_INITIALIZER;
static struct list queues = LIST_INITIALIZER(queues);
static uintptr_t next_id = 1;
static int kq = -1;

static struct acceptq *find(uintptr_t id) {
    struct acceptq *q;
    list_for_each_entry(&queues, q, link) {
        if (q->id == id)
            return q;
    }
    return NULL;
}

static void arm(struct acceptq *q, bool add) {
    struct kevent ev;
    EV_SET(&ev, q->real_fd, EVFILT_READ, (add ? EV_ADD : EV_ENABLE) | EV_DISPATCH, 0, 0, (void *) q->id);
    q->armed = kevent(kq, &ev, 1, NULL, 0, NULL) == 0;
}

static void *acceptq_thread(void *unused) {
    (void) unused;
    pthread_setname_np("accept queues");
    for (;;) {
        struct kevent evs[16];
        int n = kevent(kq, NULL, 0, evs, 16, NULL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            printk("accept queues: kevent: %s\n", strerror(errno));
            return NULL;
        }
        for (int i = 0; i < n; i++) {
            lock(&queues_lock);
            struct acceptq *q = find((uintptr_t) evs[i].udata);
            if (q == NULL) {
                unlock(&queues_lock);
                continue;
            }
            lock(&q->lock);
            q->armed = false; // EV_DISPATCH turned it off
            // ev.data is how many connections are waiting, so accept() can't block
            long pending = evs[i].flags & EV_ERROR ? 0 : (long) evs[i].data;
            bool added = false;
            while (pending-- > 0 && q->count < q->cap) {
                struct acceptq_conn *c = &q->conns[(q->head + q->count) % q->cap];
                c->addr_len = sizeof(c->addr);
                c->fd = accept(q->real_fd, (struct sockaddr *) &c->addr, &c->addr_len);
                if (c->fd < 0)
                    break;
                q->count++;
                added = true;
            }
            if (q->count < q->cap)
                arm(q, false);
            if (added)
                notify(&q->cond);
            unlock(&q->lock);
            // still under queues_lock, so the socket can't be freed meanwhile
            if (added)
                poll_wakeup(q->sock, POLL_READ);
            unlock(&queues_lock);
        }
    }
}

void acceptq_listen(struct fd *sock, int backlog) {
    if ((sock->socket.domain != AF_INET_ && sock->socket.domain != AF_INET6_) ||
            sock->socket.type != SOCK_STREAM_)
        return;
    // Linux takes the backlog up to somaxconn (4096); 0 or less still lets
    // one connection wait
    unsigned cap = backlog < 1 ? 1 : backlog > ACCEPTQ_MAX ? ACCEPTQ_MAX : (unsigned) backlog;

    lock(&queues_lock);
    if (kq < 0) {
        kq = kqueue();
        pthread_t thread;
        if (kq < 0 || pthread_create(&thread, NULL, acceptq_thread, NULL) != 0) {
            if (kq >= 0)
                close(kq);
            kq = -1;
            unlock(&queues_lock);
            return;
        }
        pthread_detach(thread);
    }
    struct acceptq *q = sock->socket.acceptq;
    if (q != NULL) {
        // listen() again changes the backlog
        lock(&q->lock);
        if (cap > q->cap) {
            struct acceptq_conn *conns = malloc(cap * sizeof(*conns));
            if (conns != NULL) {
                for (unsigned i = 0; i < q->count; i++)
                    conns[i] = q->conns[(q->head + i) % q->cap];
                free(q->conns);
                q->conns = conns;
                q->head = 0;
                q->cap = cap;
                if (!q->armed)
                    arm(q, false);
            }
        }
        unlock(&q->lock);
        unlock(&queues_lock);
        return;
    }
    q = calloc(1, sizeof(*q));
    if (q == NULL || (q->conns = malloc(cap * sizeof(*q->conns))) == NULL) {
        free(q);
        unlock(&queues_lock);
        return;
    }
    lock_init(&q->lock);
    cond_init(&q->cond);
    q->real_fd = sock->real_fd;
    q->cap = cap;
    q->id = next_id++;
    q->sock = sock;
    lock(&q->lock);
    arm(q, true);
    bool armed = q->armed;
    unlock(&q->lock);
    if (!armed) {
        // without the thread, accept() goes to the host as before
        free(q->conns);
        free(q);
        unlock(&queues_lock);
        return;
    }
    list_add(&queues, &q->link);
    sock->socket.acceptq = q;
    unlock(&queues_lock);
}

bool acceptq_ready(struct fd *sock) {
    struct acceptq *q = sock->socket.acceptq;
    if (q == NULL)
        return false;
    lock(&q->lock);
    bool ready = q->count > 0;
    unlock(&q->lock);
    return ready;
}

static void acceptq_free(struct acceptq *q) {
    for (unsigned i = 0; i < q->count; i++)
        close(q->conns[(q->head + i) % q->cap].fd);
    free(q->conns);
    cond_destroy(&q->cond);
    free(q);
}

int acceptq_take(struct fd *sock, bool nonblock, struct sockaddr_storage *addr, socklen_t *addr_len) {
    struct acceptq *q = sock->socket.acceptq;
    lock(&q->lock);
    int err = 0;
    while (q->count == 0 && !q->closed) {
        if (nonblock) {
            err = _EAGAIN;
            break;
        }
        q->waiters++;
        err = wait_for(&q->cond, &q->lock, NULL);
        q->waiters--;
        if (err < 0)
            break;
    }
    if (q->closed) {
        bool last = q->waiters == 0;
        unlock(&q->lock);
        if (last)
            acceptq_free(q);
        return _EBADF;
    }
    if (err < 0) {
        unlock(&q->lock);
        return err;
    }
    struct acceptq_conn c = q->conns[q->head];
    q->head = (q->head + 1) % q->cap;
    q->count--;
    if (!q->armed)
        arm(q, false);
    unlock(&q->lock);
    if (addr != NULL) {
        socklen_t len = c.addr_len < *addr_len ? c.addr_len : *addr_len;
        memcpy(addr, &c.addr, len);
        *addr_len = c.addr_len;
    }
    return c.fd;
}

void acceptq_close(struct fd *sock) {
    struct acceptq *q = sock->socket.acceptq;
    if (q == NULL)
        return;
    lock(&queues_lock);
    list_remove(&q->link);
    sock->socket.acceptq = NULL;
    struct kevent ev;
    EV_SET(&ev, q->real_fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    kevent(kq, &ev, 1, NULL, 0, NULL);
    unlock(&queues_lock);
    lock(&q->lock);
    q->closed = true;
    bool waiting = q->waiters > 0;
    notify(&q->cond);
    unlock(&q->lock);
    if (!waiting)
        acceptq_free(q);
}

#else

void acceptq_listen(struct fd *sock, int backlog) { (void) sock, (void) backlog; }
bool acceptq_ready(struct fd *sock) { (void) sock; return false; }
int acceptq_take(struct fd *sock, bool nonblock, struct sockaddr_storage *addr, socklen_t *addr_len) {
    (void) sock, (void) nonblock, (void) addr, (void) addr_len;
    return _EINVAL;
}
void acceptq_close(struct fd *sock) { (void) sock; }

#endif
