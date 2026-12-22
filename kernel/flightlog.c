#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "kernel/errno.h"
#include "kernel/flightlog.h"
#include "kernel/mm.h"
#include "kernel/task.h"
#include "fs/proc.h"
#include "util/sync.h"

#define LOG_MAX_SIZE (2 << 20) // then it becomes shellix.log.old
#define LINE_MAX_LEN 2048

static int log_fd = -1;
static char log_path[1024], old_path[1024];
static struct timespec start_time;
static lock_t rotate_lock = LOCK_INITIALIZER;
static atomic_uint lines_since_check;

static void open_file(void) {
    log_fd = open(log_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
}

// When the file is too big, it becomes the old one and a new one is started
static void maybe_rotate(void) {
    if (atomic_fetch_add(&lines_since_check, 1) % 64 != 0)
        return;
    struct stat st;
    if (log_fd < 0 || fstat(log_fd, &st) < 0 || st.st_size < LOG_MAX_SIZE)
        return;
    lock(&rotate_lock);
    if (fstat(log_fd, &st) == 0 && st.st_size >= LOG_MAX_SIZE) {
        rename(log_path, old_path);
        int old_fd = log_fd;
        open_file();
        close(old_fd);
    }
    unlock(&rotate_lock);
}

static void vlog(const char *format, va_list args) {
    if (log_fd < 0)
        return;
    char line[LINE_MAX_LEN];
    struct timespec now, mono;
    clock_gettime(CLOCK_REALTIME, &now);
    clock_gettime(CLOCK_MONOTONIC, &mono);
    struct tm tm;
    localtime_r(&now.tv_sec, &tm);
    double up = (double) (mono.tv_sec - start_time.tv_sec) + (mono.tv_nsec - start_time.tv_nsec) / 1e9;
    int n = snprintf(line, sizeof(line), "%04d-%02d-%02d %02d:%02d:%02d.%03ld +%.1fs ",
            tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
            now.tv_nsec / 1000000, up);
    n += vsnprintf(line + n, sizeof(line) - n - 1, format, args);
    if (n > (int) sizeof(line) - 2)
        n = sizeof(line) - 2;
    // one line per entry, so a message with newlines in it doesn't break the log up
    for (int i = 0; i < n; i++)
        if (line[i] == '\n' || line[i] == '\r')
            line[i] = ' ';
    line[n++] = '\n';
    // One write with O_APPEND: lines from different threads don't mix, and
    // the line is in the file even if the app is killed right after
    (void) !write(log_fd, line, n);
    maybe_rotate();
}

void flightlog(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vlog(format, args);
    va_end(args);
}

// The last line of a file, or "" if there's none
static void last_line(const char *path, char *out, size_t size) {
    out[0] = '\0';
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    char tail[LINE_MAX_LEN + 1];
    off_t end = lseek(fd, 0, SEEK_END);
    off_t start = end > LINE_MAX_LEN ? end - LINE_MAX_LEN : 0;
    ssize_t n = pread(fd, tail, end - start, start);
    close(fd);
    if (n <= 0)
        return;
    tail[n] = '\0';
    while (n > 0 && tail[n - 1] == '\n')
        tail[--n] = '\0';
    char *line = strrchr(tail, '\n');
    line = line ? line + 1 : tail;
    snprintf(out, size, "%s", line);
}

void flightlog_open(const char *dir, const char *version) {
    clock_gettime(CLOCK_MONOTONIC, &start_time);
    mkdir(dir, 0755);
    snprintf(log_path, sizeof(log_path), "%s/shellix.log", dir);
    snprintf(old_path, sizeof(old_path), "%s/shellix.log.old", dir);
    char previous[LINE_MAX_LEN];
    last_line(log_path, previous, sizeof(previous));
    struct stat st;
    if (stat(log_path, &st) == 0 && st.st_size >= LOG_MAX_SIZE)
        rename(log_path, old_path);
    open_file();
    flightlog("=== start: %s, pid %d", version, getpid());
    if (previous[0] != '\0' && strstr(previous, "=== stop") == NULL)
        flightlog("The run before ended without warning: crashed, or ended by iOS (out of memory, or a while in the background). Its last line: %s", previous);
}

// --- memory ---

struct mm *proc_pid_mm(pid_t_ pid);
void proc_count_mm(struct mm *mm, unsigned long *total, unsigned long *resident, unsigned long *shared);

struct top_process {
    pid_t_ pid;
    char comm[16];
    unsigned long resident;
};

void flightlog_sample(uint64_t footprint, uint64_t available, const char *why, const char *state) {
    if (log_fd < 0)
        return;
    // the programs: how many, and the 3 that use the most memory
    struct top_process top[3] = {};
    unsigned processes = 0, threads = 0;
    unsigned long guest_resident = 0;
    // Which processes there are, under pids_lock; their memory is counted
    // after it's let go (see proc_pid_mm)
    struct top_process *procs = calloc(MAX_PID + 1, sizeof(*procs));
    if (procs == NULL)
        return;
    unsigned nprocs = 0;
    lock(&pids_lock);
    for (pid_t_ pid = 1; pid <= MAX_PID; pid++) {
        struct task *task = pid_get_task(pid);
        if (task == NULL || task->exiting || task->zombie)
            continue;
        threads++;
        if (task->pid != task->tgid)
            continue;
        processes++;
        procs[nprocs].pid = pid;
        memcpy(procs[nprocs].comm, task->comm, sizeof(procs[nprocs].comm));
        procs[nprocs].comm[sizeof(procs[nprocs].comm) - 1] = '\0';
        nprocs++;
    }
    unlock(&pids_lock);
    for (unsigned n = 0; n < nprocs; n++) {
        struct mm *mm = proc_pid_mm(procs[n].pid);
        if (mm == NULL)
            continue;
        unsigned long total, resident, shared;
        proc_count_mm(mm, &total, &resident, &shared);
        mm_release(mm);
        struct top_process p = procs[n];
        p.resident = resident;
        guest_resident += resident;
        for (int i = 0; i < 3; i++) {
            if (p.resident > top[i].resident) {
                memmove(&top[i + 1], &top[i], (2 - i) * sizeof(top[0]));
                top[i] = p;
                break;
            }
        }
    }
    free(procs);

    char tops[256] = "";
    size_t len = 0;
    for (int i = 0; i < 3 && top[i].pid != 0; i++)
        len += snprintf(tops + len, sizeof(tops) - len, "%s%s(%d) %luM", i ? ", " : "",
                top[i].comm, top[i].pid, top[i].resident * PAGE_SIZE >> 20);
    uint64_t limit = footprint + available;
    char app[96];
    if (available == 0)
        snprintf(app, sizeof(app), "app %lluM (no limit known)", (unsigned long long) (footprint >> 20));
    else
        snprintf(app, sizeof(app), "app %lluM of %lluM (%lluM left, %d%%)", (unsigned long long) (footprint >> 20),
                (unsigned long long) (limit >> 20), (unsigned long long) (available >> 20), (int) (footprint * 100 / limit));
    flightlog("mem %s: %s, programs %luM, %u processes, %u threads; top: %s%s%s",
            why, app, guest_resident * PAGE_SIZE >> 20, processes, threads, tops,
            state ? "; " : "", state ? state : "");
}

void flightlog_tick(uint64_t footprint, uint64_t available, const char *state) {
    static unsigned ticks;
    static uint64_t last_footprint;
    ticks++;
    uint64_t limit = footprint + available;
    bool tight = available != 0 && available < limit / 4;
    const char *why = NULL;
    if (last_footprint != 0 && footprint > last_footprint + (100 << 20))
        why = "jump";
    else if (ticks % (tight ? 4 : 20) == 0)
        why = tight ? "low" : "every 5s";
    if (why == NULL)
        return;
    last_footprint = footprint;
    flightlog_sample(footprint, available, why, state);
}

// --- kernel messages, at most 20 a second so a flood can't fill the log ---

void flightlog_kernel_message(const char *line) {
    static struct timespec window;
    static unsigned in_window, skipped;
    static lock_t lock_ = LOCK_INITIALIZER;
    if (log_fd < 0)
        return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    lock(&lock_);
    unsigned was_skipped = 0;
    if (now.tv_sec != window.tv_sec) {
        window = now;
        in_window = 0;
        was_skipped = skipped;
        skipped = 0;
    }
    bool log_it = in_window++ < 20;
    if (!log_it)
        skipped++;
    unlock(&lock_);
    if (was_skipped)
        flightlog("kernel: (%u messages left out)", was_skipped);
    if (log_it)
        flightlog("kernel: %s", line);
}

// --- /proc/shellix/log ---

int flightlog_show(struct proc_data *buf, bool old) {
    if (log_fd < 0)
        return _ENOENT;
    int fd = open(old ? old_path : log_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return old ? _ENOENT : _EIO;
    char chunk[16384];
    ssize_t n;
    while ((n = read(fd, chunk, sizeof(chunk))) > 0)
        proc_buf_append(buf, chunk, n);
    close(fd);
    return 0;
}
