#include <string.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/inotify.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/path.h"
#include "fs/poll.h"

// Watches are found by filesystem and inode number. They don't hold a reference to either: like on Linux, a watch doesn't
// keep a deleted file around, and it ends when the filesystem is unmounted.
//
// Changes are only seen when they're made by programs in Shellix.

#define IN_CLOEXEC_ O_CLOEXEC_
#define IN_NONBLOCK_ O_NONBLOCK_

#define IN_UNMOUNT_ 0x2000
#define IN_Q_OVERFLOW_ 0x4000
#define IN_IGNORED_ 0x8000
#define IN_ONLYDIR_ 0x01000000
#define IN_DONT_FOLLOW_ 0x02000000
#define IN_EXCL_UNLINK_ 0x04000000
#define IN_MASK_CREATE_ 0x10000000
#define IN_MASK_ADD_ 0x20000000
#define IN_ONESHOT_ 0x80000000
#define IN_FLAGS_ (IN_ONLYDIR_|IN_DONT_FOLLOW_|IN_EXCL_UNLINK_|IN_MASK_CREATE_|IN_MASK_ADD_|IN_ONESHOT_)

// The same numbers as in /proc/sys/fs/inotify
#define MAX_QUEUED_EVENTS 16384
#define MAX_USER_WATCHES 65536

static struct fd_ops inotify_ops;

struct inotify_event_ {
    sdword_t wd;
    dword_t mask;
    dword_t cookie;
    dword_t len;
};

struct queued_event {
    struct list queue;
    struct inotify_event_ event; // len includes the padding
    char name[];
};

struct watch {
    struct list bucket;
    struct list watches; // of the same inotify fd
    struct fd *fd;
    int wd;
    dword_t mask;
    struct mount *mount;
    ino_t inode;
    bool deleted; // the last name is gone, but something still has it open
};

// Protects the watches. Taken before fd->lock, which protects the queue. Don't call into a filesystem with it.
static lock_t watches_lock = LOCK_INITIALIZER;
#define WATCH_BUCKETS 1024
static struct list watch_buckets[WATCH_BUCKETS];
static unsigned watch_count;
// Everything that any watch asked for, so it costs nothing when nobody is watching
static _Atomic dword_t watched_events;
static __thread bool quiet;

static struct list *watch_bucket(ino_t inode) {
    struct list *bucket = &watch_buckets[inode % WATCH_BUCKETS];
    if (list_null(bucket))
        list_init(bucket);
    return bucket;
}

bool inotify_wanted(dword_t events) {
    return (atomic_load_explicit(&watched_events, memory_order_relaxed) & events) != 0 && !quiet;
}

void inotify_set_quiet(bool is_quiet) {
    quiet = is_quiet;
}

static void queue_event(struct fd *fd, int wd, dword_t mask, dword_t cookie, const char *name) {
    size_t name_len = name != NULL ? strlen(name) : 0;
    size_t len = name_len != 0 ? (name_len / sizeof(struct inotify_event_) + 1) * sizeof(struct inotify_event_) : 0;

    lock(&fd->lock);
    if (fd->inotify.count >= MAX_QUEUED_EVENTS) {
        if (fd->inotify.count > MAX_QUEUED_EVENTS) {
            unlock(&fd->lock);
            return;
        }
        wd = -1;
        mask = IN_Q_OVERFLOW_;
        cookie = 0;
        len = 0;
    }
    if (!list_empty(&fd->inotify.events)) {
        // The same thing twice in a row is only reported once
        struct queued_event *last = list_entry(fd->inotify.events.prev, struct queued_event, queue);
        if (last->event.wd == wd && last->event.mask == mask && last->event.cookie == cookie && last->event.len == len &&
                (len == 0 || strcmp(last->name, name) == 0)) {
            unlock(&fd->lock);
            return;
        }
    }
    struct queued_event *event = calloc(1, sizeof(struct queued_event) + len);
    if (event == NULL) {
        unlock(&fd->lock);
        return;
    }
    event->event = (struct inotify_event_) {.wd = wd, .mask = mask, .cookie = cookie, .len = len};
    if (len != 0)
        memcpy(event->name, name, name_len);
    list_add_tail(&fd->inotify.events, &event->queue);
    fd->inotify.count++;
    fd->inotify.bytes += sizeof(struct inotify_event_) + len;
    notify(&fd->cond);
    unlock(&fd->lock);
    poll_wakeup(fd, POLL_READ);
}

static void watch_free(struct watch *watch) {
    list_remove(&watch->bucket);
    list_remove(&watch->watches);
    free(watch);
    if (--watch_count == 0)
        atomic_store(&watched_events, 0);
}

static void watch_end(struct watch *watch) {
    queue_event(watch->fd, watch->wd, IN_IGNORED_, 0, NULL);
    watch_free(watch);
}

static void notify_inode(struct mount *mount, ino_t inode, dword_t events, dword_t cookie, const char *name) {
    lock(&watches_lock);
    struct watch *watch, *tmp;
    list_for_each_entry_safe(watch_bucket(inode), watch, tmp, bucket) {
        if (watch->inode != inode || watch->mount != mount || !(watch->mask & events & IN_ALL_EVENTS_))
            continue;
        queue_event(watch->fd, watch->wd, events, cookie, name);
        if (watch->mask & IN_ONESHOT_)
            watch_end(watch);
    }
    unlock(&watches_lock);
}

// The folder a path is in. Returns false if it's the top of the mount.
static bool find_parent(struct mount *mount, const char *path, ino_t *inode, const char **name) {
    const char *slash = strrchr(path, '/');
    if (slash == NULL || slash[1] == '\0')
        return false;
    char parent[MAX_PATH];
    memcpy(parent, path, slash - path);
    parent[slash - path] = '\0';
    struct statbuf stat;
    if (mount->fs->stat(mount, parent, &stat) < 0)
        return false;
    *inode = stat.inode;
    *name = slash + 1;
    return true;
}

void inotify_name_event(struct mount *mount, const char *path, dword_t events, dword_t cookie) {
    if (!inotify_wanted(events))
        return;
    ino_t parent;
    const char *name;
    if (find_parent(mount, path, &parent, &name))
        notify_inode(mount, parent, events, cookie, name);
}

void inotify_path_event(struct mount *mount, const char *path, dword_t events) {
    if (!inotify_wanted(events))
        return;
    struct statbuf stat;
    if (mount->fs->stat(mount, path, &stat) < 0)
        return;
    if (S_ISDIR(stat.mode))
        events |= IN_ISDIR_;
    inotify_name_event(mount, path, events, 0);
    notify_inode(mount, stat.inode, events, 0, NULL);
}

void inotify_fd_event(struct fd *fd, dword_t events) {
    if (!inotify_wanted(events) || fd->inode == NULL || fd->no_events)
        return;
    if (S_ISDIR(fd->type))
        events |= IN_ISDIR_;
    char path[MAX_PATH + 1];
    if (fd->mount->fs->getpath(fd, path) >= 0)
        inotify_name_event(fd->mount, path, events, 0);
    notify_inode(fd->mount, fd->inode->number, events, 0, NULL);
}

bool inotify_before_change(struct mount *mount, const char *path, struct statbuf *stat) {
    return inotify_wanted(~0u) && mount->fs->stat(mount, path, stat) >= 0;
}

static void end_deleted(struct mount *mount, ino_t inode) {
    lock(&watches_lock);
    struct watch *watch, *tmp;
    list_for_each_entry_safe(watch_bucket(inode), watch, tmp, bucket) {
        if (watch->inode != inode || watch->mount != mount || !watch->deleted)
            continue;
        if (watch->mask & IN_DELETE_SELF_)
            queue_event(watch->fd, watch->wd, IN_DELETE_SELF_, 0, NULL);
        watch_end(watch);
    }
    unlock(&watches_lock);
}

void inotify_unlinked(struct mount *mount, const struct statbuf *stat) {
    if (!S_ISDIR(stat->mode)) {
        notify_inode(mount, stat->inode, IN_ATTRIB_, 0, NULL);
        if (stat->nlink > 1)
            return;
    }
    lock(&watches_lock);
    struct watch *watch;
    list_for_each_entry(watch_bucket(stat->inode), watch, bucket) {
        if (watch->inode == stat->inode && watch->mount == mount)
            watch->deleted = true;
    }
    unlock(&watches_lock);
    // Otherwise it's when the last one closes it
    if (!inode_is_open(mount, stat->inode))
        end_deleted(mount, stat->inode);
}

void inotify_inode_closed(struct mount *mount, ino_t inode) {
    if (atomic_load_explicit(&watched_events, memory_order_relaxed) != 0)
        end_deleted(mount, inode);
}

void inotify_renamed(struct mount *mount, const char *src, const char *dst, const struct statbuf *stat,
        const struct statbuf *replaced, bool exchange) {
    static _Atomic dword_t last_cookie = 0;
    if (replaced != NULL && replaced->inode == stat->inode)
        return; // two names of the same file, so nothing happened
    dword_t cookie = ++last_cookie;
    dword_t dir = S_ISDIR(stat->mode) ? IN_ISDIR_ : 0;
    inotify_name_event(mount, src, IN_MOVED_FROM_ | dir, cookie);
    inotify_name_event(mount, dst, IN_MOVED_TO_ | dir, cookie);
    notify_inode(mount, stat->inode, IN_MOVE_SELF_ | dir, 0, NULL);
    if (replaced == NULL)
        return;
    if (!exchange) {
        inotify_unlinked(mount, replaced);
        return;
    }
    cookie = ++last_cookie;
    dir = S_ISDIR(replaced->mode) ? IN_ISDIR_ : 0;
    inotify_name_event(mount, dst, IN_MOVED_FROM_ | dir, cookie);
    inotify_name_event(mount, src, IN_MOVED_TO_ | dir, cookie);
    notify_inode(mount, replaced->inode, IN_MOVE_SELF_ | dir, 0, NULL);
}

void inotify_unmounted(struct mount *mount) {
    lock(&watches_lock);
    if (watch_count != 0) {
        for (unsigned i = 0; i < WATCH_BUCKETS; i++) {
            struct watch *watch, *tmp;
            list_for_each_entry_safe(watch_bucket(i), watch, tmp, bucket) {
                if (watch->mount != mount)
                    continue;
                queue_event(watch->fd, watch->wd, IN_UNMOUNT_, 0, NULL);
                watch_end(watch);
            }
        }
    }
    unlock(&watches_lock);
}

fd_t sys_inotify_init1(int_t flags) {
    STRACE("inotify_init1(%#x)", flags);
    if (flags & ~(IN_CLOEXEC_|IN_NONBLOCK_))
        return _EINVAL;

    struct fd *fd = adhoc_fd_create(&inotify_ops);
    if (fd == NULL)
        return _ENOMEM;
    list_init(&fd->inotify.watches);
    list_init(&fd->inotify.events);
    fd->inotify.last_wd = 0;
    fd->inotify.count = 0;
    fd->inotify.bytes = 0;
    return f_install(fd, flags);
}

fd_t sys_inotify_init(void) {
    return sys_inotify_init1(0);
}

static int add_watch(struct fd *fd, struct mount *mount, ino_t inode, dword_t mask) {
    lock(&watches_lock);
    int res;
    struct watch *watch;
    bool found = false;
    list_for_each_entry(watch_bucket(inode), watch, bucket) {
        if (watch->fd == fd && watch->inode == inode && watch->mount == mount && !watch->deleted) {
            found = true;
            break;
        }
    }
    if (found) {
        res = _EEXIST;
        if (mask & IN_MASK_CREATE_)
            goto out;
        watch->mask = mask & IN_MASK_ADD_ ? watch->mask | mask : mask;
    } else {
        res = _ENOSPC;
        if (watch_count >= MAX_USER_WATCHES)
            goto out;
        res = _ENOMEM;
        watch = malloc(sizeof(struct watch));
        if (watch == NULL)
            goto out;
        *watch = (struct watch) {.fd = fd, .wd = ++fd->inotify.last_wd, .mask = mask, .mount = mount, .inode = inode};
        list_add(watch_bucket(inode), &watch->bucket);
        list_add(&fd->inotify.watches, &watch->watches);
        watch_count++;
    }
    // IN_IGNORED is sent no matter what, so this can't be 0
    atomic_fetch_or(&watched_events, (mask & IN_ALL_EVENTS_) | IN_IGNORED_);
    res = watch->wd;
out:
    unlock(&watches_lock);
    return res;
}

int_t sys_inotify_add_watch(fd_t inotify_f, addr_t path_addr, uint_t mask) {
    char path_raw[MAX_PATH];
    if (user_read_string(path_addr, path_raw, sizeof(path_raw)))
        return _EFAULT;
    STRACE("inotify_add_watch(%d, \"%s\", %#x)", inotify_f, path_raw, mask);
    if (!(mask & IN_ALL_EVENTS_) || (mask & IN_MASK_ADD_ && mask & IN_MASK_CREATE_))
        return _EINVAL;
    struct fd *fd = f_get_retained(inotify_f);
    if (fd == NULL)
        return _EBADF;
    int err = _EINVAL;
    if (fd->ops != &inotify_ops)
        goto out;

    char path[MAX_PATH];
    err = path_normalize(AT_PWD, path_raw, path, mask & IN_DONT_FOLLOW_ ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW);
    if (err < 0)
        goto out;
    struct mount *mount = find_mount_and_trim_path(path);
    struct statbuf stat = {};
    err = mount->fs->stat(mount, path, &stat);
    if (err >= 0)
        err = access_check(&stat, AC_R);
    if (err >= 0 && mask & IN_ONLYDIR_ && !S_ISDIR(stat.mode))
        err = _ENOTDIR;
    if (err >= 0)
        err = add_watch(fd, mount, stat.inode, mask & (IN_ALL_EVENTS_ | IN_FLAGS_));
    mount_release(mount);
out:
    fd_close(fd);
    return err;
}

int_t sys_inotify_rm_watch(fd_t inotify_f, int_t wd) {
    STRACE("inotify_rm_watch(%d, %d)", inotify_f, wd);
    struct fd *fd = f_get_retained(inotify_f);
    if (fd == NULL)
        return _EBADF;
    int err = _EINVAL;
    if (fd->ops == &inotify_ops) {
        lock(&watches_lock);
        struct watch *watch, *tmp;
        list_for_each_entry_safe(&fd->inotify.watches, watch, tmp, watches) {
            if (watch->wd == wd) {
                watch_end(watch);
                err = 0;
                break;
            }
        }
        unlock(&watches_lock);
    }
    fd_close(fd);
    return err;
}

static ssize_t inotify_read(struct fd *fd, void *buf, size_t bufsize) {
    lock(&fd->lock);
    while (list_empty(&fd->inotify.events)) {
        if (fd->flags & O_NONBLOCK_) {
            unlock(&fd->lock);
            return _EAGAIN;
        }
        if (wait_for(&fd->cond, &fd->lock, NULL)) {
            unlock(&fd->lock);
            return _EINTR;
        }
    }

    size_t done = 0;
    struct queued_event *event, *tmp;
    list_for_each_entry_safe(&fd->inotify.events, event, tmp, queue) {
        size_t size = sizeof(struct inotify_event_) + event->event.len;
        if (size > bufsize - done)
            break;
        memcpy((char *) buf + done, &event->event, sizeof(struct inotify_event_));
        memcpy((char *) buf + done + sizeof(struct inotify_event_), event->name, event->event.len);
        done += size;
        list_remove(&event->queue);
        free(event);
        fd->inotify.count--;
        fd->inotify.bytes -= size;
    }
    unlock(&fd->lock);
    return done == 0 ? _EINVAL : (ssize_t) done;
}

static int inotify_poll(struct fd *fd) {
    lock(&fd->lock);
    int types = list_empty(&fd->inotify.events) ? 0 : POLL_READ;
    unlock(&fd->lock);
    return types;
}

#define FIONREAD_ 0x541b
static ssize_t inotify_ioctl_size(int cmd) {
    return cmd == FIONREAD_ ? (ssize_t) sizeof(dword_t) : -1;
}

static int inotify_ioctl(struct fd *fd, int UNUSED(cmd), void *arg) {
    lock(&fd->lock);
    *(dword_t *) arg = fd->inotify.bytes;
    unlock(&fd->lock);
    return 0;
}

static int inotify_close(struct fd *fd) {
    lock(&watches_lock);
    struct watch *watch, *tmp_watch;
    list_for_each_entry_safe(&fd->inotify.watches, watch, tmp_watch, watches) {
        watch_free(watch);
    }
    unlock(&watches_lock);
    struct queued_event *event, *tmp_event;
    list_for_each_entry_safe(&fd->inotify.events, event, tmp_event, queue) {
        list_remove(&event->queue);
        free(event);
    }
    return 0;
}

static struct fd_ops inotify_ops = {
    .read = inotify_read,
    .poll = inotify_poll,
    .ioctl_size = inotify_ioctl_size,
    .ioctl = inotify_ioctl,
    .close = inotify_close,
};
