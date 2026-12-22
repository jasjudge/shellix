#include <stdarg.h>
#include <stdio.h>
#include <limits.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sqlite3.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#ifdef __APPLE__
#include <sys/clonefile.h>
#endif
#include "util/signpost.h"

#include "debug.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/dev.h"
#include "fs/inode.h"
#include "fs/real.h"
#define SHELLIX_INTERNAL
#include "fs/fake.h"

// TODO document database

// this exists only to override readdir to fix the returned inode numbers
static struct fd_ops fakefs_fdops;

static struct fd *fakefs_open(struct mount *mount, const char *path, int flags, int mode) {
    struct fakefs_db *fs = &mount->fakefs;
    struct fd *fd = realfs.open(mount, path, flags, 0666);
    if (IS_ERR(fd))
        return fd;
    // [T-shellix-open-read-txn] A deferred (read) transaction does not take the
    // WAL writer lock, so plain opens stop serializing against every other
    // meta.db write.
    // [T-shellix-exec-fewer-meta-txns] Two things happen in that one transaction:
    //  - O_CREAT opens look the path up here too. Shell redirections
    //    (`>/dev/null`, `>>log`) overwhelmingly hit existing files, and
    //    BEGIN IMMEDIATE for them took the writer lock for nothing (14% of
    //    fs->lock waiters in the 40-way storm). Only an actual create
    //    upgrades to a write transaction below, re-checking under it.
    //  - the stat row is read while the lock is held anyway, so the fstat
    //    generic_openat issues next does not need a transaction of its own.
    db_begin_read(fs);
    fd->fake_inode = path_get_inode(fs, path);
    if (fd->fake_inode != 0) {
        struct shellix_stat shellixstat;
        if (inode_read_stat_if_exist(fs, fd->fake_inode, &shellixstat)) {
            fd->fake_open_stat.mode = shellixstat.mode;
            fd->fake_open_stat.uid = shellixstat.uid;
            fd->fake_open_stat.gid = shellixstat.gid;
            fd->fake_open_stat.rdev = shellixstat.rdev;
            fd->fake_open_stat.valid = true;
        }
    }
    db_commit(fs);
    if (fd->fake_inode == 0 && (flags & O_CREAT_)) {
        struct shellix_stat shellixstat;
        shellixstat.mode = mode | S_IFREG;
        shellixstat.uid = current->euid;
        shellixstat.gid = current->egid;
        shellixstat.rdev = 0;
        db_begin_write(fs);
        // Another task may have created the row between the two transactions.
        fd->fake_inode = path_get_inode(fs, path);
        if (fd->fake_inode == 0) {
            fd->fake_inode = path_create(fs, path, &shellixstat);
            fd->fake_open_stat.mode = shellixstat.mode;
            fd->fake_open_stat.uid = shellixstat.uid;
            fd->fake_open_stat.gid = shellixstat.gid;
            fd->fake_open_stat.rdev = shellixstat.rdev;
            fd->fake_open_stat.valid = true;
        }
        db_commit(fs);
    }
    if (fd->fake_inode == 0) {
        fd_close(fd);
        return ERR_PTR(_ENOENT);
    }
    fd->ops = &fakefs_fdops;
    // [T-shellix-openat-inode-early-ref] Take the inode reference NOW, before
    // generic_openat's fstat. With it held, an unlink racing this open finds
    // the inode live in inode_check_orphaned and defers the metadata
    // cleanup to our last close instead of deleting the row from under us —
    // the invariant that inodes_lock-around-fstat in generic_openat
    // (d57b6d26) exists for, established without holding that lock across
    // a SQLite read. generic_openat sees fd->inode set and runs fstat
    // unlocked. inode_get takes its own mount reference; fd->mount is set
    // by the caller afterwards, as before.
    fd->inode = inode_get(mount, fd->fake_inode);
    if (fd->inode == NULL) {
        fd_close(fd);
        return ERR_PTR(_ENOMEM);
    }
    // An unlink that committed between the lookup above and inode_get may
    // already have deleted the inode's row (it saw nobody holding the inode,
    // see fakefs_unlink). Now that the reference is held nothing can delete
    // it any more, so check once: if it's gone, the unlink came first, and
    // the open fails as if it had started a moment later. Otherwise fstat on
    // this fd would say ENOENT, which Linux never does. Usually a cache hit.
    db_begin_read(fs);
    struct shellix_stat check;
    bool still_there = inode_read_stat_if_exist(fs, fd->fake_inode, &check);
    db_commit(fs);
    if (!still_there) {
        fd_close(fd);
        return ERR_PTR(_ENOENT);
    }
    return fd;
}

static int fakefs_link(struct mount *mount, const char *src, const char *dst) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_write(fs);
    int err = realfs.link(mount, src, dst);
    if (err < 0) {
        db_rollback(fs);
        return err;
    }
    path_link(fs, src, dst);
    db_commit(fs);
    return 0;
}

#ifdef __APPLE__
// The host can't give a deleted file a name again, so this makes a copy that shares its data, and the open file becomes
// the copy. Programs can't tell, because the inode number comes from the database.
static int fakefs_link_fd(struct fd *fd, const char *dst) {
    struct mount *mount = fd->mount;
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_write(fs);
    int err = _EEXIST;
    if (path_get_inode(fs, dst) != 0)
        goto fail;
    if (fclonefileat(fd->real_fd, mount->root_fd, fix_path(dst), 0) < 0) {
        err = errno_map();
        goto fail;
    }
    int copy = openat(mount->root_fd, fix_path(dst), O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    int flags = fcntl(fd->real_fd, F_GETFL);
    off_t offset = lseek(fd->real_fd, 0, SEEK_CUR);
    if (copy < 0 || flags < 0 || offset < 0 || fcntl(copy, F_SETFL, flags) < 0 || lseek(copy, offset, SEEK_SET) < 0 ||
            dup2(copy, fd->real_fd) < 0) {
        err = errno_map();
        if (copy >= 0)
            close(copy);
        unlinkat(mount->root_fd, fix_path(dst), 0);
        goto fail;
    }
    close(copy);
    fcntl(fd->real_fd, F_SETFD, FD_CLOEXEC);
    path_link_inode(fs, fd->fake_inode, dst);
    inode_clear_orphan(fs, fd->fake_inode);
    db_commit(fs);
    return 0;

fail:
    db_rollback(fs);
    return err;
}
#else
#define fakefs_link_fd NULL
#endif

static int fakefs_unlink(struct mount *mount, const char *path) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_write(fs);
    int err = realfs.unlink(mount, path);
    if (err < 0) {
        db_rollback(fs);
        return err;
    }
    ino_t ino = path_unlink(fs, path);
    // Usually the file isn't open, and its cleanup can go in this commit
    // instead of a second one (each commit writes the journal)
    if (inode_trylock_closed(mount, ino)) {
        sqlite3_bind_int64(fs->stmt.try_cleanup_inode, 1, ino);
        db_exec_reset(fs, fs->stmt.try_cleanup_inode);
        fake_cache_forget_inode(fs, ino);
        inode_clear_orphan(fs, ino);
        db_commit(fs);
        inode_unlock_closed();
        return 0;
    }
    db_commit(fs);
    inode_check_orphaned(mount, ino);
    return 0;
}

// Deletes files that nobody can see, but that keep a directory from being
// deleted. Earlier versions left some behind: files that aren't in the database,
// and files with names longer than NAME_MAX. Only call this inside a write
// transaction, and if path_has_children says there's nothing else.
static bool remove_unlisted_files(struct mount *mount, const char *path) {
    int fd = openat(mount->root_fd, fix_path(path), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;
    DIR *dir = fdopendir(fd);
    if (dir == NULL) {
        close(fd);
        return false;
    }
    bool removed = false;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        struct stat stat;
        if (fstatat(fd, entry->d_name, &stat, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(stat.st_mode) &&
                unlinkat(fd, entry->d_name, 0) == 0) {
            removed = true;
            char file[MAX_PATH + sizeof(entry->d_name) + 1];
            snprintf(file, sizeof(file), "%s/%s", path, entry->d_name);
            path_unlink(&mount->fakefs, file);
        }
    }
    closedir(dir);
    return removed;
}

static int fakefs_rmdir(struct mount *mount, const char *path) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_write(fs);
    int err = realfs.rmdir(mount, path);
    while (err == _ENOTEMPTY && !path_has_children(fs, path) && remove_unlisted_files(mount, path))
        err = realfs.rmdir(mount, path);
    if (err < 0) {
        db_rollback(fs);
        return err;
    }
    ino_t ino = path_unlink(fs, path);
    db_commit(fs);
    inode_check_orphaned(mount, ino);
    return 0;
}

static int fakefs_rename(struct mount *mount, const char *src, const char *dst, int flags) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_write(fs);
    // [T-shellix-inode-orphan-pending] `update or replace` overwrites dst's
    // paths row, so the inode dst pointed at loses its last path. Give it
    // the treatment unlink gives — cleanup now if closed, at last close if
    // open — instead of relying on the (now removed) unconditional cleanup
    // at every close, which only ever caught the open case anyway.
    inode_t replaced_ino = path_get_inode(fs, dst);
    inode_t src_ino = path_get_inode(fs, src);
    if (src_ino != 0 && replaced_ino != 0 && flags & RENAME_NOREPLACE_) {
        db_rollback(fs);
        return _EEXIST;
    }
    // Renaming a file to another name of the same file does nothing, so both
    // names have to stay in the database too.
    if (src_ino != 0 && replaced_ino == src_ino) {
        db_rollback(fs);
        return 0;
    }
    if (flags & RENAME_EXCHANGE_) {
        // Not a normalized path, so nothing else can have this name
        static const char temp[] = "//exchange";
        path_rename(fs, dst, temp);
        path_rename(fs, src, dst);
        path_rename(fs, temp, src);
        replaced_ino = 0; // it's still there, under the other name
    } else {
        // Most renames are of files (git, editors, package managers write a
        // temporary file and rename it), and only folders have names under
        // them that have to move too
        struct stat src_stat;
        if (fstatat(mount->root_fd, fix_path(src), &src_stat, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISDIR(src_stat.st_mode))
            path_rename_one(fs, src, dst);
        else
            path_rename(fs, src, dst);
    }
    if (replaced_ino != 0)
        inode_note_orphan(fs, replaced_ino);
    int err = realfs.rename(mount, src, dst, flags);
    if (err < 0) {
        db_rollback(fs);
        return err;
    }
    db_commit(fs);
    if (replaced_ino != 0)
        inode_check_orphaned(mount, replaced_ino);
    return 0;
}

static int fakefs_symlink(struct mount *mount, const char *target, const char *link) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_write(fs);
    // create a file containing the target
    int fd = openat(mount->root_fd, fix_path(link), O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) {
        db_rollback(fs);
        return errno_map();
    }
    ssize_t res = write(fd, target, strlen(target));
    close(fd);
    if (res < 0) {
        int saved_errno = errno;
        unlinkat(mount->root_fd, fix_path(link), 0);
        db_rollback(fs);
        errno = saved_errno;
        return errno_map();
    }

    // customize the stat info so it looks like a link
    struct shellix_stat shellixstat;
    shellixstat.mode = S_IFLNK | 0777; // symlinks always have full permissions
    shellixstat.uid = current->euid;
    shellixstat.gid = current->egid;
    shellixstat.rdev = 0;
    path_create(fs, link, &shellixstat);
    db_commit(fs);
    return 0;
}

static int fakefs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev) {
    struct fakefs_db *fs = &mount->fakefs;
    mode_t_ real_mode = 0666;
    if (S_ISBLK(mode) || S_ISCHR(mode) || S_ISSOCK(mode))
        real_mode |= S_IFREG;
    else
        real_mode |= mode & S_IFMT;
    int err = realfs.mknod(mount, path, real_mode, 0);
    if (err < 0 && err != _EEXIST) {
        return err;
    }
    db_begin_write(fs);
    struct shellix_stat stat;
    stat.mode = mode;
    stat.uid = current->euid;
    stat.gid = current->egid;
    stat.rdev = 0;
    if (S_ISBLK(mode) || S_ISCHR(mode))
        stat.rdev = dev;
    // A host file left without a database row (after a crash) is taken over,
    // but a name that really exists gives EEXIST, as on Linux: `mkfifo f` on
    // an existing file or fifo returned 0, so a mkfifo lock never failed
    if (path_get_inode(fs, path) != 0) {
        db_rollback(fs);
        return _EEXIST;
    }
    path_create(fs, path, &stat);
    db_commit(fs);
    return 0;
}

static int fakefs_stat(struct mount *mount, const char *path, struct statbuf *fake_stat) {
    SHELLIX_SIGNPOST_SCOPE_BEGIN(fs, "fakefs_stat", _fs_spid);
    struct fakefs_db *fs = &mount->fakefs;
    // The host is asked first, without the database lock: holding it across
    // the host call made a program that stats in a loop keep the lock nearly
    // all the time, and the lock isn't fair, so every other program's path
    // operations on this filesystem waited (1000x slower on the iPhone).
    int err = realfs.stat(mount, path, fake_stat);
    if (err < 0) {
        SHELLIX_SIGNPOST_SCOPE_END(fs, "fakefs_stat", _fs_spid);
        return err;
    }
    db_begin_read(fs);
    struct shellix_stat shellixstat;
    ino_t inode;
    if (!path_read_stat(fs, path, &shellixstat, &inode)) {
        db_rollback(fs);
        SHELLIX_SIGNPOST_SCOPE_END(fs, "fakefs_stat", _fs_spid);
        return _ENOENT;
    }
    db_commit(fs);
    fake_stat->inode = inode;
    fake_stat->mode = shellixstat.mode;
    fake_stat->uid = shellixstat.uid;
    fake_stat->gid = shellixstat.gid;
    fake_stat->rdev = shellixstat.rdev;
    SHELLIX_SIGNPOST_SCOPE_END(fs, "fakefs_stat", _fs_spid);
    return 0;
}

// Folders on the way to a path only need their type and permissions, which
// the database has (usually in the memory cache), so the host isn't asked
static int fakefs_stat_owner(struct mount *mount, const char *path, struct statbuf *fake_stat) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_read(fs);
    struct shellix_stat shellixstat;
    ino_t inode;
    bool found = path_read_stat(fs, path, &shellixstat, &inode);
    db_commit(fs);
    if (!found)
        return _ENOENT;
    fake_stat->inode = inode;
    fake_stat->mode = shellixstat.mode;
    fake_stat->uid = shellixstat.uid;
    fake_stat->gid = shellixstat.gid;
    fake_stat->rdev = shellixstat.rdev;
    return 0;
}

static int fakefs_fstat(struct fd *fd, struct statbuf *fake_stat) {
    struct fakefs_db *fs = &fd->mount->fakefs;
    // [T-shellix-exec-fewer-meta-txns] The row fakefs_open read a moment ago,
    // consumed once (see struct fd). This is the stat openat_path takes right
    // after the open, which only uses the type, owner, permissions and device
    // number (also kept for exec), so iOS isn't asked for the rest: one host
    // call less for every open of a file.
    if (fd->fake_open_stat.valid) {
        fd->fake_open_stat.valid = false;
        memset(fake_stat, 0, sizeof(*fake_stat));
        fake_stat->nlink = 1;
        fake_stat->inode = fd->fake_inode;
        fake_stat->mode = fd->fake_open_stat.mode;
        fake_stat->uid = fd->fake_open_stat.uid;
        fake_stat->gid = fd->fake_open_stat.gid;
        fake_stat->rdev = fd->fake_open_stat.rdev;
        return 0;
    }
    int err = realfs.fstat(fd, fake_stat);
    if (err < 0)
        return err;
    db_begin_read(fs);
    struct shellix_stat shellixstat;
    if (!inode_read_stat_if_exist(fs, fd->fake_inode, &shellixstat)) {
        db_rollback(fs);
        return _ENOENT;
    }
    db_commit(fs);
    fake_stat->inode = fd->fake_inode;
    fake_stat->mode = shellixstat.mode;
    fake_stat->uid = shellixstat.uid;
    fake_stat->gid = shellixstat.gid;
    fake_stat->rdev = shellixstat.rdev;
    return 0;
}

static void fake_stat_setattr(struct shellix_stat *shellixstat, struct attr attr) {
    switch (attr.type) {
        case attr_uid:
            shellixstat->uid = attr.uid;
            break;
        case attr_gid:
            shellixstat->gid = attr.gid;
            break;
        case attr_mode:
            shellixstat->mode = (shellixstat->mode & S_IFMT) | (attr.mode & ~S_IFMT);
            break;
        case attr_size:
            die("attr_size should be handled by realfs");
    }
}

// The owner and permissions are only in the database. Set the real file's permissions to what they already are, so that
// its ctime changes like on Linux.
static void touch_ctime(int at, const char *path) {
    struct stat stat;
    if (path == NULL) {
        if (fstat(at, &stat) == 0)
            fchmod(at, stat.st_mode & 07777);
    } else if (fstatat(at, fix_path(path), &stat, AT_SYMLINK_NOFOLLOW) == 0) {
        fchmodat(at, fix_path(path), stat.st_mode & 07777, AT_SYMLINK_NOFOLLOW);
    }
}

static int fakefs_setattr(struct mount *mount, const char *path, struct attr attr) {
    struct fakefs_db *fs = &mount->fakefs;
    if (attr.type == attr_size)
        return realfs.setattr(mount, path, attr);
    db_begin_read(fs);
    struct shellix_stat shellixstat;
    ino_t inode;
    if (!path_read_stat(fs, path, &shellixstat, &inode)) {
        db_rollback(fs);
        return _ENOENT;
    }
    // tar, cp -a, npm and package managers set the owner and permissions of
    // every file they write, usually to what they already are: then there's
    // nothing to write, and no commit (the change time is still updated)
    struct shellix_stat old = shellixstat;
    fake_stat_setattr(&shellixstat, attr);
    if (memcmp(&old, &shellixstat, sizeof(old)) != 0)
        inode_write_stat(fs, inode, &shellixstat);
    db_commit(fs);
    touch_ctime(mount->root_fd, path);
    return 0;
}

static int fakefs_fsetattr(struct fd *fd, struct attr attr) {
    struct fakefs_db *fs = &fd->mount->fakefs;
    if (attr.type == attr_size)
        return realfs.fsetattr(fd, attr);
    /* If the inode has no meta.db row, apply the change to the host file. */
    db_begin_read(fs);
    struct shellix_stat shellixstat;
    bool in_meta = inode_read_stat_if_exist(fs, fd->fake_inode, &shellixstat);
    db_commit(fs);
    if (!in_meta) {
        switch (attr.type) {
            case attr_mode:
                if (fchmod(fd->real_fd, attr.mode) < 0)
                    return errno_map();
                return 0;
            case attr_uid:
            case attr_gid:
                return 0;  /* host EPERM expected; ignore (matches realfs) */
            default:
                return 0;
        }
    }
    struct shellix_stat changed = shellixstat;
    fake_stat_setattr(&changed, attr);
    if (memcmp(&changed, &shellixstat, sizeof(changed)) != 0) {
        db_begin_write(fs);
        // read again under the write lock, in case it changed in between
        if (inode_read_stat_if_exist(fs, fd->fake_inode, &shellixstat)) {
            fake_stat_setattr(&shellixstat, attr);
            inode_write_stat(fs, fd->fake_inode, &shellixstat);
        }
        db_commit(fs);
    }
    touch_ctime(fd->real_fd, NULL);
    return 0;
}

static int fakefs_mkdir(struct mount *mount, const char *path, mode_t_ mode) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_write(fs);
    int err = realfs.mkdir(mount, path, 0777);
    if (err < 0) {
        db_rollback(fs);
        return err;
    }
    struct shellix_stat shellixstat;
    shellixstat.mode = mode | S_IFDIR;
    shellixstat.uid = current->euid;
    shellixstat.gid = current->egid;
    shellixstat.rdev = 0;
    path_create(fs, path, &shellixstat);
    db_commit(fs);
    return 0;
}

static ssize_t file_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    // broken symlinks can't be included in an iOS app or else Xcode craps out
    int fd = openat(mount->root_fd, fix_path(path), O_RDONLY);
    if (fd < 0)
        return errno_map();
    int err = read(fd, buf, bufsize);
    close(fd);
    if (err < 0)
        return errno_map();
    return err;
}

static ssize_t fakefs_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_read(fs);
    struct shellix_stat shellixstat;
    if (!path_read_stat(fs, path, &shellixstat, NULL)) {
        db_rollback(fs);
        return _ENOENT;
    }
    if (!S_ISLNK(shellixstat.mode)) {
        db_rollback(fs);
        return _EINVAL;
    }
    ssize_t err = realfs.readlink(mount, path, buf, bufsize);
    if (err == _EINVAL)
        err = file_readlink(mount, path, buf, bufsize);
    db_commit(fs);
    return err;
}

static int fakefs_readdir(struct fd *fd, struct dir_entry *entry) {
    assert(fd->ops == &fakefs_fdops);
    int res;
retry:
    res = realfs_fdops.readdir(fd, entry);
    if (res <= 0)
        return res;

    // this is annoying
    char entry_path[MAX_PATH + 1];
    realfs_getpath(fd, entry_path);

    if (strcmp(entry->name, "..") == 0) {
        if (strcmp(entry_path, "") != 0) {
            *strrchr(entry_path, '/') = '\0';
        }
    } else if (strcmp(entry->name, ".") != 0) {
        // god I don't know what to do if this would overflow
        strcat(entry_path, "/");
        strcat(entry_path, entry->name);
    }

    struct fakefs_db *fs = &fd->mount->fakefs;
    db_begin_read(fs);
    entry->inode = path_get_inode(fs, entry_path);
    db_commit(fs);

    // no inode? skip this entry to avoid crashes
    if (entry->inode == 0)
        goto retry;
    return res;
}

static struct fd_ops fakefs_fdops;
static void __attribute__((constructor)) init_fake_fdops(void) {
    fakefs_fdops = realfs_fdops;
    fakefs_fdops.readdir = fakefs_readdir;
}

static int fakefs_mount(struct mount *mount) {
    char db_path[PATH_MAX];
    strcpy(db_path, mount->source);
    char *basename = strrchr(db_path, '/') + 1;
    assert(strcmp(basename, "data") == 0);
    strcpy(basename, "meta.db");

    // do this now so rebuilding can use root_fd
    int err = realfs.mount(mount);
    if (err < 0)
        return err;

    err = fake_db_init(&mount->fakefs, db_path, mount->root_fd);
    if (err < 0)
        return err;


    return 0;
}

static int fakefs_umount(struct mount *mount) {
    int err = fake_db_deinit(&mount->fakefs);
    if (err != SQLITE_OK) {
        printk("sqlite failed to close: %d\n", err);
    }
    /* return realfs.umount(mount); */
    return 0;
}

static void fakefs_inode_orphaned(struct mount *mount, ino_t inode) {
    struct fakefs_db *fs = &mount->fakefs;
    db_begin_write(fs);
    sqlite3_bind_int64(fs->stmt.try_cleanup_inode, 1, inode);
    db_exec_reset(fs, fs->stmt.try_cleanup_inode);
    fake_cache_forget_inode(fs, inode);
    inode_clear_orphan(fs, inode);
    db_commit(fs);
}

const struct fs_ops fakefs = {
    .name = "fake", .magic = 0x66616b65,
    .mount = fakefs_mount,
    .umount = fakefs_umount,
    .statfs = realfs_statfs,
    .open = fakefs_open,
    .readlink = fakefs_readlink,
    .link = fakefs_link,
    .link_fd = fakefs_link_fd,
    .unlink = fakefs_unlink,
    .rename = fakefs_rename,
    .symlink = fakefs_symlink,
    .mknod = fakefs_mknod,

    .close = realfs_close,
    .stat = fakefs_stat,
    .stat_owner = fakefs_stat_owner,
    .fstat = fakefs_fstat,
    .flock = realfs_flock,
    .setattr = fakefs_setattr,
    .fsetattr = fakefs_fsetattr,
    .getpath = realfs_getpath,
    .utime = realfs_utime,

    .mkdir = fakefs_mkdir,
    .rmdir = fakefs_rmdir,

    .inode_orphaned = fakefs_inode_orphaned,
};

// A fakefs in a temporary folder, see fs/tmp.c
int tmpfs_mount(struct mount *mount);
int tmpfs_umount(struct mount *mount);
const struct fs_ops tmpfs = {
    .name = "tmpfs", .magic = 0x01021994,
    .mount = tmpfs_mount,
    .umount = tmpfs_umount,
    .statfs = realfs_statfs,
    .open = fakefs_open,
    .readlink = fakefs_readlink,
    .link = fakefs_link,
    .link_fd = fakefs_link_fd,
    .unlink = fakefs_unlink,
    .rename = fakefs_rename,
    .symlink = fakefs_symlink,
    .mknod = fakefs_mknod,

    .close = realfs_close,
    .stat = fakefs_stat,
    .stat_owner = fakefs_stat_owner,
    .fstat = fakefs_fstat,
    .flock = realfs_flock,
    .setattr = fakefs_setattr,
    .fsetattr = fakefs_fsetattr,
    .getpath = realfs_getpath,
    .utime = realfs_utime,

    .mkdir = fakefs_mkdir,
    .rmdir = fakefs_rmdir,

    .inode_orphaned = fakefs_inode_orphaned,
};
