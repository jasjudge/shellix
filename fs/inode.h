#ifndef FS_INODE_H
#define FS_INODE_H
#include <sys/types.h>
#include "misc.h"
#include "util/list.h"
#include "util/sync.h"
struct mount;
struct fd;

struct inode_data {
    unsigned refcount;
    ino_t number;
    struct mount *mount;
    struct list chain;

    struct list posix_locks;
    cond_t posix_unlock;

    uint32_t socket_id;

    // [T-shellix-inode-orphan-pending] Set by inode_check_orphaned when a path
    // was removed while this inode was still open, so inode_release knows a
    // metadata cleanup was deferred to the last close. Every other last
    // close skips fs->inode_orphaned entirely: that call is a SQLite write
    // transaction (begin immediate / delete / commit) and used to run under
    // inodes_lock on EVERY close, which is the convoy a fork+exec storm
    // turned into hundreds of threads parked in pthread_mutex_lock (IPS
    // 2026-09-18). Guarded by inodes_lock.
    bool orphan_pending;

    lock_t lock;
};

struct inode_data *inode_get(struct mount *mount, ino_t inode);
void inode_retain(struct inode_data *inode);
bool inode_is_open(struct mount *mount, ino_t inode);
void inode_release(struct inode_data *inode);

// generic_open must lock out anything trying to destroy an inode between
// opening the file and acquiring a reference to its inode. For this purpose
// only, the inodes_lock and inode_get_unlocked are made available. Think
// carefully before using them for anything else.
// mount->lock nests inside this.
// To quote @dril: i despise this lock. id love nothing more than to kick it
// through the wall and shatter it into 100 deadlocks. But i need it
extern lock_t inodes_lock;
struct inode_data *inode_get_unlocked(struct mount *mount, ino_t inode);

// calls mount->fs->inode_orphaned if this inode is orphaned, while holding indoes_lock
void inode_check_orphaned(struct mount *mount, ino_t ino);
// For a filesystem that wants to clean up a removed inode inside the same
// write transaction: true if nobody has it open, and then nobody can open it
// until inode_unlock_closed. Never waits (the usual order is inodes_lock
// first, then the filesystem's own lock), so false only means "do it later
// with inode_check_orphaned".
bool inode_trylock_closed(struct mount *mount, ino_t ino);
void inode_unlock_closed(void);

// file locking stuff (maybe should go in kernel/calls.h?)

#define F_RDLCK_ 0
#define F_WRLCK_ 1
#define F_UNLCK_ 2

struct file_lock {
    off_t_ start;
    off_t_ end;
    int type;
    pid_t_ pid;
    void *owner;
    struct list locks;
};

// The layout on 64-bit systems. There's no separate version for large files.
struct flock_ {
    word_t type;
    word_t whence;
    dword_t pad1;
    off_t_ start;
    off_t_ len;
    pid_t_ pid;
    dword_t pad2;
};
_Static_assert(sizeof(struct flock_) == 32, "struct flock");

// If ofd is true, the lock belongs to the fd (F_OFD_*) and not to the process
int fcntl_getlk(struct fd *fd, struct flock_ *flock, bool ofd);
int fcntl_setlk(struct fd *fd, struct flock_ *flock, bool block, bool ofd);

// locks the inode internally
void file_lock_remove_owned_by(struct fd *fd, void *owner);

#endif
