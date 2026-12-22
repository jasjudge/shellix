#include <string.h>
#import <UIKit/UIKit.h>
#include "fs/poll.h"
#include "fs/dyndev.h"
#include "fs/path.h"
#include "kernel/errno.h"
#include "debug.h"
#include "fs/proc/shellix.h"
#include "kernel/calls.h"
#include "kernel/task.h"
#import "PasteboardDevice.h"

/**
 * buffer is dynamically sized buffer of size buffer_cap
 * All writes go to it, and buffer_len is length of data held in buffer
 */

// Prepare for fd separation
#define fd_priv(fd) fd->clipboard
typedef struct fd clip_fd;

#define INITIAL_BUFFER_CAP 1024
// 8MB: https://stackoverflow.com/a/3523175
#define MAXIMAL_BUFFER_CAP 8*1024*1024

// If pasteboard contents were changed since file was opened,
// all read operations on in return error
static int check_read_generation(clip_fd *fd) {
    UIPasteboard *pb = UIPasteboard.generalPasteboard;

    uint64_t pb_gen = (uint64_t) pb.changeCount;
    uint64_t fd_gen = fd_priv(fd).generation;

    if (fd_gen == 0 || fd->offset == 0) {
        fd_priv(fd).generation = pb_gen;
    } else if (fd_gen != pb_gen) {
        return -1;
    }

    return 0;
}

static const char *get_data(clip_fd *fd, size_t *len) {
    if (fd_priv(fd).buffer != NULL) {
        *len = fd_priv(fd).buffer_len;
        return fd_priv(fd).buffer;
    }

    if (check_read_generation(fd) != 0) {
        return NULL;
    }

    NSString __autoreleasing *contents = UIPasteboard.generalPasteboard.string;
    *len = [contents lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    return contents.UTF8String;
}

static int realloc_to_fit(clip_fd* fd, size_t fit_len) {
    // (Re)allocate buffer if there's not enough space to fit fit_len
    if (fit_len <= fd_priv(fd).buffer_cap) {
        return 0;
    }
    if (fit_len > MAXIMAL_BUFFER_CAP) {
        return 1;
    }

    size_t size = fd_priv(fd).buffer_cap * 2;
    if (size == 0) {
        size = INITIAL_BUFFER_CAP;
    }
    while (size < fit_len) size *= 2;

    void *new_buf = realloc(fd_priv(fd).buffer, size);
    if (new_buf == NULL) {
        return 1;
    }

    fd_priv(fd).buffer = new_buf;
    fd_priv(fd).buffer_cap = size;

    return 0;
}

// buffer => UIPasteboard
static int clipboard_write_sync(clip_fd *fd) {
    // Don't write back what was only read: it would replace pictures and formatted text with plain text
    if (fd_priv(fd).buffer == NULL || !fd_priv(fd).dirty) {
        return 0;
    }
    fd_priv(fd).dirty = false;

    void *data = fd_priv(fd).buffer;
    size_t len = fd_priv(fd).buffer_len;

    // FIXME(stek29): This logs "Returning local object of class NSString"
    // and I have no idea why (or how to fix it)
    UIPasteboard.generalPasteboard.string = [[NSString alloc]
                                             initWithBytes:data
                                             length:len
                                             encoding:NSUTF8StringEncoding];

    // Reset generation since we've just updated UIPasteboard
    // note: offset doesn't change
    fd_priv(fd).generation = 0;

    return 0;
}

// UIPasteboard => buffer, return len
static ssize_t clipboard_read_sync(clip_fd *fd) {
    if (fd_priv(fd).buffer != NULL) {
        free(fd_priv(fd).buffer);
        fd_priv(fd).buffer = NULL;
        fd_priv(fd).buffer_cap = 0;
        fd_priv(fd).buffer_len = 0;
    }

    @autoreleasepool {
        size_t len = 0;
        const void *data = get_data(fd, &len);

        // Make sure size is still INITIAL_BUFFER_CAP based
        if (realloc_to_fit(fd, len)) {
            return _ENOMEM;
        }

        if (data != NULL)
            memcpy(fd_priv(fd).buffer, data, len);
        fd_priv(fd).buffer_len = len;

        return len;
    }
}

static int clipboard_poll(clip_fd *fd) {
    return POLL_READ | POLL_WRITE;
}

static ssize_t clipboard_read(clip_fd *fd, void *buf, size_t bufsize) {
    @autoreleasepool {
        size_t length = 0;
        const char *data = get_data(fd, &length);

        if (data == NULL) {
            return _EIO;
        }

        size_t remaining = length - fd->offset;
        if ((size_t) fd->offset > length)
            remaining = 0;

        size_t n = bufsize;
        if (n > remaining)
            n = remaining;

        if (n != 0) {
            memcpy(buf, data + fd->offset, n);
            fd->offset += n;
        }

        return n;
    }
}

static ssize_t clipboard_write(clip_fd *fd, const void *buf, size_t bufsize) {
    size_t new_len = fd->offset + bufsize;
    size_t old_len = fd_priv(fd).buffer_len;

    if (old_len > new_len) {
        new_len = old_len;
    }

    if (realloc_to_fit(fd, new_len)) {
        return _ENOMEM;
    }

    // fill the hole between new offset and old len
    if (old_len < fd->offset) {
        memset(fd_priv(fd).buffer + old_len, '\0', fd->offset - old_len);
    }

    memcpy(fd_priv(fd).buffer + fd->offset, buf, bufsize);
    fd->offset += bufsize;
    fd_priv(fd).buffer_len = new_len;
    fd_priv(fd).dirty = true;

    return bufsize;
}

static off_t_ clipboard_lseek(clip_fd *fd, off_t_ off, int whence) {
    off_t_ old_off = fd->offset;
    size_t length = 0;

    if (whence != LSEEK_SET || off != 0) {
        @autoreleasepool {
            if (get_data(fd, &length) == NULL) {
                return _EIO;
            }
        }
    }

    switch (whence) {
    case LSEEK_SET:
        fd->offset = off;
        break;

    case LSEEK_CUR:
        fd->offset += off;
        break;

    case LSEEK_END:
        fd->offset = length + off;
        break;

    default:
        return _EINVAL;
    }

    if (fd->offset < 0) {
        fd->offset = old_off;
        return _EINVAL;
    }

    return fd->offset;
}

static int clipboard_close(clip_fd *fd) {
    clipboard_write_sync(fd);
    if (fd_priv(fd).buffer != NULL) {
        free(fd_priv(fd).buffer);
    }
    return 0;
}

static int clipboard_open(int major, int minor, clip_fd *fd) {
    // Zero fd_priv data
    memset(&fd_priv(fd), 0, sizeof(fd_priv(fd)));

    // If O_TRUNC is not set, initialize buffer with current pasteboard contents
    if (!(fd->flags & O_TRUNC_)) {
        ssize_t len = clipboard_read_sync(fd);
        if (len < 0) {
            return (int) len;
        }
        if (fd->flags & O_APPEND_) {
            fd->offset = (size_t) len;
        }
    }

    return 0;
}

struct dev_ops clipboard_dev = {
    .open = clipboard_open,
    .fd.read = clipboard_read,
    .fd.write = clipboard_write,
    .fd.lseek = clipboard_lseek,
    .fd.poll = clipboard_poll,
    .fd.close = clipboard_close,
    .fd.fsync = clipboard_write_sync,
};

#pragma mark Files in /proc/shellix

static bool has_image(void) {
    @autoreleasepool {
        return UIPasteboard.generalPasteboard.hasImages;
    }
}

static bool has_text(void) {
    @autoreleasepool {
        return UIPasteboard.generalPasteboard.hasStrings;
    }
}

static NSData *png_from_pasteboard(void) {
    UIPasteboard *pasteboard = UIPasteboard.generalPasteboard;
    if (!pasteboard.hasImages)
        return nil;
    NSData *png = [pasteboard dataForPasteboardType:@"public.png"];
    if (png != nil)
        return png;
    UIImage *image = pasteboard.image;
    if (image == nil)
        return nil;
    if (image.imageOrientation != UIImageOrientationUp) {
        // PNG files don't say which way is up, so turn the picture itself
        UIGraphicsImageRendererFormat *format = [UIGraphicsImageRendererFormat preferredFormat];
        format.scale = image.scale;
        image = [[[UIGraphicsImageRenderer alloc] initWithSize:image.size format:format] imageWithActions:^(UIGraphicsImageRendererContext *context) {
            [image drawInRect:CGRectMake(0, 0, image.size.width, image.size.height)];
        }];
    }
    return UIImagePNGRepresentation(image);
}

// What's on the clipboard can be read as a file if it's one of these, in order of preference
static const struct {
    __unsafe_unretained NSString *extension, *type;
} FILE_TYPES[] = {
    {@"gif", @"com.compuserve.gif"}, // before the others, because those don't move
    {@"png", @"public.png"},
    {@"jpg", @"public.jpeg"},
    {@"webp", @"org.webmproject.webp"},
    {@"pdf", @"com.adobe.pdf"},
};

static NSData *file_from_pasteboard(NSString *extension) {
    if ([extension isEqualToString:@"png"])
        return png_from_pasteboard(); // can convert
    for (int i = 0; i < sizeof(FILE_TYPES)/sizeof(FILE_TYPES[0]); i++) {
        if ([extension isEqualToString:FILE_TYPES[i].extension] &&
                [UIPasteboard.generalPasteboard containsPasteboardTypes:@[FILE_TYPES[i].type]])
            return [UIPasteboard.generalPasteboard dataForPasteboardType:FILE_TYPES[i].type];
    }
    return nil;
}

// The file is kept, because it's read in parts, and iOS can ask the user every time the clipboard is read
static ssize_t read_file(const char *extension, char *buf, size_t size, off_t off) {
    static NSObject *fileLock;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        fileLock = [NSObject new];
    });
    static NSData *file;
    static NSString *fileExtension;
    static NSInteger fileChangeCount = -1;
    @autoreleasepool {
        @synchronized (fileLock) {
            NSInteger changeCount = UIPasteboard.generalPasteboard.changeCount;
            NSString *wanted = @(extension);
            bool same = [wanted isEqualToString:fileExtension];
            if (off == 0 && (file == nil || !same || changeCount != fileChangeCount)) {
                file = file_from_pasteboard(wanted);
                fileExtension = wanted;
                fileChangeCount = changeCount;
            } else if (!same) {
                return -1;
            }
            if (file == nil)
                return -1;
            if (off < 0 || (NSUInteger) off >= file.length)
                return 0;
            size = MIN(size, file.length - (NSUInteger) off);
            [file getBytes:buf range:NSMakeRange((NSUInteger) off, size)];
            return size;
        }
    }
}

static NSString *home_directory(uid_t_ uid) {
    NSString *home = @"/root";
    struct fd *fd = generic_open("/etc/passwd", O_RDONLY_, 0);
    if (IS_ERR(fd))
        return home;
    NSMutableData *data = [NSMutableData new];
    char buf[4096];
    ssize_t n;
    while (data.length < 1 << 20 && (n = fd->ops->read(fd, buf, sizeof(buf))) > 0)
        [data appendBytes:buf length:n];
    fd_close(fd);
    NSString *passwd = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    for (NSString *line in [passwd componentsSeparatedByString:@"\n"]) {
        NSArray<NSString *> *fields = [line componentsSeparatedByString:@":"];
        if (fields.count >= 7 && fields[2].length != 0 && (uid_t_) fields[2].longLongValue == uid && [fields[5] hasPrefix:@"/"])
            return fields[5];
    }
    return home;
}

NSString *ClipboardFilePath(uid_t_ uid) {
    NSString *extension = nil;
    for (int i = 0; i < sizeof(FILE_TYPES)/sizeof(FILE_TYPES[0]) && extension == nil; i++) {
        if ([UIPasteboard.generalPasteboard containsPasteboardTypes:@[FILE_TYPES[i].type]])
            extension = FILE_TYPES[i].extension;
    }
    if (extension == nil && UIPasteboard.generalPasteboard.hasImages)
        extension = @"png"; // another kind of picture, which read_file converts
    if (extension == nil)
        return nil;
    NSString *name = [@"clipboard." stringByAppendingString:extension];
    NSString *target = [@"/proc/shellix" stringByAppendingPathComponent:name];

    struct task *old_current = current;
    lock(&pids_lock);
    current = pid_get_task(1);
    unlock(&pids_lock);
    if (current == NULL) {
        current = old_current;
        return target;
    }
    NSString *path = [home_directory(uid) stringByAppendingPathComponent:name];
    int err = generic_symlinkat(target.UTF8String, AT_PWD, path.UTF8String);
    if (err == _EEXIST) {
        // Leave it alone if it's a file of the user
        char link[MAX_PATH];
        ssize_t size = generic_readlinkat(AT_PWD, path.UTF8String, link, sizeof(link) - 1);
        if (size >= 0) {
            link[size] = '\0';
            err = strcmp(link, target.UTF8String) == 0 ? 0 : _EEXIST;
        }
    }
    current = old_current;
    return err < 0 ? target : path;
}

void ClipboardInstall(void) {
    proc_shellix_clipboard_has_image = has_image;
    proc_shellix_clipboard_has_text = has_text;
    proc_shellix_clipboard_read_file = read_file;
}
