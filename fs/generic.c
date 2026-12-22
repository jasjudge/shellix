#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/path.h"
#include "fs/real.h"
#include "fs/dev.h"
#include "kernel/task.h"
#include "kernel/errno.h"
#include "kernel/calls.h"
#include "kernel/inotify.h"
#include "fs/fsprof.h"

struct mount *find_mount_and_trim_path_bind(char *path, struct mount **bind) {
    struct mount *mount = mount_find(path);
    *bind = NULL;
    const char *rest = path + strlen(mount->point);
    if (mount->bind_target != NULL) {
        // The path in the other mount, which can be longer
        char trimmed[MAX_PATH];
        if (strlen(mount->bind_root) + strlen(rest) >= sizeof(trimmed)) {
            // Too long for the other mount: a name that can't exist there
            strcpy(trimmed, "/\x01");
        } else {
            strcpy(trimmed, mount->bind_root);
            strcat(trimmed, rest);
        }
        strcpy(path, trimmed);
        *bind = mount;
        struct mount *target = mount->bind_target;
        mount_retain(target);
        return target;
    }
    char *dst = path;
    const char *src = rest;
    while (*src != '\0')
        *dst++ = *src++;
    *dst = '\0';
    return mount;
}

// Linux fails changes on a read-only mount (mount -o ro) with EROFS. A bind
// mount is read-only if it was made read-only itself or the mount it shows is.
bool mount_is_readonly(struct mount *mount, struct mount *bind) {
    return (mount != NULL && mount->flags & MS_READONLY_) ||
        (bind != NULL && bind->flags & MS_READONLY_);
}

bool fd_on_readonly_mount(struct fd *fd) {
    return mount_is_readonly(fd->mount, fd->bind);
}

// Like find_mount_and_trim_path, for a change. Returns NULL and sets *err to
// _EROFS if the mount is read-only.
static struct mount *find_mount_for_change(char *path, int *err) {
    struct mount *bind;
    struct mount *mount = find_mount_and_trim_path_bind(path, &bind);
    bool readonly = mount_is_readonly(mount, bind);
    if (bind != NULL)
        mount_release(bind);
    if (readonly) {
        mount_release(mount);
        *err = _EROFS;
        return NULL;
    }
    return mount;
}

struct mount *find_mount_and_trim_path(char *path) {
    struct mount *bind;
    struct mount *mount = find_mount_and_trim_path_bind(path, &bind);
    if (bind != NULL)
        mount_release(bind);
    return mount;
}

bool contains_mount_point(const char *path) {
    struct mount *mount;
    list_for_each_entry(&mounts, mount, mounts) {
        int n = strlen(path);
        if (strncmp(path, mount->point, n) == 0 &&
                (mount->point[n] == '\0' || mount->point[n] == '/'))
            return true;
    }
    return false;
}

// The links in /proc/pid/fd work even if what they're for doesn't have a path, like a pipe or
// a file that was deleted. It's not possible to open those again, so this gives out the same
// one. Returns NULL if it's not one of those.
struct fd *proc_fd_open(struct fd *at, const char *path_raw) {
    // This is for every path that doesn't exist, so try to be quick
    if (strstr(path_raw, "fd/") == NULL && strncmp(path_raw, "/dev/std", 8) != 0)
        return NULL;
    char path[MAX_PATH], link[MAX_PATH];
    int pid, f;
    for (int i = 0; ; i++) {
        if (path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW) < 0)
            return NULL;
        int end = 0;
        if (sscanf(path, "/proc/%d/fd/%d%n", &pid, &f, &end) == 2 && path[end] == '\0')
            break;
        // Maybe it's a link to one
        ssize_t size = generic_readlinkat(AT_PWD, path, link, sizeof(link) - 1);
        if (size <= 0 || link[0] != '/' || i >= 5)
            return NULL;
        link[size] = '\0';
        path_raw = link;
    }

    struct fd *fd = NULL;
    lock(&pids_lock);
    struct task *task = pid_get_task(pid);
    if (task != NULL && !task->exiting && task->files != NULL && (superuser() || task->uid == current->uid)) {
        lock(&task->files->lock);
        fd = fdtable_get(task->files, f);
        if (fd != NULL)
            fd_retain(fd);
        unlock(&task->files->lock);
    }
    unlock(&pids_lock);
    return fd;
}

static struct fd *openat_path(struct fd *at, const char *path_raw, int flags, int mode);

// Opens a file again that doesn't have a name anymore
static struct fd *reopen_deleted(struct fd *old, int flags) {
    struct statbuf stat;
    int err = old->mount->fs->fstat(old, &stat);
    if (err < 0)
        return ERR_PTR(err);
    bool write = flags & (O_WRONLY_ | O_RDWR_);
    err = access_check(&stat, (flags & O_WRONLY_ ? 0 : AC_R) | (write ? AC_W : 0));
    if (err < 0)
        return ERR_PTR(err);
    if (write && memfd_is_sealed(old))
        return ERR_PTR(_EPERM);
    struct fd *fd = realfs_reopen(old, flags);
    if (IS_ERR(fd))
        return fd;
    mount_retain(old->mount);
    fd->mount = old->mount;
    if (old->bind != NULL)
        mount_retain(old->bind);
    fd->bind = old->bind;
    inode_retain(old->inode);
    fd->inode = old->inode;
    fd->fake_inode = old->fake_inode;
    fd->type = old->type;
    fd->flags = flags;
    fd->open_stat = stat;
    fd->no_events = old->no_events;
    fd->is_memfd = old->is_memfd;
    fd->seals = old->seals;
    return fd;
}

// O_TMPFILE: a new file that isn't in any directory. This makes one in the directory and deletes it right away.
static struct fd *open_tmpfile(struct fd *at, const char *path_raw, int flags, int mode) {
    if (!(flags & (O_WRONLY_ | O_RDWR_)) || flags & O_CREAT_)
        return ERR_PTR(_EINVAL);
    static atomic_uint counter = 0;
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, N_SYMLINK_FOLLOW);
    if (err < 0)
        return ERR_PTR(err);
    struct mount *mount = find_mount_and_trim_path(path);
    struct statbuf stat;
    err = mount->fs->stat(mount, path, &stat);
    if (err >= 0 && !S_ISDIR(stat.mode))
        err = _ENOTDIR;
    if (err >= 0 && mount->fs->link_fd == NULL)
        err = _EOPNOTSUPP;
    mount_release(mount);
    if (err < 0)
        return ERR_PTR(err);
    if (snprintf(path, sizeof(path), "%s/.tmpfile-%d-%u", path_raw, current->pid, counter++) >= (int) sizeof(path))
        return ERR_PTR(_ENAMETOOLONG);

    int keep_flags = flags & ~(O_TMPFILE_ | O_EXCL_);
    inotify_set_quiet(true);
    // It can always be used, even if the mode doesn't allow opening it again
    struct fd *fd = openat_path(at, path, (keep_flags & ~O_WRONLY_) | O_RDWR_ | O_CREAT_ | O_EXCL_, 0600);
    if (!IS_ERR(fd)) {
        fd->no_events = true;
        err = generic_unlinkat(at, path);
        if (err >= 0 && flags & O_WRONLY_) {
            struct fd *write_only = reopen_deleted(fd, keep_flags);
            if (IS_ERR(write_only)) {
                err = PTR_ERR(write_only);
            } else {
                fd_close(fd);
                fd = write_only;
            }
        }
        if (err >= 0 && (mode & 07777) != 0600)
            err = fd->mount->fs->fsetattr(fd, make_attr(mode, S_IFREG | (mode & 07777)));
        if (err < 0) {
            fd_close(fd);
            fd = ERR_PTR(err);
        }
    }
    inotify_set_quiet(false);
    if (!IS_ERR(fd)) {
        fd->flags = keep_flags;
        // Whether it can get a name later
        fd->linkable = !(flags & O_EXCL_);
    }
    return fd;
}

// Gives a file from O_TMPFILE a name
static int link_tmpfile(struct fd *fd, struct fd *dst_at, const char *dst_raw) {
    char dst[MAX_PATH];
    int err = path_normalize(dst_at, dst_raw, dst, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_for_change(dst, &err);
    if (mount == NULL)
        return err;
    lock(&fd->lock);
    if (mount != fd->mount)
        err = _EXDEV;
    else if (!fd->linkable) // another thread was faster
        err = _ENOENT;
    else
        err = mount->fs->link_fd(fd, dst);
    if (err >= 0) {
        fd->linkable = false;
        fd->no_events = false;
    }
    unlock(&fd->lock);
    if (err >= 0)
        inotify_name_event(mount, dst, IN_CREATE_, 0);
    // an O_TMPFILE file is a plain file, so no path means anything else now
    mount_release(mount);
    return err;
}

struct fd *generic_openat(struct fd *at, const char *path_raw, int flags, int mode) {
    if ((flags & O_TMPFILE_) == O_TMPFILE_)
        return open_tmpfile(at, path_raw, flags, mode);
    if (!(flags & (O_NOFOLLOW_|O_EXCL_)) && (strstr(path_raw, "fd/") != NULL || strncmp(path_raw, "/dev/std", 8) == 0)) {
        // Don't create a file with the name of a deleted one
        struct fd *fd = openat_path(at, path_raw, flags & ~O_CREAT_, mode);
        if (!IS_ERR(fd) || PTR_ERR(fd) != _ENOENT)
            return fd;
        fd = proc_fd_open(at, path_raw);
        if (fd != NULL && S_ISREG(fd->type) && fd->inode != NULL && fd->mount->fs->close == realfs_close && !(flags & O_PATH_)) {
            struct fd *again = reopen_deleted(fd, flags);
            fd_close(fd);
            return again;
        }
        if (fd != NULL)
            return fd;
    }
    return openat_path(at, path_raw, flags, mode);
}

static struct fd *openat_path(struct fd *at, const char *path_raw, int flags, int mode) {
    if (flags & O_RDWR_ && flags & O_WRONLY_)
        return ERR_PTR(_EINVAL);

    // TODO really, really, seriously reconsider what I'm doing with the strings
    char path[MAX_PATH];
    // O_NOFOLLOW has to be honored here rather than by handing the flag to the
    // host open(): path_normalize resolves the final component itself, so by
    // the time the fs open() runs the symlink is already gone. Leaving it
    // unresolved makes the S_ISLNK check below return ELOOP, as Linux does.
    // O_CREAT|O_EXCL has to fail if there's a symlink, wherever it points.
    bool exclusive = (flags & (O_CREAT_ | O_EXCL_)) == (O_CREAT_ | O_EXCL_);
    int err = path_normalize(at, path_raw, path,
            (flags & O_NOFOLLOW_ || exclusive ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW) |
            (flags & O_CREAT_ ? N_PARENT_DIR_WRITE : 0));
    if (err < 0)
        return ERR_PTR(err);
    struct mount *bind;
    struct mount *mount = find_mount_and_trim_path_bind(path, &bind);
    // On a read-only mount, nothing is created or truncated. Whether writing
    // is allowed depends on what the file is, which is checked below.
    bool readonly = mount_is_readonly(mount, bind);
    struct statbuf old_stat;
    bool may_create = flags & O_CREAT_ && !readonly && inotify_wanted(IN_CREATE_);
    bool existed = may_create && mount->fs->stat(mount, path, &old_stat) >= 0;
    struct fd *fd = FSPROF_OP(mount->fs->open(mount, path, readonly ? flags & ~(O_CREAT_ | O_TRUNC_) : flags, mode));
    if (IS_ERR(fd) && readonly && PTR_ERR(fd) == _ENOENT && flags & O_CREAT_)
        fd = ERR_PTR(_EROFS);
    if (IS_ERR(fd)) {
        // if an error happens after this point, fd_close will release the
        // mount, but right now we need to do it manually
        mount_release(mount);
        if (bind != NULL)
            mount_release(bind);
        return fd;
    }
    fd->mount = mount;
    fd->bind = bind;

    struct statbuf stat;
    if (fd->inode != NULL) {
        // [T-shellix-openat-inode-early-ref] The filesystem already took the
        // inode reference inside open() (fakefs does), so no concurrent
        // path removal can orphan the row under us and fstat needs no lock.
        // This is the hot path of a fork+exec storm: holding inodes_lock
        // across fakefs_fstat's SQLite read was the convoy that parked 26
        // threads here and 6 in inode_release (bt all, 2026-09-19) and
        // 1484 in the 2026-09-18 IPS.
        err = fd->mount->fs->fstat(fd, &stat);
        if (err < 0)
            goto error;
    } else {
        // Filesystems that do not pre-acquire keep d57b6d26's guarantee:
        // "read the stat row" and "take the inode ref" are atomic against
        // inode_release / inode_check_orphaned under inodes_lock.
        lock(&inodes_lock); // TODO: don't do this
        err = fd->mount->fs->fstat(fd, &stat);
        if (err < 0) {
            unlock(&inodes_lock);
            goto error;
        }
        fd->inode = inode_get_unlocked(mount, stat.inode);
        if (fd->inode == NULL) {
            unlock(&inodes_lock);
            err = _ENOMEM;
            goto error;
        }
        unlock(&inodes_lock);
    }
    // [T-shellix-exec-fewer-meta-txns] Whatever the fs did with its open-time
    // stat cache, it must not outlive this open: a later fstat has to see
    // current metadata. Keep the stat itself for exec.
    fd->fake_open_stat.valid = false;
    fd->open_stat = stat;
    fd->type = stat.mode & S_IFMT;
    fd->flags = flags;

    int accmode;
    if (flags & O_RDWR_) accmode = AC_R | AC_W;
    else if (flags & O_WRONLY_) accmode = AC_W;
    else accmode = AC_R;
    err = access_check(&stat, accmode);
    if (err < 0)
        goto error;

    err = _EEXIST;
    if (readonly && exclusive)
        goto error;
    // Devices, pipes and sockets can still be written to
    err = _EROFS;
    if (readonly && (accmode & AC_W || flags & O_TRUNC_) &&
            (S_ISREG(fd->type) || S_ISDIR(fd->type) || S_ISLNK(fd->type)))
        goto error;

    // O_PATH|O_NOFOLLOW opens the link itself (fstat shows S_IFLNK, and
    // readlinkat(fd, "") reads it). Otherwise path_normalize resolved it,
    // or it's O_NOFOLLOW, and Linux says ELOOP.
    if (S_ISLNK(fd->type) && !(flags & O_PATH_ && flags & O_NOFOLLOW_)) {
        err = _ELOOP;
        goto error;
    }
    if (S_ISBLK(fd->type) || S_ISCHR(fd->type)) {
        int type;
        if (S_ISBLK(fd->type))
            type = DEV_BLOCK;
        else
            type = DEV_CHAR;
        err = dev_open(dev_major(stat.rdev), dev_minor(stat.rdev), type, fd);
        if (err < 0)
            goto error;
    }
    err = _ENXIO;
    if (S_ISSOCK(fd->type))
        goto error;
    err = _EISDIR;
    if (S_ISDIR(fd->type) && flags & (O_RDWR_ | O_WRONLY_ | O_CREAT_))
        goto error;
    err = _ENOTDIR;
    if (!S_ISDIR(fd->type) && flags & O_DIRECTORY_)
        goto error;
    if (may_create && !existed)
        inotify_name_event(mount, path, IN_CREATE_, 0);
    if (!(flags & O_PATH_)) {
        fd->opened = true;
        if (flags & O_TRUNC_ && !(may_create && !existed) && S_ISREG(fd->type))
            inotify_fd_event(fd, IN_MODIFY_);
        inotify_fd_event(fd, IN_OPEN_);
    }
    return fd;

error:
    fd_close(fd);
    return ERR_PTR(err);
}

struct fd *generic_open(const char *path, int flags, int mode) {
    return generic_openat(AT_PWD, path, flags, mode);
}

int generic_getpath(struct fd *fd, char *buf) {
    int err = fd->mount->fs->getpath(fd, buf);
    if (err < 0)
        return err;
    const char *point = fd->mount->point;
    // Opened through a bind mount: show it under the bind mount, if it's still there
    if (fd->bind != NULL) {
        size_t n = strlen(fd->bind->bind_root);
        if (strncmp(buf, fd->bind->bind_root, n) == 0 && (buf[n] == '/' || buf[n] == '\0')) {
            memmove(buf, buf + n, strlen(buf + n) + 1);
            point = fd->bind->point;
        }
    }
    if (strlen(buf) + strlen(point) >= MAX_PATH)
        return _ENAMETOOLONG;
    memmove(buf + strlen(point), buf, strlen(buf) + 1);
    memcpy(buf, point, strlen(point));
    if (buf[0] == '\0')
        strcpy(buf, "/");
    return 0;
}

int generic_accessat(struct fd *dirfd, const char *path_raw, int mode) {
    char path[MAX_PATH];
    int err = path_normalize(dirfd, path_raw, path, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;

    struct mount *mount = find_mount_and_trim_path(path);
    struct statbuf stat = {};
    err = mount->fs->stat(mount, path, &stat);
    mount_release(mount);
    if (err < 0)
        return err;
    return access_check(&stat, mode);
}

int generic_link_fd(struct fd *fd, struct fd *dst_at, const char *dst_raw) {
    if (fd->linkable)
        return link_tmpfile(fd, dst_at, dst_raw);
    struct statbuf stat;
    int err = fd->mount->fs->fstat(fd, &stat);
    if (err < 0)
        return err;
    if (S_ISDIR(stat.mode))
        return _EPERM;
    if (stat.nlink == 0)
        return _ENOENT;
    char path[MAX_PATH];
    err = generic_getpath(fd, path);
    if (err < 0)
        return err;
    if (path[0] != '/') // a pipe or something like that
        return _EXDEV;
    return generic_linkat(AT_PWD, path, dst_at, dst_raw, false);
}

// Whether removing or replacing what's at this name can change what some
// path resolves to: only folders and symbolic links can (and not knowing
// counts as yes). Removing, renaming or replacing plain files can't, so the
// path cache can stay; emptying it on every change made the cache useless
// while git or npm wrote files, and every lookup walked all its folders again.
static bool name_affects_paths(struct mount *mount, const char *path) {
    struct statbuf stat;
    if (mount->fs->stat == NULL)
        return true;
    // only the type matters, which the database has without asking iOS
    int err = mount->fs->stat_owner ? mount->fs->stat_owner(mount, path, &stat) :
        mount->fs->stat(mount, path, &stat);
    if (err == _ENOENT)
        return false;
    return err < 0 || S_ISDIR(stat.mode) || S_ISLNK(stat.mode);
}

int generic_linkat(struct fd *src_at, const char *src_raw, struct fd *dst_at, const char *dst_raw, bool follow) {
    if (follow) {
        struct fd *fd = proc_fd_open(src_at, src_raw);
        if (fd != NULL) {
            int err = generic_link_fd(fd, dst_at, dst_raw);
            fd_close(fd);
            return err;
        }
    }
    char src[MAX_PATH];
    int err = path_normalize(src_at, src_raw, src, follow ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    char dst[MAX_PATH];
    err = path_normalize(dst_at, dst_raw, dst, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_and_trim_path(src);
    struct mount *dst_mount = find_mount_for_change(dst, &err);
    if (dst_mount == NULL) {
        mount_release(mount);
        return err;
    }
    // A new name for a plain file resolves to itself; only a new name for a
    // symbolic link changes what a path means
    bool affects_paths = mount != dst_mount || name_affects_paths(mount, src);
    if (mount != dst_mount)
        err = _EXDEV;
    else if (mount->fs->link == NULL)
        err = _EPERM;
    else
        err = FSPROF_OP(mount->fs->link(mount, src, dst));
    if (err >= 0) {
        inotify_path_event(mount, src, IN_ATTRIB_);
        inotify_name_event(mount, dst, IN_CREATE_, 0);
    }
    if (affects_paths)
        path_cache_invalidate();
    mount_release(mount);
    mount_release(dst_mount);
    return err;
}

int generic_unlinkat(struct fd *at, const char *path_raw) {
    char path[MAX_PATH];
    /* Include N_PARENT_DIR_WRITE so path_normalize checks write permission
     * on the parent directory. This makes read-only bind mounts (whose
     * top-level directory is mode 0555 in meta.db) reject `rm` with EACCES
     * without needing any special case in fakefs. */
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_for_change(path, &err);
    if (mount == NULL)
        return err;
    err = _EPERM;
    struct statbuf old_stat;
    bool watched = inotify_before_change(mount, path, &old_stat);
    bool affects_paths = watched ? S_ISDIR(old_stat.mode) || S_ISLNK(old_stat.mode) : name_affects_paths(mount, path);
    if (mount->fs->unlink)
        err = FSPROF_OP(mount->fs->unlink(mount, path));
    if (err >= 0 && watched) {
        inotify_unlinked(mount, &old_stat);
        inotify_name_event(mount, path, IN_DELETE_, 0);
    }
    if (affects_paths)
        path_cache_invalidate();
    mount_release(mount);
    return err;
}

int generic_renameat(struct fd *src_at, const char *src_raw, struct fd *dst_at, const char *dst_raw, int flags) {
    if (flags & ~(RENAME_NOREPLACE_ | RENAME_EXCHANGE_) || flags == (RENAME_NOREPLACE_ | RENAME_EXCHANGE_))
        return _EINVAL;
    char src[MAX_PATH];
    /* Rename removes the src from its parent directory, so we also need
     * write permission on src's parent — not just dst's. */
    int err = path_normalize(src_at, src_raw, src, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    char dst[MAX_PATH];
    err = path_normalize(dst_at, dst_raw, dst, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    if (contains_mount_point(src) || (flags & RENAME_EXCHANGE_ && contains_mount_point(dst)))
        return _EBUSY;
    struct mount *mount = find_mount_for_change(src, &err);
    if (mount == NULL)
        return err;
    struct mount *dst_mount = find_mount_for_change(dst, &err);
    if (dst_mount == NULL) {
        mount_release(mount);
        return err;
    }
    struct statbuf src_stat, dst_stat;
    bool watched = mount == dst_mount && inotify_before_change(mount, src, &src_stat);
    bool replaced = watched && inotify_before_change(mount, dst, &dst_stat);
    bool affects_paths = mount != dst_mount || name_affects_paths(mount, src) || name_affects_paths(mount, dst);
    if (mount != dst_mount)
        err = _EXDEV;
    else if (mount->fs->rename == NULL)
        err = _EPERM;
    else
        err = FSPROF_OP(mount->fs->rename(mount, src, dst, flags));
    if (err >= 0 && watched)
        inotify_renamed(mount, src, dst, &src_stat, replaced ? &dst_stat : NULL, flags & RENAME_EXCHANGE_);
    if (affects_paths)
        path_cache_invalidate();
    mount_release(mount);
    mount_release(dst_mount);
    return err;
}

int generic_symlinkat(const char *target, struct fd *at, const char *link_raw) {
    char link[MAX_PATH];
    int err = path_normalize(at, link_raw, link, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_for_change(link, &err);
    if (mount == NULL)
        return err;
    err = _EPERM;
    if (mount->fs->symlink)
        err = FSPROF_OP(mount->fs->symlink(mount, target, link));
    if (err >= 0)
        inotify_name_event(mount, link, IN_CREATE_, 0);
    path_cache_invalidate();
    mount_release(mount);
    return err;
}

int generic_mknodat(struct fd *at, const char *path_raw, mode_t_ mode, dev_t_ dev) {
    if (S_ISDIR(mode) || S_ISLNK(mode))
        return _EINVAL;
    if (!superuser() && (S_ISBLK(mode) || S_ISCHR(mode)))
        return _EPERM;

    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_for_change(path, &err);
    if (mount == NULL)
        return err;
    err = _EPERM;
    if (mount->fs->mknod)
        err = FSPROF_OP(mount->fs->mknod(mount, path, mode, dev));
    if (err >= 0)
        inotify_name_event(mount, path, IN_CREATE_, 0);
    // not a folder or a link (refused above), so no path means anything else now
    mount_release(mount);
    return err;
}

// RLIMIT_FSIZE also applies to making a file longer without writing to it
static int check_new_size(struct mount *mount, const char *path, struct attr attr) {
    struct statbuf stat;
    if (attr.type != attr_size || rlimit(RLIMIT_FSIZE_) == RLIM_INFINITY_ || mount->fs->stat(mount, path, &stat) < 0 ||
            (qword_t) attr.size <= stat.size)
        return 0;
    return fsize_limit(attr.size - 1, 1) < 0 ? _EFBIG : 0;
}

int generic_setattrat(struct fd *at, const char *path_raw, struct attr attr, bool follow_links) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_for_change(path, &err);
    if (mount == NULL)
        return err;
    err = check_new_size(mount, path, attr);
    if (err < 0) {
        mount_release(mount);
        return err;
    }
    err = _EPERM;
    if (mount->fs->setattr)
        err = FSPROF_OP(mount->fs->setattr(mount, path, attr));
    if (err >= 0)
        inotify_path_event(mount, path, attr.type == attr_size ? IN_MODIFY_ : IN_ATTRIB_);
    mount_release(mount);
    return err;
}

int generic_utime(struct fd *at, const char *path_raw, struct timespec atime, struct timespec mtime, bool follow_links) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_for_change(path, &err);
    if (mount == NULL)
        return err;
    err = _EPERM;
    if (mount->fs->utime)
        err = FSPROF_OP(mount->fs->utime(mount, path, atime, mtime));
    if (err >= 0)
        inotify_path_event(mount, path, IN_ATTRIB_);
    mount_release(mount);
    return err;
}

ssize_t generic_readlinkat(struct fd *at, const char *path_raw, char *buf, size_t bufsize) {
    char path[MAX_PATH];
    int err;
    if (path_raw[0] == '\0') {
        // an empty path reads the link an O_PATH|O_NOFOLLOW fd refers to
        if (at == AT_PWD || !S_ISLNK(at->type))
            return _ENOENT;
        char full[MAX_PATH];
        err = generic_getpath(at, full);
        if (err < 0)
            return err;
        err = path_normalize(AT_PWD, full, path, N_SYMLINK_NOFOLLOW);
    } else {
        err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW);
    }
    if (err < 0)
        return err;
    struct mount *mount = find_mount_and_trim_path(path);
    err = _EINVAL;
    if (mount->fs->readlink)
        err = mount->fs->readlink(mount, path, buf, bufsize);
    mount_release(mount);
    return err;
}

int generic_mkdirat(struct fd *at, const char *path_raw, mode_t_ mode) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, N_SYMLINK_FOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_for_change(path, &err);
    if (mount == NULL)
        return err;
    err = _EPERM;
    if (mount->fs->mkdir)
        err = FSPROF_OP(mount->fs->mkdir(mount, path, mode));
    if (err >= 0)
        inotify_name_event(mount, path, IN_CREATE_ | IN_ISDIR_, 0);
    path_cache_invalidate();
    mount_release(mount);
    return err;
}

int generic_rmdirat(struct fd *at, const char *path_raw) {
    // What the path ends with is gone after normalizing it
    size_t len = strlen(path_raw);
    while (len > 0 && path_raw[len - 1] == '/')
        len--;
    size_t name = len;
    while (name > 0 && path_raw[name - 1] != '/')
        name--;
    if (len - name == 1 && path_raw[name] == '.')
        return _EINVAL;
    if (len - name == 2 && strncmp(path_raw + name, "..", 2) == 0)
        return _ENOTEMPTY;
    char path[MAX_PATH];
    // A link to a directory isn't a directory
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    if (contains_mount_point(path))
        return _EBUSY;
    struct mount *mount = find_mount_for_change(path, &err);
    if (mount == NULL)
        return err;
    err = _EPERM;
    struct statbuf old_stat;
    bool watched = inotify_before_change(mount, path, &old_stat);
    if (mount->fs->rmdir)
        err = FSPROF_OP(mount->fs->rmdir(mount, path));
    if (err >= 0 && watched) {
        inotify_unlinked(mount, &old_stat);
        inotify_name_event(mount, path, IN_DELETE_ | IN_ISDIR_, 0);
    }
    path_cache_invalidate();
    mount_release(mount);
    return err;
}

int generic_seek(struct fd *fd, off_t_ off, int whence, size_t size) {
    off_t_ new_off = fd->offset;
    if (whence == LSEEK_SET) {
        fd->offset = off;
    } else if (whence == LSEEK_CUR) {
        if (__builtin_add_overflow(new_off, off, &new_off) || new_off < 0)
            return _EINVAL;
        fd->offset = new_off;
    } else if (whence == LSEEK_END) {
        new_off = size + off;
        if (new_off < 0)
            return _EINVAL;
        fd->offset = new_off;
    } else {
        return _EINVAL;
    }
    return 0;
}
