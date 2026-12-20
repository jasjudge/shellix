#ifndef KERNEL_INOTIFY_H
#define KERNEL_INOTIFY_H

#include "misc.h"
struct fd;
struct mount;
struct statbuf;

#define IN_ACCESS_ 0x1
#define IN_MODIFY_ 0x2
#define IN_ATTRIB_ 0x4
#define IN_CLOSE_WRITE_ 0x8
#define IN_CLOSE_NOWRITE_ 0x10
#define IN_OPEN_ 0x20
#define IN_MOVED_FROM_ 0x40
#define IN_MOVED_TO_ 0x80
#define IN_CREATE_ 0x100
#define IN_DELETE_ 0x200
#define IN_DELETE_SELF_ 0x400
#define IN_MOVE_SELF_ 0x800
#define IN_ALL_EVENTS_ 0xfff
#define IN_ISDIR_ 0x40000000

// Paths are inside of the mount, like the ones for fs_ops. Don't call these while holding the lock of an inode, or a
// filesystem's lock.

// Whether anything watches for one of these events. It's cheap, and the functions below check it too.
bool inotify_wanted(dword_t events);
// No events for what this thread does, for files that should stay invisible
void inotify_set_quiet(bool quiet);

// Something happened to a name in a folder: only for those who watch the folder
void inotify_name_event(struct mount *mount, const char *path, dword_t events, dword_t cookie);
// Something happened to a file: for those who watch it or the folder that it's in
void inotify_path_event(struct mount *mount, const char *path, dword_t events);
void inotify_fd_event(struct fd *fd, dword_t events);

// Call before removing or renaming something, and if it returns true, one of the next two afterwards
bool inotify_before_change(struct mount *mount, const char *path, struct statbuf *stat);
void inotify_unlinked(struct mount *mount, const struct statbuf *stat);
void inotify_renamed(struct mount *mount, const char *src, const char *dst, const struct statbuf *stat,
        const struct statbuf *replaced, bool exchange);

void inotify_inode_closed(struct mount *mount, ino_t inode);
void inotify_unmounted(struct mount *mount);

#endif
