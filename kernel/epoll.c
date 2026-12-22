#include <sys/stat.h>
#include "kernel/calls.h"
#include "fs/poll.h"

static struct fd_ops epoll_ops;

fd_t sys_epoll_create(int_t flags) {
    STRACE("epoll_create(%#x)", flags);
    if (flags & ~(O_CLOEXEC_))
        return _EINVAL;

    struct fd *fd = adhoc_fd_create(&epoll_ops);
    if (fd == NULL)
        return _ENOMEM;
    struct poll *poll = poll_create();
    if (IS_ERR(poll))
        return PTR_ERR(poll);
    fd->epollfd.poll = poll;
    return f_install(fd, flags);
}
fd_t sys_epoll_create0(void) {
    return sys_epoll_create(0);
}

struct epoll_event_ {
    uint32_t events;
    uint32_t __pad;
    uint64_t data;
}
;

#define EPOLL_CTL_ADD_ 1
#define EPOLL_CTL_DEL_ 2
#define EPOLL_CTL_MOD_ 3
#define EPOLLET_ (1 << 31)
#define EPOLLONESHOT_ (1 << 30)

static int epoll_ctl_held(struct fd *epoll, int_t op, struct fd *fd, fd_t f, addr_t event_addr);

int_t sys_epoll_ctl(fd_t epoll_f, int_t op, fd_t f, addr_t event_addr) {
    STRACE("epoll_ctl(%d, %d, %d, %#x)", epoll_f, op, f, event_addr);
    // [T-shellix-poll-member-race] Both fds are held for the whole call: a
    // concurrent close() of either number used to free the epoll set (or the
    // member) while this call was adding to it.
    struct fd *epoll = f_get_retained(epoll_f);
    if (epoll == NULL)
        return _EBADF;
    if (epoll->ops != &epoll_ops) {
        fd_close(epoll);
        return _EINVAL;
    }
    struct fd *fd = f_get_retained(f);
    if (fd == NULL) {
        fd_close(epoll);
        return _EBADF;
    }
    int err = epoll_ctl_held(epoll, op, fd, f, event_addr);
    fd_close(fd);
    fd_close(epoll);
    return err;
}

static int epoll_ctl_held(struct fd *epoll, int_t op, struct fd *fd, fd_t f, addr_t event_addr) {
    // Regular files (and directories) are not pollable: they are always
    // "ready", so Linux rejects adding them to an epoll set with EPERM. Shellix
    // used to accept them, which makes bun's fs.WriteStream take its polling
    // path (instead of the EPERM fallback) and then throw EEXIST on the second
    // registration of the same fd. Match Linux and reject with EPERM.
    if (op == EPOLL_CTL_ADD_ && (S_ISREG(fd->type) || S_ISDIR(fd->type)))
        return _EPERM;

    if (op == EPOLL_CTL_DEL_)
        return poll_del_fd(epoll->epollfd.poll, fd, f);

    struct epoll_event_ event;
    if (user_get(event_addr, event))
        return _EFAULT;
    STRACE(" {events: %#x, data: %#x}", event.events, event.data);
    // Linux always reports errors and hangups, even with no events asked for.
    // Without these the host wasn't told to watch the fd at all, and a reset
    // connection was only seen by the once-a-second recheck.
    event.events |= POLL_ERR | POLL_HUP;

    if (op == EPOLL_CTL_ADD_) {
        if (poll_has_fd(epoll->epollfd.poll, fd, f))
            return _EEXIST;
        return poll_add_fd(epoll->epollfd.poll, fd, f, event.events, (union poll_fd_info) event.data);
    } else {
        return poll_mod_fd(epoll->epollfd.poll, fd, f, event.events, (union poll_fd_info) event.data);
    }
}

struct epoll_context {
    struct epoll_event_ *events;
    int n;
    int max_events;
};

static int epoll_callback(void *context, int types, union poll_fd_info info) {
    struct epoll_context *c = context;
    if (c->n >= c->max_events)
        return 0;
    c->events[c->n++] = (struct epoll_event_) {.events = types, .data = info.num};
    return 1;
}

static int epoll_wait_held(struct fd *epoll, addr_t events_addr, int_t max_events, struct timespec *timeout);

// Waits forever if timeout is NULL
static int_t do_epoll_wait(fd_t epoll_f, addr_t events_addr, int_t max_events, struct timespec *timeout) {
    // [T-shellix-poll-member-race] Held across the wait: poll_wait() drops
    // poll->lock while it sleeps, and a close(epfd) from another thread then
    // freed the set under the sleeper, which woke up writing into it.
    struct fd *epoll = f_get_retained(epoll_f);
    if (epoll == NULL)
        return _EBADF;
    int res = epoll->ops == &epoll_ops
        ? epoll_wait_held(epoll, events_addr, max_events, timeout)
        : _EINVAL;
    fd_close(epoll);
    return res;
}

int_t sys_epoll_wait(fd_t epoll_f, addr_t events_addr, int_t max_events, int_t timeout) {
    STRACE("epoll_wait(%d, %#x, %d, %d)", epoll_f, events_addr, max_events, timeout);
    struct timespec timeout_ts = {.tv_sec = timeout / 1000, .tv_nsec = (timeout % 1000) * 1000000};
    return do_epoll_wait(epoll_f, events_addr, max_events, timeout < 0 ? NULL : &timeout_ts);
}

static int epoll_wait_held(struct fd *epoll, addr_t events_addr, int_t max_events, struct timespec *timeout) {
    if (max_events <= 0)
        return _EINVAL;
    struct epoll_event_ events[max_events];

    struct epoll_context context = {.events = events, .n = 0, .max_events = max_events};
    STRACE("...\n");
    { extern char *getenv(const char *);
      static addr_t wa = 1;
      if (wa == 1) { const char *e = getenv("SHELLIX_EPOLL_WATCH_MUTEX"); wa = e ? strtoull(e,NULL,16) : 0; }
      if (wa) {
          dword_t mv = 0; dword_t *vp = mem_ptr(current->mem, wa, MEM_READ); if (vp) mv = *vp;
          if (mv != 0) {  // only log when the watched mutex is held
              fprintf(stderr, "[epoll] pid=%d enters epoll_wait timeout=%ld while mutex 0x%llx = 0x%x; members:\n",
                      current->pid, timeout ? timeout->tv_sec : -1L, (unsigned long long)wa, mv);
              extern void poll_dump_members(struct poll *p);
              poll_dump_members(epoll->epollfd.poll);
          }
      } }
    int res = poll_wait(epoll->epollfd.poll, epoll_callback, &context, timeout);
    STRACE("%d end epoll_wait", current->pid);
    if (res >= 0) {
        for (int i = 0; i < res; i++) {
            STRACE(" {events: %#x, data: %#x}", events[i].events, events[i].data);
        }
        if (user_write(events_addr, events, sizeof(struct epoll_event_) * res))
            return _EFAULT;
    } else if (res != _EINTR) {
        // Host-level errors from kqueue/kevent should not propagate to the guest
        // as unexpected errnos. libuv asserts that epoll_pwait only fails with
        // EINTR; anything else (EBADF from kqueue race, etc.) crashes the guest.
        // Convert to EINTR so the guest's event loop retries gracefully.
        printk("epoll_wait: converting error %d to EINTR (pid=%d)\n", res, current->pid);
        res = _EINTR;
    }
    return res;
}

int_t sys_epoll_pwait(fd_t epoll_f, addr_t events_addr, int_t max_events, int_t timeout, addr_t sigmask_addr, dword_t sigsetsize) {
    sigset_t_ mask;
    if (sigmask_addr != 0) {
        int err = user_get_sigset(sigmask_addr, sigsetsize, &mask);
        if (err)
            return err;
        sigmask_set_temp(mask);
    }

    return sys_epoll_wait(epoll_f, events_addr, max_events, timeout);
}

int_t sys_epoll_pwait2(fd_t epoll_f, addr_t events_addr, int_t max_events, addr_t timeout_addr, addr_t sigmask_addr, dword_t sigsetsize) {
    STRACE("epoll_pwait2(%d, %#x, %d, %#x, %#x)", epoll_f, events_addr, max_events, timeout_addr, sigmask_addr);
    struct timespec timeout;
    if (timeout_addr != 0) {
        struct timespec_ user_timeout;
        if (user_get(timeout_addr, user_timeout))
            return _EFAULT;
        if (user_timeout.sec < 0 || user_timeout.nsec < 0 || user_timeout.nsec >= 1000000000)
            return _EINVAL;
        timeout.tv_sec = user_timeout.sec;
        timeout.tv_nsec = user_timeout.nsec;
    }
    if (sigmask_addr != 0) {
        sigset_t_ mask;
        int err = user_get_sigset(sigmask_addr, sigsetsize, &mask);
        if (err)
            return err;
        sigmask_set_temp(mask);
    }
    return do_epoll_wait(epoll_f, events_addr, max_events, timeout_addr != 0 ? &timeout : NULL);
}

static int epoll_close(struct fd *fd) {
    poll_destroy(fd->epollfd.poll);
    return 0;
}

// For kcmp(KCMP_EPOLL_TFD): the file that was registered in this epoll set
// with fd number tfd, the toff-th one if there are several. Only the pointer
// can be used, because nothing keeps the file open.
int epoll_find_target(struct fd *epoll, int tfd, unsigned toff, struct fd **target) {
    if (epoll->ops != &epoll_ops)
        return _EINVAL;
    struct poll *poll = epoll->epollfd.poll;
    int err = _ENOENT;
    lock(&poll->lock);
    struct poll_fd *poll_fd;
    list_for_each_entry(&poll->poll_fds, poll_fd, fds) {
        if (poll_fd->fd_no == tfd && toff-- == 0) {
            *target = poll_fd->fd;
            err = 0;
            break;
        }
    }
    unlock(&poll->lock);
    return err;
}

static struct fd_ops epoll_ops = {
    .close = epoll_close,
};
