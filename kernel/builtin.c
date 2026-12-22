// See builtin.h. Except for the layout of ls, anything that isn't certain to behave the same as in busybox (options,
// files that can't be opened, ...) has to be found out about before reading or writing
// anything, so that it can be left to busybox. tests/builtin compares the two.
#include "kernel/builtin.h"

#if __APPLE__
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include <CommonCrypto/CommonDigest.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/mm.h"
#include "kernel/signal.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "fs/tty.h"

#define CHUNK (1 << 20)

// Memory is freed when the thread exits, which can happen in check_signals
struct allocation {
    struct allocation *next;
    size_t size;
} __attribute__((aligned(16)));

struct builtin {
    const char *name;
    int argc;
    char **argv;
    const char *envp;
    struct allocation *allocations;

    char *out;
    size_t out_size;
    bool write_failed;
    int write_error;
    fd_t out_fd;
    unsigned ticks;
};

// Returned by commands that haven't done anything and should be left to busybox
#define NOT_HANDLED (-1)

static void free_allocations(void *arg) {
    struct builtin *b = arg;
    while (b->allocations != NULL) {
        struct allocation *next = b->allocations->next;
        free(b->allocations);
        b->allocations = next;
    }
}

static noreturn void out_of_memory(struct builtin *b);

static void *alloc(struct builtin *b, size_t size) {
    struct allocation *a = malloc(sizeof(*a) + size);
    if (a == NULL)
        out_of_memory(b);
    a->next = b->allocations;
    a->size = size;
    b->allocations = a;
    return a + 1;
}

// Only for the most recent allocation
static void *grow(struct builtin *b, void *ptr, size_t size) {
    struct allocation *a = (struct allocation *) ptr - 1;
    assert(a == b->allocations);
    a = realloc(a, sizeof(*a) + size);
    if (a == NULL)
        out_of_memory(b);
    a->size = size;
    b->allocations = a;
    return a + 1;
}

// Does what happens after every system call of a normal program. Might not return.
static void check_signals(void) {
    if (current->group->doing_group_exit)
        do_exit(current->group->group_exit_code);
    receive_signals();
    wait_while_stopped();
}

// For things that take long without reading or writing
static inline void tick(struct builtin *b) {
    if ((++b->ticks & 0xfffff) == 0)
        check_signals();
}

static ssize_t read_fd(fd_t f, void *buf, size_t size) {
    for (;;) {
        struct fd *fd = f_get(f);
        if (fd == NULL)
            return _EBADF;
        ssize_t res;
        if (fd->ops->read != NULL) {
            res = fd->ops->read(fd, buf, size);
        } else if (fd->ops->pread != NULL) {
            res = fd->ops->pread(fd, buf, size, fd->offset);
            if (res > 0)
                fd->ops->lseek(fd, res, LSEEK_CUR);
        } else {
            return _EBADF;
        }
        check_signals();
        if (res == _EAGAIN)
            usleep(1000);
        else if (res != _EINTR)
            return res;
    }
}

static int write_fd(fd_t f, const char *buf, size_t size) {
    while (size > 0) {
        check_signals();
        struct fd *fd = f_get(f);
        if (fd == NULL)
            return _EBADF;
        ssize_t res;
        if (fd->ops->write != NULL) {
            res = fd->ops->write(fd, buf, size);
        } else if (fd->ops->pwrite != NULL) {
            res = fd->ops->pwrite(fd, buf, size, fd->offset);
            if (res > 0)
                fd->ops->lseek(fd, res, LSEEK_CUR);
        } else {
            return _EBADF;
        }
        if (res == _EAGAIN) {
            usleep(1000);
        } else if (res < 0 && res != _EINTR) {
            // If this was EPIPE, there's a SIGPIPE now
            check_signals();
            return (int) res;
        } else if (res > 0) {
            buf += res;
            size -= res;
        }
    }
    return 0;
}

static void write_out(struct builtin *b, const char *data, size_t size) {
    if (b->write_failed || size == 0)
        return;
    b->write_error = write_fd(b->out_fd, data, size);
    b->write_failed = b->write_error < 0;
}

static void flush(struct builtin *b) {
    write_out(b, b->out, b->out_size);
    b->out_size = 0;
}

static void put(struct builtin *b, const void *data, size_t size) {
    if (size > CHUNK - b->out_size) {
        flush(b);
        if (size >= CHUNK) {
            write_out(b, data, size);
            return;
        }
    }
    memcpy(b->out + b->out_size, data, size);
    b->out_size += size;
}
static inline void put_char(struct builtin *b, char c) {
    if (b->out_size == CHUNK)
        flush(b);
    b->out[b->out_size++] = c;
}
static void put_string(struct builtin *b, const char *string) {
    put(b, string, strlen(string));
}

__attribute__((format(printf, 2, 3)))
static void complain(struct builtin *b, const char *format, ...) {
    flush(b);
    char message[MAX_PATH + 200];
    int n = snprintf(message, sizeof(message), "%s: ", b->name);
    va_list args;
    va_start(args, format);
    vsnprintf(message + n, sizeof(message) - n - 1, format, args);
    va_end(args);
    strcat(message, "\n");
    write_fd(2, message, strlen(message));
}

static noreturn void out_of_memory(struct builtin *b) {
    static const char message[] = ": out of memory\n";
    write_fd(2, b->name, strlen(b->name));
    write_fd(2, message, sizeof(message) - 1);
    do_exit_group(1 << 8);
}

// Not in Apple's C library
static char *memrchr_(const char *data, int c, size_t size) {
    while (size > 0)
        if (data[--size] == (char) c)
            return (char *) data + size;
    return NULL;
}

// Files

// Whether all the arguments from first on are regular files that can be read
static bool files_ok(struct builtin *b, int first) {
    for (int i = first; i < b->argc; i++) {
        // Options after the files, or standard input
        if (b->argv[i][0] == '-' || b->argv[i][0] == '\0')
            return false;
        struct fd *fd = generic_open(b->argv[i], O_RDONLY_ | O_NONBLOCK_, 0);
        if (IS_ERR(fd))
            return false;
        bool ok = S_ISREG(fd->type);
        fd_close(fd);
        if (!ok)
            return false;
    }
    return true;
}

static bool stdin_ok(void) {
    struct fd *fd = f_get(0);
    return fd != NULL && !S_ISDIR(fd->type);
}

static bool inputs_ok(struct builtin *b, int first) {
    return first == b->argc ? stdin_ok() : files_ok(b, first);
}

// Opens the file at index i, or standard input if there aren't any files
static fd_t open_input(struct builtin *b, int i) {
    if (i == b->argc)
        return 0;
    struct fd *fd = generic_open(b->argv[i], O_RDONLY_, 0);
    fd_t f = IS_ERR(fd) ? (fd_t) PTR_ERR(fd) : f_install(fd, 0);
    if (f < 0)
        complain(b, "can't open '%s'", b->argv[i]);
    return f;
}
static void close_input(fd_t f) {
    if (f > 0)
        f_close(f);
}

static void read_failed(struct builtin *b, int i) {
    complain(b, "%s: read error", i < b->argc ? b->argv[i] : "-");
}

// In busybox, zero bytes end lines too
static void fix_zeros(char *data, size_t size) {
    char *end = data + size;
    while ((data = memchr(data, '\0', end - data)) != NULL)
        *data++ = '\n';
}

// Reads whole lines into a buffer
struct line_reader {
    struct builtin *b;
    fd_t fd;
    char *buf;
    size_t capacity;
    size_t start, end; // the part of the buffer that hasn't been used yet
    bool eof;
    bool failed;
};

static void reader_init(struct line_reader *r, struct builtin *b) {
    *r = (struct line_reader) {.b = b, .capacity = CHUNK, .buf = alloc(b, CHUNK + 1)};
}
static void reader_open(struct line_reader *r, fd_t fd) {
    r->fd = fd;
    r->start = r->end = 0;
    r->eof = r->failed = false;
}

// Get as many complete lines as there are. The last line of the file gets a newline if it
// doesn't have one.
static bool reader_next(struct line_reader *r, char **lines, size_t *size) {
    size_t searched = 0;
    for (;;) {
        char *newline = memrchr_(r->buf + r->start + searched, '\n', r->end - r->start - searched);
        if (newline != NULL) {
            *lines = r->buf + r->start;
            *size = newline + 1 - *lines;
            r->start += *size;
            return true;
        }
        searched = r->end - r->start;
        if (r->eof) {
            if (searched == 0)
                return false;
            r->buf[r->end] = '\n'; // there's always room for this
            *lines = r->buf + r->start;
            *size = searched + 1;
            r->start = r->end;
            return true;
        }
        memmove(r->buf, r->buf + r->start, searched);
        r->start = 0;
        r->end = searched;
        if (r->end == r->capacity) {
            r->capacity *= 2;
            r->buf = grow(r->b, r->buf, r->capacity + 1);
        }
        // Don't make anyone wait for output that's already there
        struct fd *fd = f_get(r->fd);
        if (fd != NULL && !S_ISREG(fd->type))
            flush(r->b);
        ssize_t n = read_fd(r->fd, r->buf + r->end, r->capacity - r->end);
        if (n < 0)
            r->failed = true;
        if (n <= 0) {
            r->eof = true;
        } else {
            fix_zeros(r->buf + r->end, n);
            r->end += n;
        }
    }
}


// md5sum, sha1sum, sha256sum, sha512sum

static int checksum(struct builtin *b) {
    int first = 1;
    if (!inputs_ok(b, first))
        return NOT_HANDLED;
    for (int i = first; i < b->argc; i++)
        if (strpbrk(b->argv[i], "\\\n\r") != NULL)
            return NOT_HANDLED;

    int status = 0;
    char *buf = alloc(b, CHUNK);
    int i = first;
    do {
        fd_t f = open_input(b, i);
        if (f < 0) {
            status = 1;
            continue;
        }
        union {
            CC_MD5_CTX md5;
            CC_SHA1_CTX sha1;
            CC_SHA256_CTX sha256;
            CC_SHA512_CTX sha512;
        } c;
        unsigned char digest[CC_SHA512_DIGEST_LENGTH];
        int digest_size;
        ssize_t n;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define HASH(type, member) \
        CC_##type##_Init(&c.member); \
        while ((n = read_fd(f, buf, CHUNK)) > 0) \
            CC_##type##_Update(&c.member, buf, (CC_LONG) n); \
        CC_##type##_Final(digest, &c.member); \
        digest_size = CC_##type##_DIGEST_LENGTH
        if (strcmp(b->name, "md5sum") == 0) {
            HASH(MD5, md5);
        } else if (strcmp(b->name, "sha1sum") == 0) {
            HASH(SHA1, sha1);
        } else if (strcmp(b->name, "sha256sum") == 0) {
            HASH(SHA256, sha256);
        } else {
            HASH(SHA512, sha512);
        }
#undef HASH
#pragma clang diagnostic pop
        close_input(f);
        if (n < 0) {
            read_failed(b, i);
            status = 1;
            continue;
        }
        for (int j = 0; j < digest_size; j++) {
            put_char(b, "0123456789abcdef"[digest[j] >> 4]);
            put_char(b, "0123456789abcdef"[digest[j] & 0xf]);
        }
        put_string(b, "  ");
        put_string(b, i < b->argc ? b->argv[i] : "-");
        put_char(b, '\n');
    } while (++i < b->argc);
    return status;
}

// base64

static int base64(struct builtin *b) {
    if (b->argc > 2 || !inputs_ok(b, 1))
        return NOT_HANDLED;
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    fd_t f = open_input(b, 1);
    if (f < 0)
        return 1;
    // A line is 57 bytes
    size_t size = 57 * 16384;
    unsigned char *buf = alloc(b, size);
    for (;;) {
        size_t filled = 0;
        ssize_t n = 0;
        while (filled < size && (n = read_fd(f, buf + filled, size - filled)) > 0)
            filled += n;
        if (n < 0) {
            read_failed(b, 1);
            return 1;
        }
        for (size_t line = 0; line < filled; line += 57) {
            size_t length = filled - line < 57 ? filled - line : 57;
            char text[77];
            size_t t = 0;
            for (size_t i = 0; i < length; i += 3) {
                const unsigned char *in = buf + line + i;
                size_t left = length - i;
                unsigned bits = in[0] << 16 | (left > 1 ? in[1] << 8 : 0) | (left > 2 ? in[2] : 0);
                text[t++] = digits[bits >> 18];
                text[t++] = digits[bits >> 12 & 63];
                text[t++] = left > 1 ? digits[bits >> 6 & 63] : '=';
                text[t++] = left > 2 ? digits[bits & 63] : '=';
            }
            text[t++] = '\n';
            put(b, text, t);
        }
        if (filled < size)
            return 0;
    }
}

// wc

static int wc(struct builtin *b) {
    enum { LINES, WORDS, BYTES, COUNTS };
    bool show[COUNTS] = {};
    int first = 1;
    for (; first < b->argc && b->argv[first][0] == '-'; first++) {
        const char *option = b->argv[first] + 1;
        if (*option == '\0')
            return NOT_HANDLED;
        for (; *option != '\0'; option++) {
            if (*option == 'l') show[LINES] = true;
            else if (*option == 'w') show[WORDS] = true;
            else if (*option == 'c') show[BYTES] = true;
            else return NOT_HANDLED;
        }
    }
    if (!inputs_ok(b, first))
        return NOT_HANDLED;
    if (!show[LINES] && !show[WORDS] && !show[BYTES])
        show[LINES] = show[WORDS] = show[BYTES] = true;
    bool only_one = show[LINES] + show[WORDS] + show[BYTES] == 1 && b->argc - first <= 1;

    // Characters either end words, are part of them, or don't do either
    enum { NEITHER, PART, END };
    uint8_t kind[256] = {};
    for (int c = '!'; c <= '~'; c++)
        kind[c] = PART;
    kind[' '] = END;
    for (int c = '\t'; c <= '\r'; c++)
        kind[c] = END;

    uint64_t total[COUNTS] = {};
    int status = 0;
    unsigned char *buf = alloc(b, CHUNK);
    int i = first;
    do {
        fd_t f = open_input(b, i);
        if (f < 0) {
            status = 1;
            continue;
        }
        uint64_t count[COUNTS] = {};
        bool in_word = false;
        ssize_t n;
        while ((n = read_fd(f, buf, CHUNK)) > 0) {
            count[BYTES] += n;
            if (show[LINES]) {
                size_t lines = 0;
                for (ssize_t j = 0; j < n; j++)
                    lines += buf[j] == '\n';
                count[LINES] += lines;
            }
            if (show[WORDS]) {
                size_t words = 0;
                for (ssize_t j = 0; j < n; j++) {
                    uint8_t k = kind[buf[j]];
                    words += k == END && in_word;
                    in_word = k == PART || (k == NEITHER && in_word);
                }
                count[WORDS] += words;
            }
        }
        count[WORDS] += in_word;
        close_input(f);
        if (n < 0) {
            read_failed(b, i);
            status = 1;
        }
        bool last = false;
    print:;
        bool first_column = true;
        for (int c = 0; c < COUNTS; c++) {
            if (!show[c])
                continue;
            char text[30];
            snprintf(text, sizeof(text), only_one ? "%llu" : first_column ? "%9llu" : " %9llu",
                    (unsigned long long) (last ? total[c] : count[c]));
            put_string(b, text);
            first_column = false;
            if (!last)
                total[c] += count[c];
        }
        if (last) {
            put_string(b, " total\n");
            break;
        }
        if (i < b->argc) {
            put_char(b, ' ');
            put_string(b, b->argv[i]);
        }
        put_char(b, '\n');
        if (i + 1 >= b->argc && b->argc - first > 1) {
            last = true;
            goto print;
        }
    } while (++i < b->argc);
    return status;
}

// cut -f

static int cut(struct builtin *b) {
    char delimiter = '\t';
    const char *list = NULL;
    bool only_delimited = false;
    int first = 1;
    for (; first < b->argc && b->argv[first][0] == '-'; first++) {
        const char *option = b->argv[first] + 1;
        while (*option == 's') {
            only_delimited = true;
            option++;
        }
        if (*option == '\0' && option > b->argv[first] + 1)
            continue;
        if (*option != 'd' && *option != 'f')
            return NOT_HANDLED;
        const char *value = option + 1;
        if (*value == '\0') {
            if (++first == b->argc)
                return NOT_HANDLED;
            value = b->argv[first];
        }
        if (*option == 'f') {
            if (list != NULL)
                return NOT_HANDLED;
            list = value;
        } else {
            if (strlen(value) != 1 || (unsigned char) *value >= 0x80 || *value == '\n')
                return NOT_HANDLED;
            delimiter = *value;
        }
    }
    if (list == NULL || !inputs_ok(b, first))
        return NOT_HANDLED;

    // Only ranges in ascending order
    struct { unsigned long from, to; } ranges[32];
    int range_count = 0;
    unsigned long previous = 0;
    for (const char *p = list; ; p++) {
        if (range_count == 32)
            return NOT_HANDLED;
        unsigned long from = 0, to;
        for (; *p >= '0' && *p <= '9' && from < 100000; p++)
            from = from * 10 + (*p - '0');
        if (from == 0)
            return NOT_HANDLED;
        to = from;
        if (*p == '-') {
            p++;
            to = 0;
            for (; *p >= '0' && *p <= '9' && to < 100000; p++)
                to = to * 10 + (*p - '0');
            if (to == 0) {
                if (*p != '\0' || p[-1] != '-')
                    return NOT_HANDLED;
                to = ULONG_MAX;
            }
        }
        if (from <= previous || to < from)
            return NOT_HANDLED;
        previous = to;
        ranges[range_count].from = from;
        ranges[range_count++].to = to;
        if (*p == '\0')
            break;
        if (*p != ',')
            return NOT_HANDLED;
    }

    struct line_reader r;
    reader_init(&r, b);
    int status = 0;
    int i = first;
    do {
        fd_t f = open_input(b, i);
        if (f < 0) {
            status = 1;
            continue;
        }
        reader_open(&r, f);
        char *lines;
        size_t size;
        while (reader_next(&r, &lines, &size)) {
            char *end = lines + size;
            while (lines < end) {
                char *newline = memchr(lines, '\n', end - lines);
                char *line = lines;
                size_t length = newline - line;
                char *line_end = line + length;
                lines = newline + 1;

                char *next = memchr(line, delimiter, length);
                if (next == NULL) {
                    if (!only_delimited) {
                        put(b, line, length);
                        put_char(b, '\n');
                    }
                    continue;
                }
                unsigned long field = 1;
                int range = 0;
                bool first_field = true;
                for (;;) {
                    if (field >= ranges[range].from) {
                        if (!first_field)
                            put_char(b, delimiter);
                        first_field = false;
                        if (ranges[range].to == ULONG_MAX) {
                            put(b, line, line_end - line);
                            break;
                        }
                        put(b, line, (next != NULL ? next : line_end) - line);
                        if (field == ranges[range].to && ++range == range_count)
                            break;
                    }
                    if (next == NULL)
                        break;
                    line = next + 1;
                    next = memchr(line, delimiter, line_end - line);
                    field++;
                }
                put_char(b, '\n');
            }
        }
        close_input(f);
        if (r.failed) {
            read_failed(b, i);
            status = 1;
        }
    } while (++i < b->argc);
    return status;
}

// grep, when the pattern is just text

static bool locale_is_utf8(struct builtin *b) {
    // The same as in musl
    static const char *const variables[] = {"LC_ALL=", "LC_CTYPE=", "LANG="};
    for (size_t i = 0; i < array_size(variables); i++) {
        size_t length = strlen(variables[i]);
        for (const char *e = b->envp; *e != '\0'; e += strlen(e) + 1)
            if (strncmp(e, variables[i], length) == 0 && e[length] != '\0')
                return strcmp(e + length, "C") != 0 && strcmp(e + length, "POSIX") != 0;
    }
    return true;
}

// Whether everything that starts before end is valid
static bool valid_utf8(const char *text, const char *end, const char *limit) {
    while (text < end) {
        unsigned char c = *text++;
        if (c < 0x80)
            continue;
        int more = c >= 0xc2 && c <= 0xdf ? 1 : (c & 0xf0) == 0xe0 ? 2 : c >= 0xf0 && c <= 0xf4 ? 3 : 0;
        if (more == 0 || limit - text < more)
            return false;
        unsigned char next = *text;
        if ((c == 0xe0 && next < 0xa0) || (c == 0xed && next >= 0xa0) || (c == 0xf0 && next < 0x90) || (c == 0xf4 && next >= 0x90))
            return false;
        while (more-- > 0)
            if (((unsigned char) *text++ & 0xc0) != 0x80)
                return false;
    }
    return true;
}

static int grep(struct builtin *b) {
    bool fixed = strcmp(b->name, "fgrep") == 0, extended = strcmp(b->name, "egrep") == 0;
    bool count = false, number = false, invert = false, quiet = false, list = false;
    int show_name = -1;
    int first = 1;
    for (; first < b->argc && b->argv[first][0] == '-'; first++) {
        const char *option = b->argv[first] + 1;
        if (*option == '\0')
            return NOT_HANDLED;
        for (; *option != '\0'; option++) {
            switch (*option) {
                case 'F': fixed = true; break;
                case 'E': extended = true; break;
                case 'c': count = true; break;
                case 'n': number = true; break;
                case 'v': invert = true; break;
                case 'q': quiet = true; break;
                case 'l': list = true; break;
                case 'H': show_name = 1; break;
                case 'h': show_name = 0; break;
                default: return NOT_HANDLED;
            }
        }
    }
    if (first == b->argc || (list && count) || (fixed && extended))
        return NOT_HANDLED;
    const char *pattern = b->argv[first++];
    size_t pattern_length = strlen(pattern);
    if (pattern_length == 0 || strchr(pattern, '\n') != NULL)
        return NOT_HANDLED;
    if (!fixed && strpbrk(pattern, "\\[]*.^$+?(){}|") != NULL)
        return NOT_HANDLED;
    for (const char *p = pattern; *p != '\0'; p++)
        if ((unsigned char) *p >= 0x80)
            return NOT_HANDLED;
    if (!inputs_ok(b, first))
        return NOT_HANDLED;
    if (show_name == -1)
        show_name = b->argc - first > 1;

    // Regular expressions stop at text that isn't valid
    bool check_utf8 = !fixed && locale_is_utf8(b);
    struct line_reader r;
    reader_init(&r, b);
    bool any = false;
    int status = 0;
    int i = first;
    do {
        fd_t f = open_input(b, i);
        if (f < 0) {
            status = 2;
            continue;
        }
        const char *name = i < b->argc ? b->argv[i] : "(standard input)";
        reader_open(&r, f);
        uint64_t line_number = 0, matches = 0;
        char *lines;
        size_t size;
        while (reader_next(&r, &lines, &size)) {
            char *end = lines + size;
            // Next place the pattern is found, if it's after the start of the line
            char *found = NULL;
            bool search = true;
            while (lines < end) {
                if (search && (found == NULL || found < lines)) {
                    found = memmem(lines, end - lines, pattern, pattern_length);
                    if (found == NULL)
                        search = false;
                }
                if (!invert && !number) {
                    // Skip the lines that don't match
                    if (found == NULL)
                        break;
                    char *start = memrchr_(lines, '\n', found - lines);
                    if (start != NULL)
                        lines = start + 1;
                }
                char *line = lines;
                char *newline = memchr(line, '\n', end - line);
                size_t length = newline - line;
                lines = newline + 1;
                line_number++;
                bool match = found != NULL && found < newline;
                if (match && check_utf8) {
                    // They look at the next character as well
                    const char *match_end = found + pattern_length;
                    if (!valid_utf8(line, match_end < newline ? match_end + 1 : newline, newline))
                        match = false;
                }
                if (match == invert)
                    continue;
                any = true;
                matches++;
                if (quiet)
                    return 0;
                if (list)
                    break;
                if (count)
                    continue;
                if (show_name) {
                    put_string(b, name);
                    put_char(b, ':');
                }
                if (number) {
                    char text[30];
                    snprintf(text, sizeof(text), "%llu:", (unsigned long long) line_number);
                    put_string(b, text);
                }
                put(b, line, length);
                put_char(b, '\n');
            }
            if (list && matches > 0)
                break;
        }
        close_input(f);
        if (r.failed) {
            read_failed(b, i);
            status = 2;
        }
        if (count) {
            if (show_name) {
                put_string(b, name);
                put_char(b, ':');
            }
            char text[30];
            snprintf(text, sizeof(text), "%llu\n", (unsigned long long) matches);
            put_string(b, text);
        }
        if (list && matches > 0) {
            put_string(b, name);
            put_char(b, '\n');
        }
    } while (++i < b->argc);
    return status != 0 ? status : any ? 0 : 1;
}

// sort

struct sort_line {
    union {
        uint64_t prefix; // the first 8 bytes, for comparing most lines quickly
        double number;
    };
    const char *text;
    size_t length;
};

struct sort_options {
    bool numeric, reverse, unique, stable;
};

static inline uint64_t sort_prefix(const char *text, size_t length) {
    uint64_t prefix = 0;
    memcpy(&prefix, text, length < 8 ? length : 8);
    return __builtin_bswap64(prefix);
}

static inline int compare_text(const struct sort_line *x, const struct sort_line *y) {
    int res = memcmp(x->text, y->text, x->length < y->length ? x->length : y->length);
    if (res != 0)
        return res;
    return (x->length > y->length) - (x->length < y->length);
}

static inline int compare_key(const struct sort_line *x, const struct sort_line *y, struct sort_options o) {
    if (o.numeric)
        return (x->number > y->number) - (x->number < y->number);
    if (x->prefix != y->prefix)
        return x->prefix > y->prefix ? 1 : -1;
    return compare_text(x, y);
}

static inline int compare_lines(const struct sort_line *x, const struct sort_line *y, struct sort_options o) {
    int res = compare_key(x, y, o);
    if (res == 0 && o.numeric && !o.stable)
        res = compare_text(x, y);
    return o.reverse ? -res : res;
}

static void merge_sort(struct builtin *b, struct sort_line *lines, struct sort_line *tmp, size_t count, struct sort_options o) {
    if (count <= 12) {
        for (size_t i = 1; i < count; i++) {
            struct sort_line line = lines[i];
            size_t j = i;
            for (; j > 0 && compare_lines(&lines[j - 1], &line, o) > 0; j--)
                lines[j] = lines[j - 1];
            lines[j] = line;
        }
        return;
    }
    size_t half = count / 2;
    merge_sort(b, lines, tmp, half, o);
    merge_sort(b, lines + half, tmp, count - half, o);
    if (compare_lines(&lines[half - 1], &lines[half], o) <= 0)
        return;
    memcpy(tmp, lines, half * sizeof(*lines));
    size_t x = 0, y = half, out = 0;
    while (x < half && y < count) {
        tick(b);
        if (compare_lines(&tmp[x], &lines[y], o) <= 0)
            lines[out++] = tmp[x++];
        else
            lines[out++] = lines[y++];
    }
    memcpy(&lines[out], &tmp[x], (half - x) * sizeof(*lines));
}

static int sort(struct builtin *b) {
    struct sort_options o = {};
    int first = 1;
    for (; first < b->argc && b->argv[first][0] == '-'; first++) {
        const char *option = b->argv[first] + 1;
        if (*option == '\0')
            return NOT_HANDLED;
        for (; *option != '\0'; option++) {
            if (*option == 'n') o.numeric = true;
            else if (*option == 'r') o.reverse = true;
            else if (*option == 'u') o.unique = true;
            else if (*option == 's') o.stable = true;
            else return NOT_HANDLED;
        }
    }
    if (!inputs_ok(b, first))
        return NOT_HANDLED;

    size_t capacity = CHUNK, size = 0;
    char *text = alloc(b, capacity);
    int i = first;
    do {
        fd_t f = open_input(b, i);
        if (f < 0)
            return 2;
        ssize_t n;
        for (;;) {
            // Always leave room for a newline
            if (capacity - size < CHUNK / 2) {
                capacity *= 2;
                text = grow(b, text, capacity);
            }
            n = read_fd(f, text + size, capacity - size - 1);
            if (n <= 0)
                break;
            fix_zeros(text + size, n);
            size += n;
        }
        close_input(f);
        if (n < 0) {
            read_failed(b, i);
            return 2;
        }
        if (size > 0 && text[size - 1] != '\n')
            text[size++] = '\n';
    } while (++i < b->argc);

    size_t count = 0;
    for (size_t j = 0; j < size; j++)
        count += text[j] == '\n';
    struct sort_line *lines = alloc(b, (count + 1) * sizeof(*lines));
    const char *p = text;
    for (size_t j = 0; j < count; j++) {
        char *newline = memchr(p, '\n', text + size - p);
        lines[j].text = p;
        lines[j].length = newline - p;
        if (o.numeric) {
            *newline = '\0';
            lines[j].number = atof(p);
        } else {
            lines[j].prefix = sort_prefix(p, lines[j].length);
        }
        p = newline + 1;
        tick(b);
    }
    merge_sort(b, lines, alloc(b, (count / 2 + 1) * sizeof(*lines)), count, o);

    const struct sort_line *previous = NULL;
    for (size_t j = 0; j < count && !b->write_failed; j++) {
        if (o.unique && previous != NULL && compare_key(previous, &lines[j], o) == 0)
            continue;
        previous = &lines[j];
        put(b, lines[j].text, lines[j].length);
        put_char(b, '\n');
    }
    return 0;
}

// gzip, gunzip, zcat

static voidpf z_alloc(voidpf b, uInt items, uInt size) {
    return alloc(b, (size_t) items * size);
}
static void z_free(voidpf UNUSED(b), voidpf UNUSED(ptr)) {}

static bool compress_file(struct builtin *b, fd_t f, int level, char *in) {
    z_stream z = {.zalloc = z_alloc, .zfree = z_free, .opaque = b};
    if (deflateInit2(&z, level, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return false;
    gz_header header = {.os = 3}; // Unix
    deflateSetHeader(&z, &header);
    ssize_t n;
    do {
        n = read_fd(f, in, CHUNK);
        if (n < 0)
            return false;
        z.next_in = (Bytef *) in;
        z.avail_in = (uInt) n;
        do {
            if (b->out_size == CHUNK)
                flush(b);
            z.next_out = (Bytef *) b->out + b->out_size;
            z.avail_out = (uInt) (CHUNK - b->out_size);
            deflate(&z, n == 0 ? Z_FINISH : Z_NO_FLUSH);
            b->out_size = CHUNK - z.avail_out;
        } while (z.avail_out == 0);
    } while (n != 0 && !b->write_failed);
    flush(b);
    return !b->write_failed;
}

static bool decompress_file(struct builtin *b, fd_t f, char *in) {
    z_stream z = {.zalloc = z_alloc, .zfree = z_free, .opaque = b};
    if (inflateInit2(&z, 15 + 16) != Z_OK)
        return false;
    bool eof = false;
    bool first = true;
    for (;;) {
        // Each time around is one member. Look at its first two bytes.
        while (z.avail_in < 2 && !eof) {
            memmove(in, z.next_in != NULL ? z.next_in : (Bytef *) in, z.avail_in);
            z.next_in = (Bytef *) in;
            ssize_t n = read_fd(f, in + z.avail_in, CHUNK - z.avail_in);
            if (n < 0)
                return false;
            eof = n == 0;
            z.avail_in += (uInt) n;
        }
        if (z.avail_in < 2 || z.next_in[0] != 0x1f || z.next_in[1] != 0x8b) {
            if (first)
                complain(b, z.avail_in == 0 ? "short read" : "invalid magic");
            return !first;
        }
        first = false;
        int res;
        do {
            if (z.avail_in == 0) {
                flush(b);
                ssize_t n = read_fd(f, in, CHUNK);
                if (n <= 0) {
                    complain(b, "unexpected end of file");
                    return false;
                }
                z.next_in = (Bytef *) in;
                z.avail_in = (uInt) n;
            }
            if (b->out_size == CHUNK)
                flush(b);
            z.next_out = (Bytef *) b->out + b->out_size;
            z.avail_out = (uInt) (CHUNK - b->out_size);
            res = inflate(&z, Z_NO_FLUSH);
            b->out_size = CHUNK - z.avail_out;
            if (b->write_failed)
                return false;
        } while (res == Z_OK || res == Z_BUF_ERROR);
        if (res != Z_STREAM_END) {
            complain(b, "corrupted data");
            return false;
        }
        flush(b);
        inflateReset(&z);
    }
}

static int gzip(struct builtin *b) {
    bool decompress = strcmp(b->name, "gzip") != 0;
    bool to_stdout = strcmp(b->name, "zcat") == 0;
    bool keep = false;
    int level = 6;
    int first = 1;
    for (; first < b->argc && b->argv[first][0] == '-'; first++) {
        const char *option = b->argv[first] + 1;
        if (*option == '\0')
            return NOT_HANDLED;
        for (; *option != '\0'; option++) {
            if (*option == 'c') to_stdout = true;
            else if (*option == 'k') keep = true;
            else if (*option == 'd' && strcmp(b->name, "gzip") == 0) decompress = true;
            else if (*option >= '1' && *option <= '9' && !decompress) level = *option - '0';
            else return NOT_HANDLED;
        }
    }
    if (!inputs_ok(b, first))
        return NOT_HANDLED;
    if (first == b->argc)
        to_stdout = true;
    if (to_stdout) {
        struct fd *out = f_get(1);
        if (out == NULL || (!decompress && S_ISCHR(out->type)))
            return NOT_HANDLED;
    }
    if (first == b->argc && S_ISCHR(f_get(0)->type))
        return NOT_HANDLED;
    for (int i = first; i < b->argc; i++) {
        size_t length = strlen(b->argv[i]);
        if (length + 4 > MAX_PATH)
            return NOT_HANDLED;
        bool has_suffix = length > 3 && strcmp(b->argv[i] + length - 3, ".gz") == 0 && b->argv[i][length - 4] != '/';
        if (decompress) {
            unsigned char magic[2];
            struct fd *fd = generic_open(b->argv[i], O_RDONLY_, 0);
            if (IS_ERR(fd))
                return NOT_HANDLED;
            ssize_t n = fd->ops->read != NULL ? fd->ops->read(fd, magic, 2) : 0;
            fd_close(fd);
            if (n != 2 || magic[0] != 0x1f || magic[1] != 0x8b)
                return NOT_HANDLED;
        }
        if (to_stdout)
            continue;
        if (has_suffix != decompress)
            return NOT_HANDLED;
        char output[MAX_PATH];
        strcpy(output, b->argv[i]);
        if (decompress)
            output[length - 3] = '\0';
        else
            strcat(output, ".gz");
        struct statbuf stat;
        if (generic_statat(AT_PWD, output, &stat, false) != _ENOENT)
            return NOT_HANDLED;
    }

    int status = 0;
    char *in = alloc(b, CHUNK);
    int i = first;
    do {
        fd_t f = open_input(b, i);
        if (f < 0) {
            status = 1;
            continue;
        }
        if (to_stdout) {
            if (!(decompress ? decompress_file(b, f, in) : compress_file(b, f, level, in)))
                status = 1;
            close_input(f);
            continue;
        }

        char output[MAX_PATH];
        strcpy(output, b->argv[i]);
        if (decompress)
            output[strlen(output) - 3] = '\0';
        else
            strcat(output, ".gz");
        struct statbuf stat;
        int err = generic_statat(AT_PWD, b->argv[i], &stat, true);
        struct fd *out = err < 0 ? ERR_PTR(err) :
            generic_open(output, O_WRONLY_ | O_CREAT_ | O_EXCL_, stat.mode & 07777 & ~current->fs->umask);
        b->out_fd = IS_ERR(out) ? (fd_t) PTR_ERR(out) : f_install(out, 0);
        if (b->out_fd < 0) {
            complain(b, "can't open '%s'", output);
            close_input(f);
            b->out_fd = 1;
            status = 1;
            continue;
        }
        bool ok = decompress ? decompress_file(b, f, in) : compress_file(b, f, level, in);
        if (b->write_failed)
            complain(b, "write error");
        b->write_failed = false;
        b->out_size = 0;
        f_close(b->out_fd);
        b->out_fd = 1;
        close_input(f);
        if (!ok)
            status = 1;
        if (!ok)
            generic_unlinkat(AT_PWD, output);
        else if (!keep)
            generic_unlinkat(AT_PWD, b->argv[i]);
    } while (++i < b->argc);
    return status;
}

// ls, when it shows several columns on a terminal
// This one is different from busybox on purpose. There, all columns are as wide as the
// longest name. Here, each of them is only as wide as it needs to be.

struct ls_entry {
    struct ls_entry *next;
    const char *name;
    mode_t_ mode;
    size_t width;
};

struct ls_list {
    struct ls_entry *entries; // only used until it's sorted
    struct ls_entry **sorted;
    size_t count;
};

struct ls_options {
    bool all, almost_all, classify, slashes, reverse, color;
    size_t width;
};

static const char *get_env(struct builtin *b, const char *name) {
    size_t length = strlen(name);
    for (const char *e = b->envp; *e != '\0'; e += strlen(e) + 1)
        if (strncmp(e, name, length) == 0 && e[length] == '=')
            return e + length + 1;
    return NULL;
}

static char ls_suffix(mode_t_ mode, struct ls_options *o) {
    if (S_ISDIR(mode))
        return o->classify || o->slashes ? '/' : '\0';
    if (!o->classify)
        return '\0';
    if (S_ISLNK(mode))
        return '@';
    if (S_ISFIFO(mode))
        return '|';
    if (S_ISSOCK(mode))
        return '=';
    return S_ISREG(mode) && mode & 0111 ? '*' : '\0';
}

static const char *ls_color(mode_t_ mode) {
    if (S_ISDIR(mode))
        return "\033[1;34m";
    if (S_ISLNK(mode))
        return "\033[1;36m";
    if (S_ISFIFO(mode))
        return "\033[0;35m";
    if (S_ISSOCK(mode) || S_ISCHR(mode))
        return "\033[1;35m";
    return mode & 0111 ? "\033[1;32m" : "\033[0;0m";
}

// Returns false if busybox has to do this
static bool ls_add(struct builtin *b, struct ls_list *list, struct ls_options *o, const char *name, mode_t_ mode) {
    // busybox knows how to show unusual characters
    for (const char *c = name; *c != '\0'; c++)
        if (*c < ' ' || *c > '~')
            return false;
    if (S_ISBLK(mode))
        return false;
    struct ls_entry *entry = alloc(b, sizeof(*entry));
    entry->name = name;
    entry->mode = mode;
    entry->width = strlen(name) + (ls_suffix(mode, o) != '\0');
    entry->next = list->entries;
    list->entries = entry;
    list->count++;
    return true;
}

static int ls_compare(const void *x, const void *y) {
    return strcmp((*(struct ls_entry *const *) x)->name, (*(struct ls_entry *const *) y)->name);
}

static void ls_sort(struct builtin *b, struct ls_list *list, struct ls_options *o) {
    list->sorted = alloc(b, (list->count + 1) * sizeof(*list->sorted));
    size_t i = 0;
    for (struct ls_entry *entry = list->entries; entry != NULL; entry = entry->next)
        list->sorted[i++] = entry;
    qsort(list->sorted, list->count, sizeof(*list->sorted), ls_compare);
    for (i = 0; o->reverse && i < list->count / 2; i++) {
        struct ls_entry *tmp = list->sorted[i];
        list->sorted[i] = list->sorted[list->count - 1 - i];
        list->sorted[list->count - 1 - i] = tmp;
    }
}

static bool ls_read_dir(struct builtin *b, struct ls_list *list, struct ls_options *o, const char *dir) {
    struct fd *fd = generic_open(dir, O_RDONLY_ | O_DIRECTORY_, 0);
    if (IS_ERR(fd))
        return false;
    bool ok = S_ISDIR(fd->type) && fd->ops->readdir != NULL;
    while (ok) {
        struct dir_entry entry;
        int err = fd->ops->readdir(fd, &entry);
        if (err <= 0) {
            ok = err == 0;
            break;
        }
        if (entry.name[0] == '.') {
            bool special = strcmp(entry.name, ".") == 0 || strcmp(entry.name, "..") == 0;
            if (!o->all && (special || !o->almost_all))
                continue;
        }
        char path[MAX_PATH];
        struct statbuf stat;
        if ((size_t) snprintf(path, sizeof(path), "%s/%s", dir, entry.name) >= sizeof(path) ||
                generic_statat(AT_PWD, path, &stat, false) < 0) {
            ok = false;
            break;
        }
        char *name = alloc(b, strlen(entry.name) + 1);
        strcpy(name, entry.name);
        ok = ls_add(b, list, o, name, stat.mode);
    }
    fd_close(fd);
    return ok;
}

static void ls_print(struct builtin *b, struct ls_list *list, struct ls_options *o) {
    if (list->count == 0)
        return;
    // Use as many columns as possible. Each takes at least 3 characters.
    size_t columns = o->width / 3 + 1;
    if (columns > list->count)
        columns = list->count;
    size_t rows;
    for (;; columns--) {
        rows = (list->count + columns - 1) / columns;
        size_t total = 0;
        for (size_t start = 0; start < list->count; start += rows) {
            size_t widest = 0;
            for (size_t i = start; i < start + rows && i < list->count; i++)
                if (list->sorted[i]->width > widest)
                    widest = list->sorted[i]->width;
            total += widest + (start > 0 ? 2 : 0);
        }
        if (total < o->width || columns == 1)
            break;
    }
    size_t *widths = alloc(b, columns * sizeof(*widths));
    memset(widths, 0, columns * sizeof(*widths));
    for (size_t i = 0; i < list->count; i++)
        if (list->sorted[i]->width > widths[i / rows])
            widths[i / rows] = list->sorted[i]->width;

    for (size_t row = 0; row < rows; row++) {
        for (size_t i = row; i < list->count; i += rows) {
            struct ls_entry *entry = list->sorted[i];
            if (o->color)
                put_string(b, ls_color(entry->mode));
            put_string(b, entry->name);
            if (o->color)
                put_string(b, "\033[m");
            char suffix = ls_suffix(entry->mode, o);
            if (suffix != '\0')
                put_char(b, suffix);
            if (i + rows < list->count)
                for (size_t width = entry->width; width < widths[i / rows] + 2; width++)
                    put_char(b, ' ');
        }
        put_char(b, '\n');
    }
}

static int ls(struct builtin *b) {
    struct ls_options o = {};
    int first = 1;
    // 1 for --color=always, 0 for --color=never, -1 for the usual (only on a terminal, which is the only place
    // this runs)
    int color = -1;
    for (; first < b->argc && b->argv[first][0] == '-'; first++) {
        const char *option = b->argv[first] + 1;
        if (*option == '\0')
            return NOT_HANDLED;
        if (*option == '-') {
            const char *when = option + 1;
            if (strcmp(when, "color") == 0 || strcmp(when, "color=always") == 0 || strcmp(when, "color=auto") == 0)
                color = 1;
            else if (strcmp(when, "color=never") == 0)
                color = 0;
            else
                return NOT_HANDLED;
            continue;
        }
        for (; *option != '\0'; option++) {
            if (*option == 'a') o.all = true;
            else if (*option == 'A') o.almost_all = true;
            else if (*option == 'F') o.classify = true;
            else if (*option == 'p') o.slashes = true;
            else if (*option == 'r') o.reverse = true;
            else return NOT_HANDLED;
        }
    }
    if ((o.all && o.almost_all) || (o.classify && o.slashes))
        return NOT_HANDLED;

    // Only if this is a terminal
    struct fd *out = f_get(1);
    struct winsize_ winsize = {};
    if (out->ops->ioctl_size == NULL || out->ops->ioctl == NULL ||
            out->ops->ioctl_size(TIOCGWINSZ_) != sizeof(winsize) ||
            out->ops->ioctl(out, TIOCGWINSZ_, &winsize) < 0)
        return NOT_HANDLED;
    o.width = winsize.col;
    if (o.width < 10 || get_env(b, "COLUMNS") != NULL)
        return NOT_HANDLED;
    const char *term = get_env(b, "TERM");
    o.color = color == 1 || (color == -1 && (term == NULL || strcmp(term, "dumb") != 0));

    // Find out everything before showing anything
    struct ls_list files = {}, dirs = {};
    static char *const here[] = {"."};
    char *const *paths = first < b->argc ? &b->argv[first] : here;
    int path_count = first < b->argc ? b->argc - first : 1;
    for (int i = 0; i < path_count; i++) {
        struct statbuf stat, target;
        if (paths[i][0] == '-' || paths[i][0] == '\0' || generic_statat(AT_PWD, paths[i], &stat, false) < 0)
            return NOT_HANDLED;
        bool is_dir = S_ISDIR(stat.mode);
        if (S_ISLNK(stat.mode)) {
            if (o.classify || o.slashes || generic_statat(AT_PWD, paths[i], &target, true) < 0)
                return NOT_HANDLED;
            is_dir = S_ISDIR(target.mode);
        }
        if (!ls_add(b, is_dir ? &dirs : &files, &o, paths[i], stat.mode))
            return NOT_HANDLED;
    }
    ls_sort(b, &files, &o);
    ls_sort(b, &dirs, &o);
    struct ls_list *contents = alloc(b, (dirs.count + 1) * sizeof(*contents));
    for (size_t i = 0; i < dirs.count; i++) {
        contents[i] = (struct ls_list) {};
        if (!ls_read_dir(b, &contents[i], &o, dirs.sorted[i]->name))
            return NOT_HANDLED;
        ls_sort(b, &contents[i], &o);
    }

    ls_print(b, &files, &o);
    for (size_t i = 0; i < dirs.count; i++) {
        if (path_count > 1) {
            if (i > 0 || files.count > 0)
                put_char(b, '\n');
            put_string(b, dirs.sorted[i]->name);
            put_string(b, ":\n");
        }
        ls_print(b, &contents[i], &o);
    }
    return 0;
}

static const struct {
    const char *name;
    int (*run)(struct builtin *b);
} commands[] = {
    {"base64", base64},
    {"cut", cut},
    {"egrep", grep},
    {"fgrep", grep},
    {"grep", grep},
    {"gunzip", gzip},
    {"gzip", gzip},
    {"ls", ls},
    {"md5sum", checksum},
    {"sha1sum", checksum},
    {"sha256sum", checksum},
    {"sha512sum", checksum},
    {"sort", sort},
    {"wc", wc},
    {"zcat", gzip},
};

void builtin_exec(const char *file, size_t argc, char *argv, char *envp) {
    if (argc == 0 || current->ptrace.traced)
        return;
    const char *name = strrchr(argv, '/');
    name = name != NULL ? name + 1 : argv;
    // `busybox gzip -d ...` is the same command as `gzip -d ...` (the
    // arguments start one further on): it ran 20x slower than the short form
    char *args = argv;
    if (strcmp(name, "busybox") == 0 && argc >= 2) {
        args = argv + strlen(argv) + 1;
        argc--;
        name = args;
    }
    size_t command;
    for (command = 0; command < array_size(commands); command++)
        if (strcmp(commands[command].name, name) == 0)
            break;
    if (command == array_size(commands))
        return;

    // If something else has been installed with this name, use that. Look at the file that
    // was started and not at the program that's running now, because for a script, that's
    // the shell, which is also busybox.
    struct fd *fd = generic_open(file, O_RDONLY_, 0);
    if (IS_ERR(fd))
        return;
    char path[MAX_PATH];
    int err = generic_getpath(fd, path);
    fd_close(fd);
    if (err < 0 || strcmp(path, "/bin/busybox") != 0)
        return;
    // Everything needs somewhere to write to
    if (f_get(1) == NULL)
        return;
    for (const char *e = envp; *e != '\0'; e += strlen(e) + 1)
        if (strcmp(e, "SHELLIX_BUILTINS=0") == 0)
            return;

    struct builtin b = {.name = name, .argc = (int) argc, .envp = envp, .out_fd = 1};
    int status;
    pthread_cleanup_push(free, argv);
    pthread_cleanup_push(free, envp);
    pthread_cleanup_push(free_allocations, &b);
    b.argv = alloc(&b, (argc + 1) * sizeof(char *));
    char *arg = args;
    for (size_t i = 0; i < argc; i++) {
        b.argv[i] = arg;
        arg += strlen(arg) + 1;
    }
    b.argv[argc] = NULL;
    b.out = alloc(&b, CHUNK);

    status = commands[command].run(&b);
    if (status != NOT_HANDLED) {
        flush(&b);
        if (b.write_failed) {
            complain(&b, "standard output: %s", b.write_error == _EPIPE ? "Broken pipe" :
                    b.write_error == _ENOSPC ? "No space left on device" : "I/O error");
            if (status == 0)
                status = strcmp(name, "sort") == 0 ? 2 : 1;
        }
        do_exit_group(status << 8);
    }
    pthread_cleanup_pop(1);
    pthread_cleanup_pop(0);
    pthread_cleanup_pop(0);
}

#else

void builtin_exec(const char *file, size_t argc, char *argv, char *envp) {
    (void) file, (void) argc, (void) argv, (void) envp;
}

#endif
