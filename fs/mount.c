#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/inotify.h"
#include "fs/dev.h"
#include "fs/path.h"
#include "fs/stat.h"
#include "fs/real.h"

#define MAX_FILESYSTEMS 10
static const struct fs_ops *filesystems[MAX_FILESYSTEMS] = {
    &realfs,
    &procfs,
    &devptsfs,
    &tmpfs,
};

void fs_register(const struct fs_ops *fs) {
    for (unsigned i = 0; i < MAX_FILESYSTEMS; i++) {
        if (filesystems[i] == NULL) {
            filesystems[i] = fs;
            return;
        }
    }
    assert(!"reached filesystem limit");
}

const struct fs_ops *fs_by_index(unsigned i) {
    return i < MAX_FILESYSTEMS ? filesystems[i] : NULL;
}

// === MOUNT CACHE: Thread-local cache for mount lookups ===
// Most file operations use the same mount point (e.g., realfs at "/")
// Caching the last lookup can save repeated list traversals
static __thread struct mount *last_mount_cache = NULL;
static __thread uint64_t mount_cache_version = 0;
static uint64_t global_mount_version = 0;  // Incremented on mount/umount

// Check if cached mount is valid for given path
static inline bool mount_cache_check(struct mount *cached, const char *path) {
    if (cached == NULL)
        return false;

    // Check if mount table changed (mount/umount invalidates cache)
    if (mount_cache_version != global_mount_version)
        return false;

    // Check if path is under cached mount point
    size_t n = strlen(cached->point);
    if (n == 0) {
        // Root mount: only cache if path doesn't start with any other mount point
        // For now, don't cache root mount lookups since they're ambiguous
        return false;
    }
    return (strncmp(path, cached->point, n) == 0 &&
            (path[n] == '/' || path[n] == '\0'));
}

struct mount *mount_find(char *path) {
    assert(path_is_normalized(path));

    // === FAST PATH: Check thread-local cache ===
    struct mount *cached = last_mount_cache;
    if (mount_cache_check(cached, path)) {
        // Cache hit - just increment refcount
        lock(&mounts_lock);
        cached->refcount++;
        unlock(&mounts_lock);
        return cached;
    }

    // === SLOW PATH: Full mount table search ===
    lock(&mounts_lock);
    struct mount *mount = NULL;
    assert(!list_empty(&mounts)); // this would mean there's no root FS mounted
    list_for_each_entry(&mounts, mount, mounts) {
        size_t n = strlen(mount->point);
        if (strncmp(path, mount->point, n) == 0 && (path[n] == '/' || path[n] == '\0')) {
            break;
        }
    }
    mount->refcount++;

    // Update cache
    last_mount_cache = mount;
    mount_cache_version = global_mount_version;

    unlock(&mounts_lock);
    return mount;
}

void mount_retain(struct mount *mount) {
    lock(&mounts_lock);
    mount->refcount++;
    unlock(&mounts_lock);
}

void mount_release(struct mount *mount) {
    lock(&mounts_lock);
    mount->refcount--;
    unlock(&mounts_lock);
}

static void mount_insert(struct mount *new_mount);

int do_mount(const struct fs_ops *fs, const char *source, const char *point, const char *info, int flags) {
    struct mount *new_mount = malloc(sizeof(struct mount));
    if (new_mount == NULL)
        return _ENOMEM;
    new_mount->point = strdup(point);
    new_mount->source = strdup(source);
    new_mount->info = strdup(info);
    new_mount->flags = flags;
    new_mount->fs = fs;
    new_mount->data = NULL;
    new_mount->refcount = 0;
    new_mount->bind_target = NULL;
    new_mount->bind_root = NULL;
    new_mount->shown_source = NULL;
    new_mount->dev = new_mount->host_dev = 0;
    new_mount->root_fd = -1;
    if (fs->mount) {
        int err = fs->mount(new_mount);
        if (err < 0) {
            free((void *) new_mount->point);
            free((void *) new_mount->source);
            free(new_mount);
            return err;
        }
    }

    if (new_mount->point[0] != '\0') {
        struct stat root_stat;
        if (new_mount->root_fd >= 0 && fstat(new_mount->root_fd, &root_stat) == 0)
            new_mount->host_dev = dev_fake_from_real(root_stat.st_dev);
        // Like Linux does for filesystems that aren't on a disk
        static _Atomic unsigned last_minor = 0;
        new_mount->dev = dev_make(0, ++last_minor);
    }

    mount_insert(new_mount);
    return 0;
}

void mount_fix_dev(struct mount *mount, struct statbuf *stat) {
    if (mount->dev != 0 && (stat->dev == 0 || stat->dev == mount->host_dev))
        stat->dev = mount->dev;
}

static void mount_insert(struct mount *new_mount) {
    // the list must stay in descending order of mount point length
    struct mount *mount;
    list_for_each_entry(&mounts, mount, mounts) {
        if (strlen(mount->point) <= strlen(new_mount->point))
            break;
    }
    list_add_before(&mount->mounts, &new_mount->mounts);
    path_cache_invalidate();

    // Invalidate all mount caches
    global_mount_version++;
}

// The mount that has a normalized path in it, without taking a reference.
// Must hold mounts_lock.
static struct mount *mount_find_locked(const char *path) {
    struct mount *mount;
    list_for_each_entry(&mounts, mount, mounts) {
        size_t n = strlen(mount->point);
        if (strncmp(path, mount->point, n) == 0 && (path[n] == '/' || path[n] == '\0'))
            return mount;
    }
    return NULL;
}

// Shows source (a normalized path) at point too. Must hold mounts_lock.
int do_bind_mount(const char *source, const char *point, int flags) {
    struct mount *target = mount_find_locked(source);
    if (target == NULL)
        return _ENOENT;
    const char *rest = source + strlen(target->point);
    char root[MAX_PATH];
    // A bind mount of a bind mount goes straight to the first one's mount
    const char *prefix = target->bind_target != NULL ? target->bind_root : "";
    if (strlen(prefix) + strlen(rest) >= sizeof(root))
        return _ENAMETOOLONG;
    strcpy(root, prefix);
    strcat(root, rest);
    if (target->bind_target != NULL)
        target = target->bind_target;

    struct mount *new_mount = malloc(sizeof(struct mount));
    if (new_mount == NULL)
        return _ENOMEM;
    *new_mount = (struct mount) {};
    new_mount->point = strdup(point);
    new_mount->source = strdup(source[0] == '\0' ? "/" : source);
    new_mount->info = strdup("");
    new_mount->bind_root = strdup(root);
    new_mount->flags = flags;
    new_mount->fs = target->fs;
    new_mount->root_fd = -1;
    new_mount->bind_target = target;
    target->refcount++;
    mount_insert(new_mount);
    return 0;
}

int mount_remove(struct mount *mount) {
    if (mount->refcount != 0)
        return _EBUSY;

    inotify_unmounted(mount);
    if (mount->bind_target != NULL) {
        // Nothing of the filesystem's own belongs to a bind mount
        mount->bind_target->refcount--;
        free((void *) mount->bind_root);
    } else if (mount->fs->umount) {
        mount->fs->umount(mount);
    }
    list_remove(&mount->mounts);
    path_cache_invalidate();
    free((void *) mount->shown_source);
    free((void *) mount->info);
    free((void *) mount->source);
    free((void *) mount->point);
    free(mount);

    // Invalidate all mount caches
    global_mount_version++;

    return 0;
}

int do_umount(const char *point) {
    struct mount *mount;
    bool found = false;
    list_for_each_entry(&mounts, mount, mounts) {
        if (strcmp(point, mount->point) == 0) {
            found = true;
            break;
        }
    }
    if (!found)
        return _EINVAL;
    return mount_remove(mount);
}

// FIXME: this is shit
bool mount_param_flag(const char *info, const char *flag) {
    while (*info != '\0') {
        if (strncmp(info, flag, strlen(flag)) == 0)
            return true;
        info += strcspn(info, ",");
    }
    return false;
}

#define MS_SUPPORTED (MS_READONLY_|MS_NOSUID_|MS_NODEV_|MS_NOEXEC_|MS_SILENT_|MS_REMOUNT_|MS_BIND_|MS_REC_)
#define MS_FLAGS (MS_READONLY_|MS_NOSUID_|MS_NODEV_|MS_NOEXEC_)

// Changes the flags of what's mounted at point
static int do_remount(const char *point, int flags) {
    lock(&mounts_lock);
    struct mount *mount;
    int err = _EINVAL;
    list_for_each_entry(&mounts, mount, mounts) {
        if (strcmp(mount->point, point) == 0) {
            mount->flags = flags & MS_FLAGS;
            err = 0;
            break;
        }
    }
    unlock(&mounts_lock);
    return err;
}

dword_t sys_mount(addr_t source_addr, addr_t point_addr, addr_t type_addr, dword_t flags, addr_t data_addr) {
    // Bind mounts and remounts don't need a source or type
    char source[MAX_PATH] = "";
    if (source_addr != 0 && user_read_string(source_addr, source, sizeof(source)))
        return _EFAULT;
    char point_raw[MAX_PATH];
    if (user_read_string(point_addr, point_raw, sizeof(point_raw)))
        return _EFAULT;
    char data[MAX_PATH] = "";
    if (data_addr != 0) {
        if (user_read_string(data_addr, data, sizeof(data)))
            return _EFAULT;
    }
    char type[100] = "";
    if (type_addr != 0 && user_read_string(type_addr, type, sizeof(type)))
        return _EFAULT;
    STRACE("mount(\"%s\", \"%s\", \"%s\", %#x, \"%s\")", source, point_raw, type, flags, data_addr != 0 ? data : NULL);

    if (flags & ~MS_SUPPORTED) {
        FIXME("missing mount flags %#x", flags & ~MS_SUPPORTED);
        return _EINVAL;
    }

    if (flags & (MS_REMOUNT_|MS_BIND_)) {
        struct statbuf point_stat;
        int err = generic_statat(AT_PWD, point_raw, &point_stat, true);
        if (err < 0)
            return err;
        char point[MAX_PATH];
        err = path_normalize(AT_PWD, point_raw, point, N_SYMLINK_FOLLOW);
        if (err < 0)
            return err;
        if (flags & MS_REMOUNT_)
            return do_remount(point, flags);

        // MS_REC would include the mounts inside source too. Those aren't
        // shown, like a bind mount without MS_REC.
        struct statbuf source_stat;
        err = generic_statat(AT_PWD, source, &source_stat, true);
        if (err < 0)
            return err;
        if (S_ISDIR(source_stat.mode) != S_ISDIR(point_stat.mode))
            return _ENOTDIR;
        char source_path[MAX_PATH];
        err = path_normalize(AT_PWD, source, source_path, N_SYMLINK_FOLLOW);
        if (err < 0)
            return err;
        lock(&mounts_lock);
        err = do_bind_mount(source_path, point, flags & MS_FLAGS);
        unlock(&mounts_lock);
        return err;
    }

    const struct fs_ops *fs = NULL;
    for (size_t i = 0; i < sizeof(filesystems)/sizeof(filesystems[0]); i++) {
        if (filesystems[i] && (strcmp(filesystems[i]->name, type) == 0)) {
            fs = filesystems[i];
            break;
        }
    }
    if (fs == NULL)
        return _EINVAL;

    struct statbuf stat;
    int err = generic_statat(AT_PWD, point_raw, &stat, true);
    if (err < 0)
        return err;
    if (!S_ISDIR(stat.mode))
        return _ENOTDIR;

    char point[MAX_PATH];
    err = path_normalize(AT_PWD, point_raw, point, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;

    lock(&mounts_lock);
    err = do_mount(fs, source, point, data, flags & MS_FLAGS);
    unlock(&mounts_lock);
    return err;
}

#define UMOUNT_NOFOLLOW_ 8

dword_t sys_umount2(addr_t target_addr, dword_t flags) {
    char target_raw[MAX_PATH];
    if (user_read_string(target_addr, target_raw, sizeof(target_raw)))
        return _EFAULT;
    char target[MAX_PATH];
    int err = path_normalize(AT_PWD, target_raw, target,
            flags & UMOUNT_NOFOLLOW_ ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;

    lock(&mounts_lock);
    err = do_umount(target);
    unlock(&mounts_lock);
    return err;
}

struct list mounts = {&mounts, &mounts};
lock_t mounts_lock = LOCK_INITIALIZER;
