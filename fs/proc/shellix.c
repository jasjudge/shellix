#include "kernel/flightlog.h"
#include "fs/proc.h"
#include "fs/proc/shellix.h"
#include "kernel/errno.h"
#include "fs/poll.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "fs/fsprof.h"

const char *proc_shellix_version = "";
char **(*get_all_defaults_keys)(void);
char *(*get_friendly_name)(const char *name);
char *(*get_underlying_name)(const char *name);
bool (*get_user_default)(const char *name, char **buffer, size_t *size);
bool (*set_user_default)(const char *name, char *buffer, size_t size);
bool (*remove_user_default)(const char *name);
char *(*get_documents_directory)(void);
int (*proc_shellix_keepalive_control)(const char *data, size_t size);
void (*proc_shellix_keepalive_describe)(char *buf, size_t size);
int (*proc_shellix_share)(const char *host_dir);
int (*proc_shellix_open)(const char *link);
bool (*proc_shellix_clipboard_has_image)(void);
bool (*proc_shellix_clipboard_has_text)(void);
ssize_t (*proc_shellix_clipboard_read_file)(const char *extension, char *buf, size_t size, off_t off);
void (*proc_shellix_report_name)(char *buf, size_t size);
int (*proc_shellix_report_write)(const char *data, size_t size, off_t off);

static int proc_shellix_show_colors(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf,
                "\x1B[30m" "gYw" "\x1B[39m "
                "\x1B[31m" "gYw" "\x1B[39m "
                "\x1B[32m" "gYw" "\x1B[39m "
                "\x1B[33m" "gYw" "\x1B[39m "
                "\x1B[34m" "gYw" "\x1B[39m "
                "\x1B[35m" "gYw" "\x1B[39m "
                "\x1B[36m" "gYw" "\x1B[39m "
                "\x1B[37m" "gYw" "\x1B[39m" "\n\x1B[7m"
                "\x1B[40m" "gYw" "\x1B[39m "
                "\x1B[41m" "gYw" "\x1B[39m "
                "\x1B[42m" "gYw" "\x1B[39m "
                "\x1B[43m" "gYw" "\x1B[39m "
                "\x1B[44m" "gYw" "\x1B[39m "
                "\x1B[45m" "gYw" "\x1B[39m "
                "\x1B[46m" "gYw" "\x1B[39m "
                "\x1B[47m" "gYw" "\x1B[39m" "\x1B[0m\x1B[1m\n"
                "\x1B[90m" "gYw" "\x1B[39m "
                "\x1B[91m" "gYw" "\x1B[39m "
                "\x1B[92m" "gYw" "\x1B[39m "
                "\x1B[93m" "gYw" "\x1B[39m "
                "\x1B[94m" "gYw" "\x1B[39m "
                "\x1B[95m" "gYw" "\x1B[39m "
                "\x1B[96m" "gYw" "\x1B[39m "
                "\x1B[97m" "gYw" "\x1B[39m" "\n\x1B[7m"
                "\x1B[100m" "gYw" "\x1B[39m "
                "\x1B[101m" "gYw" "\x1B[39m "
                "\x1B[102m" "gYw" "\x1B[39m "
                "\x1B[103m" "gYw" "\x1B[39m "
                "\x1B[104m" "gYw" "\x1B[39m "
                "\x1B[105m" "gYw" "\x1B[39m "
                "\x1B[106m" "gYw" "\x1B[39m "
                "\x1B[107m" "gYw" "\x1B[39m" "\x1B[0m\n"
                );
    return 0;
}

static int proc_shellix_show_documents(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    if (get_documents_directory == NULL) {
        proc_printf(buf, "\n");
        return 0;
    }
    char *directory = get_documents_directory();
    proc_printf(buf, "%s\n", directory);
    free(directory);
    return 0;
}

static void proc_shellix_defaults_getname(struct proc_entry *entry, char *buf) {
    strcpy(buf, entry->name);
}

static int proc_shellix_defaults_readlink(struct proc_entry *entry, char *buf) {
    char *name = get_underlying_name(entry->name);
    sprintf(buf, "../.defaults/%s", name);
    free(name);
    return 0;
}

static int proc_shellix_underlying_defaults_show(struct proc_entry *entry, struct proc_data *data) {
    size_t size;
    char *buffer;
    if (get_user_default == NULL || !get_user_default(entry->name, &buffer, &size))
        return _EIO;
    proc_buf_append(data, buffer, size);
    free(buffer);
    return 0;
}

static int proc_shellix_underlying_defaults_update(struct proc_entry *entry, struct proc_data *data) {
    if (set_user_default == NULL || !set_user_default(entry->name, data->data, data->size))
        return _EIO;
    return 0;
}

static int proc_shellix_underlying_defaults_unlink(struct proc_entry *entry) {
    return (remove_user_default != NULL && remove_user_default(entry->name)) ? 0 : _EIO;
}

static int proc_shellix_defaults_unlink(struct proc_entry *entry) {
    char *name = get_underlying_name(entry->name);
    int err = remove_user_default(name) ? 0 : _EIO;
    free(name);
    return err;
}

struct proc_dir_entry proc_shellix_underlying_defaults_fd = { NULL,
    .getname = proc_shellix_defaults_getname,
    .show = proc_shellix_underlying_defaults_show,
    .update = proc_shellix_underlying_defaults_update,
    .unlink = proc_shellix_underlying_defaults_unlink,
};
struct proc_dir_entry proc_shellix_defaults_fd = { NULL, S_IFLNK,
    .getname = proc_shellix_defaults_getname,
    .readlink = proc_shellix_defaults_readlink,
    .unlink = proc_shellix_defaults_unlink,
};

static void get_child_names(struct proc_entry *entry, unsigned long index) {
    if (index == 0 || entry->child_names == NULL) {
        if (entry->child_names != NULL)
            free_string_array(entry->child_names);
        if (get_all_defaults_keys == NULL) {
            entry->child_names = NULL;
        } else {
            entry->child_names = get_all_defaults_keys();
        }
    }
}

static bool proc_shellix_underlying_defaults_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    get_child_names(entry, *index);
    if (entry->child_names == NULL || entry->child_names[*index] == NULL)
        return false;
    next_entry->meta = &proc_shellix_underlying_defaults_fd;
    next_entry->name = strdup(entry->child_names[*index]);
    (*index)++;
    return true;
}

static bool proc_shellix_defaults_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    get_child_names(entry, *index);
    char *friendly_name;
    do {
        const char *name = NULL;
        if (entry->child_names != NULL) {
            name = entry->child_names[*index];
        }
        if (name == NULL)
            return false;
        friendly_name = get_friendly_name(name);
        (*index)++;
    } while (friendly_name == NULL);
    next_entry->meta = &proc_shellix_defaults_fd;
    next_entry->name = friendly_name;
    return true;
}

static int proc_shellix_show_version(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "%s\n", proc_shellix_version);
    return 0;
}

#ifdef SHELLIX_JIT
#include "asbestos/guest-arm64/jit.h"
// Whether the JIT / AOT images are in use (asbestos/guest-arm64/jit.h).
static int proc_shellix_show_jit(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    size_t size = 16384;
    char *text = malloc(size);
    if (text == NULL)
        return _ENOMEM;
    jit_describe(text, size);
    proc_printf(buf, "%s", text);
    free(text);
    return 0;
}
// pwrite, not update: an unknown command fails the write.
static ssize_t proc_shellix_write_jit(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t UNUSED(off)) {
    return jit_control(data->data, data->size) == 0 ? (ssize_t) data->size : _EINVAL;
}
#endif

// [T-shellix-poll-spin-guard] Poll wakeup counters and guard switches (fs/poll.c).
static int proc_shellix_show_poll_spin(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    char text[512];
    poll_spin_describe(text, sizeof(text));
    proc_printf(buf, "%s", text);
    return 0;
}
static ssize_t proc_shellix_write_poll_spin(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t UNUSED(off)) {
    return poll_spin_control(data->data, data->size) == 0 ? (ssize_t) data->size : _EINVAL;
}

// Where file operations spend their time (fs/fsprof.c)
static int proc_shellix_show_fsprof(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    char text[1024];
    fsprof_describe(text, sizeof(text));
    proc_printf(buf, "%s", text);
    return 0;
}
static ssize_t proc_shellix_write_fsprof(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t UNUSED(off)) {
    fsprof_reset();
    return (ssize_t) data->size;
}

static int proc_shellix_show_keepalive(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    if (proc_shellix_keepalive_describe == NULL) {
        proc_printf(buf, "unavailable: this only works in the app\n");
        return 0;
    }
    char text[512];
    proc_shellix_keepalive_describe(text, sizeof(text));
    proc_printf(buf, "%s", text);
    return 0;
}
static ssize_t proc_shellix_write_keepalive(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t UNUSED(off)) {
    if (proc_shellix_keepalive_control == NULL)
        return _ENOTSUP;
    int err = proc_shellix_keepalive_control(data->data, data->size);
    if (err == -2)
        return _ENOTSUP;
    return err == 0 ? (ssize_t) data->size : _EINVAL;
}

// Copies one file from the guest into dir on the host. path is resolved like open() in the
// process that writes to /proc/shellix/share, so relative paths and all mounts work.
static int share_copy(const char *path, const char *dir) {
    struct statbuf stat;
    int err = generic_statat(AT_PWD, path, &stat, true);
    if (err < 0)
        return err;
    if ((stat.mode & S_IFMT) == S_IFDIR)
        return _EISDIR;
    if ((stat.mode & S_IFMT) != S_IFREG)
        return _EINVAL;
    struct fd *fd = generic_open(path, O_RDONLY_, 0);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    char host_path[MAX_PATH + 64];
    snprintf(host_path, sizeof(host_path), "%s/%s", dir, name);
    int out = open(host_path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (out < 0) {
        fd_close(fd);
        return errno == EEXIST ? _EEXIST : _EIO;
    }
    char *buf = malloc(1 << 16);
    ssize_t n;
    err = 0;
    while ((n = fd->ops->read(fd, buf, 1 << 16)) > 0) {
        if (write(out, buf, n) != n) {
            err = _ENOSPC;
            break;
        }
    }
    if (n < 0)
        err = (int) n;
    free(buf);
    close(out);
    fd_close(fd);
    return err;
}

static void share_cleanup(const char *dir) {
    char cmd[MAX_PATH + 64];
    DIR *d = opendir(dir);
    if (d != NULL) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            snprintf(cmd, sizeof(cmd), "%s/%s", dir, e->d_name);
            unlink(cmd);
        }
        closedir(d);
    }
    rmdir(dir);
}

static int proc_shellix_show_share(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "Write file paths here, one per line, to share them with the share sheet. The share command does this.\n");
    return 0;
}

static ssize_t proc_shellix_write_share(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t UNUSED(off)) {
    if (proc_shellix_share == NULL)
        return _ENOTSUP;
    const char *tmp = getenv("TMPDIR");
    char dir[MAX_PATH];
    snprintf(dir, sizeof(dir), "%s/shellix-share-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (mkdtemp(dir) == NULL)
        return _EIO;
    int err = 0, count = 0;
    char path[MAX_PATH];
    size_t start = 0;
    while (start < data->size && err == 0) {
        size_t end = start;
        while (end < data->size && data->data[end] != '\n')
            end++;
        size_t len = end - start;
        if (len >= sizeof(path)) {
            err = _ENAMETOOLONG;
        } else if (len > 0) {
            memcpy(path, data->data + start, len);
            path[len] = '\0';
            err = share_copy(path, dir);
            count++;
        }
        start = end + 1;
    }
    if (err == 0 && count == 0)
        err = _EINVAL;
    if (err == 0 && proc_shellix_share(dir) != 0)
        err = _EAGAIN;
    if (err != 0) {
        share_cleanup(dir);
        return err;
    }
    return (ssize_t) data->size;
}

// What can be pasted, with the names that xclip uses
static int proc_shellix_show_clipboard(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    if (proc_shellix_clipboard_has_image == NULL)
        return _ENOTSUP;
    if (proc_shellix_clipboard_has_image())
        proc_printf(buf, "image/png\n");
    if (proc_shellix_clipboard_has_text())
        proc_printf(buf, "UTF8_STRING\ntext/plain\n");
    return 0;
}
static ssize_t proc_shellix_pread_clipboard_file(struct proc_entry *entry, struct proc_data *data, off_t off) {
    if (proc_shellix_clipboard_read_file == NULL)
        return _ENOTSUP;
    const char *extension = strrchr(entry->meta->name, '.') + 1;
    ssize_t n = proc_shellix_clipboard_read_file(extension, data->data, data->size, off);
    return n < 0 ? _ENODATA : n;
}

static int proc_shellix_show_report(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    if (proc_shellix_report_name == NULL)
        return _ENOTSUP;
    char name[256] = {};
    proc_shellix_report_name(name, sizeof(name));
    proc_printf(buf, "%s\n", name);
    return 0;
}

static ssize_t proc_shellix_write_report(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t off) {
    if (proc_shellix_report_write == NULL)
        return _ENOTSUP;
    // a report is text, and 8 MB is far more than shellix-test writes
    if (off < 0 || off + (off_t) data->size > (8 << 20))
        return _EFBIG;
    if (proc_shellix_report_write(data->data, data->size, off) != 0)
        return _EIO;
    return (ssize_t) data->size;
}

static int proc_shellix_show_log(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    return flightlog_show(buf, false);
}
static int proc_shellix_show_log_old(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    return flightlog_show(buf, true);
}

static int proc_shellix_show_open(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "Write a link here to open it in Safari or another app. The open command does this.\n");
    return 0;
}

static ssize_t proc_shellix_write_open(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t UNUSED(off)) {
    if (proc_shellix_open == NULL)
        return _ENOTSUP;
    char link[8192];
    size_t len = data->size;
    while (len > 0 && data->data[len - 1] == '\n')
        len--;
    if (len >= sizeof(link))
        return _ENAMETOOLONG;
    memcpy(link, data->data, len);
    link[len] = '\0';
    // A link starts with what kind it is, like https:
    size_t kind = strspn(link, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+.-");
    if (kind == 0 || link[kind] != ':' || link[kind + 1] == '\0')
        return _EINVAL;
    for (size_t i = 0; i < len; i++) {
        if ((unsigned char) link[i] <= ' ' || link[i] == 0x7f)
            return _EINVAL;
    }
    return proc_shellix_open(link) == 0 ? (ssize_t) data->size : _EINVAL;
}

struct proc_children proc_shellix_children = PROC_CHILDREN({
    {"clipboard", .show = proc_shellix_show_clipboard},
    {"clipboard.gif", .pread = proc_shellix_pread_clipboard_file},
    {"clipboard.jpg", .pread = proc_shellix_pread_clipboard_file},
    {"clipboard.pdf", .pread = proc_shellix_pread_clipboard_file},
    {"clipboard.png", .pread = proc_shellix_pread_clipboard_file},
    {"clipboard.webp", .pread = proc_shellix_pread_clipboard_file},
    {"colors", .show = proc_shellix_show_colors},
    {".defaults", S_IFDIR, .readdir = proc_shellix_underlying_defaults_readdir},
    {"defaults", S_IFDIR, .readdir = proc_shellix_defaults_readdir},
    {"documents", .show = proc_shellix_show_documents},
    {"fsprof", .show = proc_shellix_show_fsprof, .pwrite = proc_shellix_write_fsprof},
#ifdef SHELLIX_JIT
    {"jit", .show = proc_shellix_show_jit, .pwrite = proc_shellix_write_jit},
#endif
    {"keepalive", .show = proc_shellix_show_keepalive, .pwrite = proc_shellix_write_keepalive},
    {"log", .show = proc_shellix_show_log},
    {"log.old", .show = proc_shellix_show_log_old},
    {"open", .show = proc_shellix_show_open, .pwrite = proc_shellix_write_open},
    {"poll_spin", .show = proc_shellix_show_poll_spin, .pwrite = proc_shellix_write_poll_spin},
    {"report", .show = proc_shellix_show_report, .pwrite = proc_shellix_write_report},
    {"share", .show = proc_shellix_show_share, .pwrite = proc_shellix_write_share},
    {"version", .show = proc_shellix_show_version},
});
