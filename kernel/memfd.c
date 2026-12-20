#include <string.h>
#include "kernel/inotify.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/path.h"

// memfd_create(2): a file that isn't in any directory. This makes a normal file and deletes
// it, so that everything that works with files works with this.

#define MFD_CLOEXEC_ 1
#define MFD_ALLOW_SEALING_ 2
#define MFD_HUGETLB_ 4
#define MFD_NOEXEC_SEAL_ 8
#define MFD_EXEC_ 16

#define F_SEAL_SEAL_ 1
#define F_SEAL_SHRINK_ 2
#define F_SEAL_GROW_ 4
#define F_SEAL_WRITE_ 8
#define F_SEAL_FUTURE_WRITE_ 16
#define F_SEAL_ALL_ 31

struct fd *memfd_open(int mode) {
    static atomic_uint counter = 0;
    static const char *const dirs[] = {"/dev/shm", "/tmp"};
    struct fd *fd = ERR_PTR(_ENOENT);
    for (size_t i = 0; i < array_size(dirs) && IS_ERR(fd); i++) {
        char path[60];
        snprintf(path, sizeof(path), "%s/.memfd-%d-%u", dirs[i], current->pid, counter++);
        inotify_set_quiet(true);
        fd = generic_open(path, O_RDWR_ | O_CREAT_ | O_EXCL_, mode);
        if (!IS_ERR(fd)) {
            fd->no_events = true;
            generic_unlinkat(AT_PWD, path);
        }
        inotify_set_quiet(false);
    }
    return fd;
}

fd_t sys_memfd_create(addr_t name_addr, uint_t flags) {
    char name[250];
    if (user_read_string(name_addr, name, sizeof(name)))
        return _EFAULT;
    STRACE("memfd_create(\"%s\", %#x)", name, flags);
    if (strnlen(name, sizeof(name)) == sizeof(name))
        return _EINVAL;
    if (flags & ~(MFD_CLOEXEC_|MFD_ALLOW_SEALING_|MFD_NOEXEC_SEAL_|MFD_EXEC_))
        return _EINVAL;

    struct fd *fd = memfd_open(flags & MFD_NOEXEC_SEAL_ ? 0666 : 0777);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    fd->is_memfd = true;
    fd->seals = flags & (MFD_ALLOW_SEALING_|MFD_NOEXEC_SEAL_) ? 0 : F_SEAL_SEAL_;
    return f_install(fd, flags & MFD_CLOEXEC_ ? O_CLOEXEC_ : 0);
}

static ssize_t sealed_write(struct fd *UNUSED(fd), const void *UNUSED(buf), size_t UNUSED(size)) {
    return _EPERM;
}
static ssize_t sealed_pwrite(struct fd *UNUSED(fd), const void *UNUSED(buf), size_t UNUSED(size), off_t UNUSED(off)) {
    return _EPERM;
}
static struct fd_ops sealed_ops;
static int (*unsealed_mmap)(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags);
static int sealed_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags) {
    if (flags & MMAP_SHARED && prot & P_WRITE)
        return _EPERM;
    return unsealed_mmap(fd, mem, start, pages, offset, prot, flags);
}

int memfd_get_seals(struct fd *fd) {
    if (!fd->is_memfd)
        return _EINVAL;
    return fd->seals;
}

bool memfd_is_sealed(struct fd *fd) {
    return fd->is_memfd && fd->seals & (F_SEAL_WRITE_|F_SEAL_FUTURE_WRITE_);
}

int memfd_add_seals(struct fd *fd, dword_t seals) {
    if (!fd->is_memfd || seals & ~F_SEAL_ALL_)
        return _EINVAL;
    lock(&fd->lock);
    if (fd->seals & F_SEAL_SEAL_) {
        unlock(&fd->lock);
        return _EPERM;
    }
    fd->seals |= seals;
    if (seals & (F_SEAL_WRITE_|F_SEAL_FUTURE_WRITE_) && fd->ops != &sealed_ops) {
        static lock_t init_lock = LOCK_INITIALIZER;
        lock(&init_lock);
        if (unsealed_mmap == NULL) {
            sealed_ops = *fd->ops;
            unsealed_mmap = fd->ops->mmap;
            sealed_ops.write = sealed_write;
            sealed_ops.pwrite = sealed_pwrite;
            sealed_ops.mmap = sealed_mmap;
        }
        unlock(&init_lock);
        fd->ops = &sealed_ops;
    }
    unlock(&fd->lock);
    return 0;
}

// Whether the size can be changed to this
int memfd_check_size(struct fd *fd, off_t_ size) {
    if (!fd->is_memfd || !(fd->seals & (F_SEAL_SHRINK_|F_SEAL_GROW_)))
        return 0;
    struct statbuf stat;
    int err = fd->mount->fs->fstat(fd, &stat);
    if (err < 0)
        return err;
    if ((qword_t) size < stat.size && fd->seals & F_SEAL_SHRINK_)
        return _EPERM;
    if ((qword_t) size > stat.size && fd->seals & F_SEAL_GROW_)
        return _EPERM;
    return 0;
}
