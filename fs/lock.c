#include <limits.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/inode.h"

static bool file_locks_overlap(struct file_lock *a, struct file_lock *b) {
    return a->end >= b->start && b->end >= a->start;
}

static bool file_locks_conflict(struct file_lock *a, struct file_lock *b) {
    if (a->owner == b->owner)
        return false;
    if (!file_locks_overlap(a, b))
        return false;
    // write locks are incompatible with other types of locks
    if (a->type == F_WRLCK_ || b->type == F_WRLCK_)
        return true;
    return false;
}

static bool file_locks_adjacent(struct file_lock *a, struct file_lock *b) {
    return a->end == b->start - 1 || b->end == a->start - 1;
}

static struct file_lock *file_lock_test(struct inode_data *inode, struct file_lock *request) {
    struct file_lock *lock;
    list_for_each_entry(&inode->posix_locks, lock, locks) {
        if (file_locks_conflict(lock, request))
            return lock;
    }
    return NULL;
}

static struct file_lock *file_lock_copy(struct file_lock *request) {
    struct file_lock *lock = malloc(sizeof(struct file_lock));
    lock->start = request->start;
    lock->end = request->end;
    lock->type = request->type;
    lock->owner = request->owner;
    lock->pid = request->pid;
    list_init(&lock->locks);
    return lock;
}

static void file_lock_delete(struct file_lock *lock) {
    list_remove(&lock->locks);
    free(lock);
}

// Deadlock detection for F_SETLKW, like Linux's posix_locks_deadlock. Every
// process sleeping in F_SETLKW is listed here with the owner of the lock it
// waits for. Before sleeping, a request follows that chain: if it comes back
// to the requester (A waits for B, B waits for A, on any files), sleeping
// would never end, so the request gets EDEADLK instead. Only process locks
// take part: OFD locks belong to open files, not to a waiting process, so
// Linux leaves them out too.
struct lock_waiter {
    struct list waiters;
    void *owner;
    void *blocker; // NULL once woken, until it finds what blocks it now
    struct inode_data *inode;
};
static struct list lock_waiters = LIST_INITIALIZER(lock_waiters);
// taken inside an inode's lock, never the other way round
static lock_t lock_waiters_lock = LOCK_INITIALIZER;
// Linux's MAX_DEADLK_ITERATIONS: longer chains aren't followed
#define MAX_DEADLK_ITERATIONS 10

static void *lock_owner_waiting_for(void *owner) {
    struct lock_waiter *waiter;
    list_for_each_entry(&lock_waiters, waiter, waiters) {
        if (waiter->owner == owner)
            return waiter->blocker;
    }
    return NULL;
}

// Returns true if waiting for blocker would deadlock. Otherwise lists the
// waiter (or updates who it waits for) and returns false.
static bool file_lock_wait_deadlocks(struct lock_waiter *waiter, void *blocker) {
    lock(&lock_waiters_lock);
    bool deadlock = false;
    void *owner = blocker;
    for (int i = 0; owner != NULL && i < MAX_DEADLK_ITERATIONS; i++) {
        if (owner == waiter->owner) {
            deadlock = true;
            break;
        }
        owner = lock_owner_waiting_for(owner);
    }
    if (!deadlock) {
        waiter->blocker = blocker;
        if (list_null(&waiter->waiters))
            list_add(&lock_waiters, &waiter->waiters);
    }
    unlock(&lock_waiters_lock);
    return deadlock;
}

// A lock on inode was released or shrunk: its waiters wake up and look
// again, and until then they don't count as waiting for anyone (Linux
// removes them from its blocked list when it wakes them)
static void file_lock_wake(struct inode_data *inode) {
    lock(&lock_waiters_lock);
    struct lock_waiter *waiter;
    list_for_each_entry(&lock_waiters, waiter, waiters) {
        if (waiter->inode == inode)
            waiter->blocker = NULL;
    }
    unlock(&lock_waiters_lock);
    notify(&inode->posix_unlock);
}

static void file_lock_wait_done(struct lock_waiter *waiter) {
    lock(&lock_waiters_lock);
    if (!list_null(&waiter->waiters))
        list_remove(&waiter->waiters);
    unlock(&lock_waiters_lock);
}

static int file_lock_acquire(struct inode_data *inode, struct file_lock *request, void **blocker) {
    struct file_lock *lock;

    if (request->type != F_UNLCK_) {
        list_for_each_entry(&inode->posix_locks, lock, locks) {
            if (file_locks_conflict(lock, request)) {
                *blocker = lock->owner;
                return _EAGAIN;
            }
        }
    }

    // If the loop above succeeded, the lock can be placed. Now we just need to
    // add it into our existing set of locks. This is complicated because it
    // might need to:
    // - merge with an adjacent or overlapping lock of the same type
    // - override an existing overlapping lock of a different type
    // - split an existing lock into two, if it overlaps just the middle
    // - do any or all of the above at the same time

    bool found_our_locks = false;
    struct file_lock *tmp;
    list_for_each_entry_safe(&inode->posix_locks, lock, tmp, locks) {
        // To speed up looping over all of our locks, the locks are grouped by owner.
        if (!found_our_locks) {
            if (lock->owner != request->owner)
                continue;
            found_our_locks = true;
        } else {
            if (lock->owner != request->owner)
                break;
        }
        assert(lock->owner == request->owner);

        if (request->type == lock->type) {
            if (!file_locks_overlap(lock, request) && !file_locks_adjacent(request, lock))
                continue;
            // merge request with lock
            // extend request until it covers lock, then delete lock
            if (lock->start < request->start)
                request->start = lock->start;
            if (lock->end > request->end)
                request->end = lock->end;
            file_lock_delete(lock);
        } else {
            if (!file_locks_overlap(lock, request))
                continue;
            // request must subtract from the lock
            // the main thing to worry about here is if the lock is larger than
            // the request on both ends, in which case it needs to be split
            // into two locks
            //
            // test cases to think about: request on the top, lock on the bottom
            // ..::'' ''::.. ..::.. ''::'' :::... ...::: '''::: :::''' ::::::

            // every case here has the possibility of reducing the locking on some region
            file_lock_wake(inode);

            if (request->start > lock->start && request->end < lock->end) {
                // lock sticks out on both ends, split
                struct file_lock *lock2 = file_lock_copy(lock);
                // see below for why these can't overflow
                lock->end = request->start - 1;
                lock2->start = request->end + 1;
                list_add_after(&lock->locks, &lock2->locks);
            } else if (request->start <= lock->start && request->end >= lock->end) {
                // lock doesn't stick out at all, so just remove it
                file_lock_delete(lock);
            } else if (lock->start < request->start) {
                // lock sticks out on the start, so move the end down
                assert(lock->end >= request->start);
                // subtract can't overflow since the comparison above would fail if request->start is 0
                lock->end = request->start - 1;
            } else if (lock->end > request->end) {
                // lock sticks out on the end, so move the start up
                assert(lock->start <= request->end);
                // add can't overflow since the comparison above would fail if request->start is OFF_T_MAX
                lock->start = request->end + 1;
            }
        }
    }

    if (request->type != F_UNLCK_) {
        struct file_lock *new_lock = file_lock_copy(request);
        list_add_before(&lock->locks, &new_lock->locks);
    }
    return 0;
}

#define OFF_T_MAX ~(1l << (sizeof(off_t) * 8 - 1))

static int file_lock_from_flock(struct fd *fd, struct flock_ *flock, struct file_lock *lock, bool ofd) {
    off_t_ offset;
    switch (flock->whence) {
        case LSEEK_SET:
            offset = 0;
            break;
        case LSEEK_CUR:
            if (!fd->ops->lseek) {
                offset = 0;
            } else {
                lock(&fd->lock);
                offset = fd->ops->lseek(fd, 0, LSEEK_CUR);
                unlock(&fd->lock);
                if (offset < 0)
                    return offset;
            }
            break;
        case LSEEK_END: {
            struct statbuf stat;
            int err = fd->mount->fs->fstat(fd, &stat);
            if (err < 0)
                return err;
            offset = stat.size;
            break;
        }
        default:
            return _EINVAL;
    }

    lock->start = flock->start + offset;
    if (flock->len > 0) {
        lock->end = lock->start + flock->len - 1;
    } else if (flock->len < 0) {
        lock->end = lock->start - 1;
        lock->start = lock->end + flock->len + 1;
    } else {
        lock->end = OFF_T_MAX;
    }
    lock->type = flock->type;
    if (lock->start < 0 || lock->end < lock->start)
        return _EINVAL;
    lock->owner = ofd ? (void *) fd : current->files;
    lock->pid = ofd ? -1 : current->tgid;
    return 0;
}

static int flock_from_file_lock(struct file_lock *lock, struct flock_ *flock) {
    flock->type = lock->type;
    flock->whence = LSEEK_SET;
    flock->start = lock->start;
    if (lock->end != OFF_T_MAX)
        flock->len = lock->end - lock->start + 1;
    else
        flock->len = 0;
    flock->pid = lock->pid;
    return 0;
}

// Descriptors shellix makes without a filesystem inode -- the terminal of a
// session, pipes, sockets -- have fd->inode == NULL. Nothing else can hold a
// record lock on them through an inode, so a lock is always granted and
// F_GETLK always finds none. (Dereferencing the NULL inode crashed the whole
// app: sudo locks its terminal with F_SETLKW.)
int fcntl_getlk(struct fd *fd, struct flock_ *flock, bool ofd) {
    if (ofd && flock->pid != 0)
        return _EINVAL;
    if (flock->type != F_RDLCK_ && flock->type != F_WRLCK_)
        return _EINVAL;
    struct inode_data *inode = fd->inode;
    if (inode == NULL) {
        flock->type = F_UNLCK_;
        return 0;
    }
    lock(&inode->lock);

    struct file_lock request;
    int err = file_lock_from_flock(fd, flock, &request, ofd);
    if (err < 0)
        goto out;
    struct file_lock *lock = file_lock_test(inode, &request);
    err = 0;
    if (lock != NULL)
        err = flock_from_file_lock(lock, flock);
    else
        flock->type = F_UNLCK_;
out:
    unlock(&inode->lock);
    return err;
}

int fcntl_setlk(struct fd *fd, struct flock_ *flock, bool blocking, bool ofd) {
    if (ofd && flock->pid != 0)
        return _EINVAL;
    if (flock->type != F_RDLCK_ && flock->type != F_WRLCK_ && flock->type != F_UNLCK_)
        return _EINVAL;
    int fd_mode = fd_getflags(fd) & O_ACCMODE_;
    if (flock->type == F_RDLCK_ && fd_mode == O_WRONLY_)
        return _EBADF;
    if (flock->type == F_WRLCK_ && fd_mode == O_RDONLY_)
        return _EBADF;

    struct inode_data *inode = fd->inode;
    if (inode == NULL)
        return 0;   // see fcntl_getlk
    lock(&inode->lock);

    struct file_lock request;
    int err = file_lock_from_flock(fd, flock, &request, ofd);
    if (err < 0)
        goto out;
    struct lock_waiter waiter = {.owner = request.owner, .inode = inode};
    void *blocker = NULL;
    while ((err = file_lock_acquire(inode, &request, &blocker)) == _EAGAIN) {
        if (!blocking)
            break;
        if (!ofd && file_lock_wait_deadlocks(&waiter, blocker)) {
            err = _EDEADLK;
            break;
        }
        err = wait_for(&inode->posix_unlock, &inode->lock, NULL);
        if (err < 0)
            break;
    }
    file_lock_wait_done(&waiter);
out:
    unlock(&inode->lock);
    return err;
}

void file_lock_remove_owned_by(struct fd *fd, void *owner) {
    struct inode_data *inode = fd->inode;
    if (inode == NULL)
        return;
    lock(&inode->lock);
    struct file_lock *lock, *tmp;
    list_for_each_entry_safe(&inode->posix_locks, lock, tmp, locks) {
        if (lock->owner == owner) {
            file_lock_delete(lock);
            file_lock_wake(inode);
        }
    }
    unlock(&inode->lock);
}
