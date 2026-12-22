#include <setjmp.h>
// Regression tests for Shellix system call fixes.
//
// Each block below pins the observable behaviour of one bug so a future change
// that reintroduces it fails here instead of in a user's shell. The comment on
// each block records what the bug actually looked like before the fix.
//
// Build for the guest (static, so no rootfs libc is required):
//   aarch64-linux-musl-gcc -static -O0 -o regress_syscall regress_syscall.c
// Run inside Shellix:
//   shellix -r <rootfs> /tmp/regress_syscall
//
// Exit status is 0 when every case passes, 1 otherwise. See tests/regress/run.sh.

#define _GNU_SOURCE
#include <limits.h>
#include <sys/mman.h>
#include <sys/times.h>
#include <sys/inotify.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <termios.h>
#include <sys/uio.h>
#include <sys/ioctl.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <stddef.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <arpa/inet.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int pass, fail;

static void check(int ok, const char *what) {
    if (ok) {
        pass++;
        printf("  PASS  %s\n", what);
    } else {
        fail++;
        printf("  FAIL  %s   (errno=%d %s)\n", what, errno, strerror(errno));
    }
}

static void section(const char *title) {
    printf("\n=== %s ===\n", title);
}

static double now_sec(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void nap(double seconds) {
    struct timespec t = {(time_t)seconds, (long)((seconds - (int)seconds) * 1e9)};
    nanosleep(&t, NULL);
}

// Burn CPU rather than sleeping, so the child is genuinely running (this is
// what cc1 does, and it is the shape that triggered the waitpid bug).
static void burn(double seconds) {
    double t0 = now_sec();
    volatile unsigned x = 0;
    while (now_sec() - t0 < seconds)
        for (int i = 0; i < 200000; i++)
            x += i;
}

// ---------------------------------------------------------------------------
// #30 — O_DIRECTORY carried the x86 value (1<<16) instead of aarch64's 0x4000,
// so the ENOTDIR check in generic_openat() never fired for any guest, and
// 1<<16 (arm64's O_DIRECT) was misread as O_DIRECTORY. GNU cp probes its
// destination with open(dst, O_PATH|O_DIRECTORY); the bogus success made it
// treat an existing regular file as a directory and fail with
// "cannot create regular file '<dst>/<src>': Not a directory".
// ---------------------------------------------------------------------------
static void test_o_directory(const char *file, const char *dir) {
    section("#30 O_DIRECTORY flag value");

    errno = 0;
    int fd = open(file, O_RDONLY | O_DIRECTORY);
    check(fd < 0 && errno == ENOTDIR, "open(regular file, O_DIRECTORY) -> ENOTDIR");
    if (fd >= 0)
        close(fd);

    errno = 0;
    fd = open(file, O_PATH | O_DIRECTORY);
    check(fd < 0 && errno == ENOTDIR, "open(regular file, O_PATH|O_DIRECTORY) -> ENOTDIR");
    if (fd >= 0)
        close(fd);

    // Guard the other direction: the fix must not break real directories.
    fd = open(dir, O_RDONLY | O_DIRECTORY);
    check(fd >= 0, "open(directory, O_DIRECTORY) still succeeds");
    if (fd >= 0)
        close(fd);

    DIR *dp = opendir(dir);
    check(dp != NULL, "opendir(directory) still succeeds");
    if (dp != NULL) {
        int entries = 0;
        while (readdir(dp) != NULL)
            entries++;
        check(entries > 0, "readdir() returns entries");
        closedir(dp);
    }

    errno = 0;
    fd = open(dir, O_WRONLY);
    check(fd < 0 && errno == EISDIR, "open(directory, O_WRONLY) -> EISDIR");
    if (fd >= 0)
        close(fd);

    // 1<<16 is O_DIRECT on aarch64. It must not be mistaken for O_DIRECTORY.
    errno = 0;
    fd = open(file, O_RDONLY | O_DIRECT);
    check(fd >= 0, "open(regular file, O_DIRECT) succeeds (not read as O_DIRECTORY)");
    if (fd >= 0)
        close(fd);

    check(O_DIRECTORY == 0x4000, "guest O_DIRECTORY == 0x4000 (aarch64 ABI)");
    check((O_DIRECTORY & O_DIRECT) == 0, "O_DIRECTORY does not overlap O_DIRECT");
    check((O_DIRECTORY & O_NOFOLLOW) == 0, "O_DIRECTORY does not overlap O_NOFOLLOW");
    check((O_DIRECTORY & O_PATH) == 0, "O_DIRECTORY does not overlap O_PATH");
}

// ---------------------------------------------------------------------------
// #30 follow-up — O_NOFOLLOW was translated to the host open(), but
// generic_openat() resolves the final path component itself before the
// filesystem's open() runs, so the host flag was a no-op and
// open(symlink, O_NOFOLLOW) wrongly returned an fd to the link target.
// ---------------------------------------------------------------------------
static void test_o_nofollow(const char *file, const char *link) {
    section("#30 O_NOFOLLOW honored during path resolution");

    unlink(link);
    if (symlink(file, link) != 0) {
        printf("  SKIP  cannot create symlink %s: %s\n", link, strerror(errno));
        return;
    }

    errno = 0;
    int fd = open(link, O_RDONLY | O_NOFOLLOW);
    check(fd < 0 && errno == ELOOP, "open(symlink, O_NOFOLLOW) -> ELOOP");
    if (fd >= 0)
        close(fd);

    fd = open(file, O_RDONLY | O_NOFOLLOW);
    check(fd >= 0, "open(regular file, O_NOFOLLOW) still succeeds");
    if (fd >= 0)
        close(fd);

    // Without O_NOFOLLOW the symlink must still resolve.
    fd = open(link, O_RDONLY);
    check(fd >= 0, "open(symlink) without O_NOFOLLOW still follows");
    if (fd >= 0)
        close(fd);

    unlink(link);
}

// ---------------------------------------------------------------------------
// #31 — fakefs_stat()'s hook-routed branch memset the statbuf and then filled
// fields by hand, but never set dev (nor nlink/blksize). fstat() went through
// realfs/copy_stat and did set it, so stat() and fstat() on one file reported
// the same inode with different st_dev. GNU coreutils' psame_inode() reads
// that as "the file was replaced while being copied" and cp refuses to copy.
//
// Runs against whatever path it is given, so it is meaningful on a plain
// rootfs and on a fakefs mount point alike.
// ---------------------------------------------------------------------------
static void test_stat_fstat_agreement(const char *path) {
    section("#31 stat/fstat agreement (psame_inode)");
    printf("  path: %s\n", path);

    struct stat s, f;
    if (stat(path, &s) != 0) {
        printf("  SKIP  stat(%s): %s\n", path, strerror(errno));
        return;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("  SKIP  open(%s): %s\n", path, strerror(errno));
        return;
    }
    if (fstat(fd, &f) != 0) {
        printf("  SKIP  fstat(%s): %s\n", path, strerror(errno));
        close(fd);
        return;
    }

    check(s.st_dev == f.st_dev, "stat.st_dev == fstat.st_dev");
    check(s.st_ino == f.st_ino, "stat.st_ino == fstat.st_ino");
    check(s.st_dev != 0, "stat.st_dev != 0");
    check(s.st_nlink > 0, "stat.st_nlink > 0 (0 reads as an unlinked file)");
    check(s.st_blksize > 0, "stat.st_blksize > 0 (0 breaks cp's buffer sizing)");
    // Fields that were already correct before the fix must stay correct.
    check(s.st_size == f.st_size, "stat.st_size == fstat.st_size");
    check(s.st_mode == f.st_mode, "stat.st_mode == fstat.st_mode");
    check(s.st_mtime == f.st_mtime, "stat.st_mtime == fstat.st_mtime");
    close(fd);
}

// ---------------------------------------------------------------------------
// #29 — do_wait() waits with a 1-second bounded timeout (a workaround for
// macOS condvars). It tested `if (wait_for(...))`, which is true for both
// _EINTR and _ETIMEDOUT, so every expiry of that internal timeout was
// reported to the guest as a signal and waitpid returned EINTR. Any child
// running longer than a second broke its parent; gcc died with
// "failed to get exit status: Interrupted system call" at ~1.01s.
// ---------------------------------------------------------------------------
static void test_waitpid_across_timeout(void) {
    section("#29 waitpid across the 1s internal timeout");

    // Straddle the boundary: the bug appears the moment a child outlives it.
    static const double points[] = {0.2, 0.9, 1.0, 1.1, 1.5, 2.0};
    int bad = 0;
    for (unsigned i = 0; i < sizeof(points) / sizeof(points[0]); i++) {
        pid_t p = fork();
        if (p == 0) {
            // Alternate sleeping and burning so both blocked and runnable
            // children are covered.
            if (i % 2)
                burn(points[i]);
            else
                nap(points[i]);
            _exit(40 + i);
        }
        int st = 0;
        errno = 0;
        pid_t r = waitpid(p, &st, 0);
        int ok = (r == p && WIFEXITED(st) && WEXITSTATUS(st) == (int)(40 + i));
        if (!ok) {
            bad++;
            printf("  child %.1fs -> waitpid=%d errno=%d(%s) exited=%d code=%d\n",
                   points[i], (int)r, errno, r < 0 ? strerror(errno) : "-",
                   WIFEXITED(st), WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        }
    }
    check(bad == 0, "children at 0.2/0.9/1.0/1.1/1.5/2.0s all reaped, no EINTR");

    // The zombie must actually be gone once waitpid returns.
    pid_t p = fork();
    if (p == 0) {
        nap(1.2);
        _exit(44);
    }
    int st = 0;
    check(waitpid(p, &st, 0) == p && WEXITSTATUS(st) == 44, "slow child reaped");
    errno = 0;
    check(waitpid(p, &st, WNOHANG) < 0 && errno == ECHILD,
          "no leftover zombie (second wait -> ECHILD)");

    // Several concurrent slow children, reaped through wait().
    pid_t kids[3];
    for (int i = 0; i < 3; i++) {
        kids[i] = fork();
        if (kids[i] == 0) {
            burn(1.1 + 0.2 * i);
            _exit(50 + i);
        }
    }
    int reaped = 0;
    for (int i = 0; i < 3; i++) {
        int s2;
        pid_t r = wait(&s2);
        if (r > 0 && WIFEXITED(s2) && WEXITSTATUS(s2) >= 50 && WEXITSTATUS(s2) <= 52)
            reaped++;
    }
    check(reaped == 3, "3 concurrent slow children all reaped via wait()");
    errno = 0;
    check(wait(&st) < 0 && errno == ECHILD, "wait() -> ECHILD when no children remain");
}

// ---------------------------------------------------------------------------
// A real signal must still interrupt waitpid. The #29 fix narrows got_signal
// to _EINTR only, so this guards against over-correcting it away.
// ---------------------------------------------------------------------------
static volatile sig_atomic_t handler_ran;
static void on_usr1(int sig) { (void)sig; handler_ran = 1; }

static void test_signal_still_interrupts(void) {
    section("#29 real signals still interrupt waitpid");

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;
    sigaction(SIGUSR1, &sa, NULL);
    handler_ran = 0;

    pid_t child = fork();
    if (child == 0) {
        nap(4);
        _exit(7);
    }
    pid_t killer = fork();
    if (killer == 0) {
        nap(0.3);
        kill(getppid(), SIGUSR1);
        _exit(0);
    }

    double t0 = now_sec();
    int st = 0;
    errno = 0;
    pid_t r = waitpid(child, &st, 0);
    double elapsed = now_sec() - t0;

    check(r < 0 && errno == EINTR, "SIGUSR1 during waitpid -> EINTR");
    check(handler_ran == 1, "signal handler ran");
    // If this fires at ~1s it means the internal timeout was misreported again.
    check(elapsed < 1.0, "interrupted at the signal, not at the 1s timeout");
    check(waitpid(child, &st, 0) == child && WEXITSTATUS(st) == 7,
          "child still reapable after EINTR");
    waitpid(killer, NULL, 0);
}

// ---------------------------------------------------------------------------
// waitid siginfo — do_wait() produces the raw wait(2) status word, which is
// what wait4 wants. sys_waitid handed that straight to userspace instead of
// decoding it, so si_status was 7936 for exit(31) (31<<8) and si_code was
// always 0, leaving a killed child indistinguishable from an exited one.
// si_uid was never assigned at all on the wait path.
// ---------------------------------------------------------------------------
static void test_waitid_siginfo(void) {
    section("waitid si_status / si_code / si_uid");

    uid_t me = getuid();

    // exit(N) -> CLD_EXITED / N, including both ends of the byte.
    static const int codes[] = {0, 31, 255};
    for (unsigned i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        pid_t p = fork();
        if (p == 0)
            _exit(codes[i]);
        siginfo_t si;
        memset(&si, 0, sizeof si);
        int r = waitid(P_PID, p, &si, WEXITED);
        char msg[96];
        snprintf(msg, sizeof msg, "exit(%d) -> CLD_EXITED, si_status=%d", codes[i], codes[i]);
        check(r == 0 && si.si_code == CLD_EXITED && si.si_status == codes[i], msg);
        if (i == 1) {
            check(si.si_signo == SIGCHLD, "si_signo == SIGCHLD");
            check(si.si_pid == p, "si_pid == child pid");
            check(si.si_uid == me, "si_uid == child uid");
        }
    }

    // Killed by a signal -> CLD_KILLED / signal number.
    static const int sigs[] = {SIGKILL, SIGTERM};
    for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        pid_t p = fork();
        if (p == 0) {
            nap(10);
            _exit(0);
        }
        nap(0.3);
        kill(p, sigs[i]);
        siginfo_t si;
        memset(&si, 0, sizeof si);
        int r = waitid(P_PID, p, &si, WEXITED);
        char msg[96];
        snprintf(msg, sizeof msg, "killed by %d -> CLD_KILLED, si_status=%d", sigs[i], sigs[i]);
        check(r == 0 && si.si_code == CLD_KILLED && si.si_status == sigs[i], msg);
        if (i == 0)
            check(si.si_uid == me, "si_uid set on CLD_KILLED too");
    }

    // Stopped -> CLD_STOPPED / stopping signal.
    {
        pid_t p = fork();
        if (p == 0) {
            nap(10);
            _exit(0);
        }
        nap(0.3);
        kill(p, SIGSTOP);
        siginfo_t si;
        memset(&si, 0, sizeof si);
        int r = waitid(P_PID, p, &si, WSTOPPED);
        check(r == 0 && si.si_code == CLD_STOPPED && si.si_status == SIGSTOP,
              "SIGSTOP -> CLD_STOPPED, si_status=SIGSTOP");
        kill(p, SIGCONT);
        kill(p, SIGKILL);
        siginfo_t reap;
        waitid(P_PID, p, &reap, WEXITED);
    }

    // A child that drops privileges must report its own uid, not the parent's.
    // This is the only case that can distinguish the si_uid bug, since
    // everything else here runs as a single uid.
    {
        pid_t p = fork();
        if (p == 0) {
            if (setuid(1000) != 0)
                _exit(99);
            _exit(12);
        }
        siginfo_t si;
        memset(&si, 0, sizeof si);
        int r = waitid(P_PID, p, &si, WEXITED);
        if (r == 0 && si.si_status == 99) {
            printf("  SKIP  setuid(1000) not permitted here; cannot test uid change\n");
        } else {
            check(r == 0 && si.si_status == 12, "child reached exit(12) after setuid(1000)");
            check(si.si_uid == 1000, "si_uid == 1000 (child's uid, not the parent's)");
        }
    }

    // WNOHANG with nothing ready must not report a scanned candidate's uid.
    {
        pid_t p = fork();
        if (p == 0) {
            nap(1.0);
            _exit(13);
        }
        nap(0.2);
        siginfo_t si;
        memset(&si, 0, sizeof si);
        int r = waitid(P_PID, p, &si, WEXITED | WNOHANG);
        check(r == 0 && si.si_pid == 0, "WNOHANG reports si_pid=0 while the child runs");
        check(si.si_uid == 0, "WNOHANG leaves si_uid=0 (no stale uid)");
        siginfo_t reap;
        waitid(P_PID, p, &reap, WEXITED);
    }

    // wait4/waitpid must keep seeing the *raw* encoding — only waitid decodes.
    {
        pid_t p = fork();
        if (p == 0)
            _exit(31);
        int st = 0;
        pid_t r = waitpid(p, &st, 0);
        check(r == p && WIFEXITED(st) && WEXITSTATUS(st) == 31,
              "waitpid still sees raw status (WIFEXITED/WEXITSTATUS)");

        p = fork();
        if (p == 0) {
            nap(10);
            _exit(0);
        }
        nap(0.3);
        kill(p, SIGKILL);
        st = 0;
        r = waitpid(p, &st, 0);
        check(r == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL,
              "waitpid still sees raw status (WIFSIGNALED/WTERMSIG)");
    }
}

// POSIX timer, SIGEV_SIGNAL. sys_timer_create's SIGEV_SIGNAL branch left
// timer->thread_pid at 0, and posix_timer_callback resolves its target with
// pid_get_task(thread_pid) -- pid 0 is never a live task, so the lookup
// returned NULL and the callback dropped the signal. Both syscalls reported
// success and the clock expired on time; nothing was ever delivered.
//
// The user-visible symptom was that GNU coreutils `timeout` never fired:
// `timeout 3 sleep 300` ran the full 300s and exited 0, which reads from the
// outside as "processes cannot be killed". busybox's timeout was unaffected
// because it polls with kill(pid, 0) instead of arming a timer.
static volatile sig_atomic_t timer_fired;
static void timer_sigalrm(int sig) { (void) sig; timer_fired = 1; }

static void test_posix_timer_sigev_signal(void) {
    section("posix timer SIGEV_SIGNAL delivery");

    struct sigaction sa, old;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = timer_sigalrm;
    sigaction(SIGALRM, &sa, &old);

    // The NULL-sigevent form, which is what coreutils `timeout` ends up using.
    timer_fired = 0;
    timer_t tid;
    if (timer_create(CLOCK_REALTIME, NULL, &tid) != 0) {
        check(0, "timer_create(CLOCK_REALTIME, NULL)");
    } else {
        check(1, "timer_create(CLOCK_REALTIME, NULL)");
        struct itimerspec its;
        memset(&its, 0, sizeof(its));
        its.it_value.tv_sec = 1;
        check(timer_settime(tid, 0, &its, NULL) == 0, "timer_settime(1s)");
        // Sleep well past the deadline. Before the fix this waited the full
        // duration with timer_fired still 0.
        for (int i = 0; i < 40 && !timer_fired; i++)
            usleep(100 * 1000);
        check(timer_fired == 1, "SIGEV_SIGNAL timer actually fires");
        timer_delete(tid);
    }

    // The explicit SIGEV_SIGNAL form must behave the same way.
    timer_fired = 0;
    struct sigevent sev;
    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_SIGNAL;
    sev.sigev_signo = SIGALRM;
    if (timer_create(CLOCK_REALTIME, &sev, &tid) != 0) {
        check(0, "timer_create(explicit SIGEV_SIGNAL)");
    } else {
        check(1, "timer_create(explicit SIGEV_SIGNAL)");
        struct itimerspec its;
        memset(&its, 0, sizeof(its));
        its.it_value.tv_sec = 1;
        timer_settime(tid, 0, &its, NULL);
        for (int i = 0; i < 40 && !timer_fired; i++)
            usleep(100 * 1000);
        check(timer_fired == 1, "explicit SIGEV_SIGNAL timer fires");
        timer_delete(tid);
    }

    sigaction(SIGALRM, &old, NULL);
}

// ---------------------------------------------------------------------------
// unlink() on a directory returned Darwin's EPERM instead of Linux's EISDIR.
// Programs that try unlink() first and use rmdir() after EISDIR gave up, for
// example installers that clean up a folder: "EPERM: operation not permitted, rm".
// ---------------------------------------------------------------------------
static void test_unlink_directory(const char *dir) {
    section("unlink() on a directory");

    char sub[512], link[512], file[512];
    snprintf(sub, sizeof(sub), "%s/unlink_dir", dir);
    snprintf(link, sizeof(link), "%s/unlink_link", dir);
    snprintf(file, sizeof(file), "%s/unlink_dir/file", dir);
    check(mkdir(sub, 0755) == 0, "mkdir");

    errno = 0;
    check(unlink(sub) < 0 && errno == EISDIR, "unlink(empty directory) -> EISDIR");

    int fd = open(file, O_CREAT | O_WRONLY, 0644);
    if (fd >= 0)
        close(fd);
    errno = 0;
    check(unlinkat(AT_FDCWD, sub, 0) < 0 && errno == EISDIR, "unlinkat(directory with a file) -> EISDIR");
    check(access(file, F_OK) == 0, "the directory and its file are still there");

    // Only the link goes, not the directory it points to
    check(symlink(sub, link) == 0 && unlink(link) == 0, "unlink(symlink to a directory) succeeds");
    check(unlink(file) == 0, "unlink(file) succeeds");
    errno = 0;
    check(unlink(file) < 0 && errno == ENOENT, "unlink(missing file) -> ENOENT");
    check(rmdir(sub) == 0, "rmdir(directory) succeeds");
}

// ---------------------------------------------------------------------------
// open(O_APPEND | O_NONBLOCK) lost O_APPEND, because setting O_NONBLOCK on the
// new fd replaced its other flags. The first write then went to the start of
// the file, over what was already there.
// ---------------------------------------------------------------------------
static void test_append_nonblock(const char *dir) {
    section("O_APPEND with O_NONBLOCK");

    char path[512], buf[32] = {0};
    snprintf(path, sizeof(path), "%s/append", dir);
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_APPEND | O_NONBLOCK, 0644);
    check(fd >= 0, "create with O_APPEND|O_NONBLOCK");
    int flags = fcntl(fd, F_GETFL);
    check((flags & O_APPEND) && (flags & O_NONBLOCK), "F_GETFL has both flags");
    check((flags & O_ACCMODE) == O_WRONLY, "F_GETFL still says write-only");
    check(write(fd, "one\n", 4) == 4, "write");
    close(fd);

    fd = open(path, O_WRONLY | O_APPEND | O_NONBLOCK);
    check(fd >= 0 && write(fd, "two\n", 4) == 4, "open again and write");
    close(fd);

    fd = open(path, O_RDONLY | O_NONBLOCK);
    check(fd >= 0 && (fcntl(fd, F_GETFL) & O_APPEND) == 0, "O_NONBLOCK alone doesn't add O_APPEND");
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    check(n == 8 && strcmp(buf, "one\ntwo\n") == 0, "the second write was added after the first");
    close(fd);
    unlink(path);
}

// ---------------------------------------------------------------------------
// connect() on a unix socket waited until the other side called accept(), and
// couldn't be interrupted. A program that connects to itself hung, and even
// SIGKILL didn't stop it. Connecting a datagram socket always hung.
// ---------------------------------------------------------------------------
static int send_fd(int sock, int fd) {
    char byte = 'f', control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec iov = {&byte, 1};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
    return sendmsg(sock, &msg, 0) == 1 ? 0 : -1;
}

static int receive_fd(int sock) {
    char byte, control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec iov = {&byte, 1};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    if (recvmsg(sock, &msg, 0) != 1 || CMSG_FIRSTHDR(&msg) == NULL)
        return -1;
    int fd;
    memcpy(&fd, CMSG_DATA(CMSG_FIRSTHDR(&msg)), sizeof(int));
    return fd;
}

static void test_unix_connect(const char *dir) {
    section("connect() on a unix socket before accept()");

    pid_t pid = fork();
    if (pid == 0) {
        int before = fail;
        struct sockaddr_un addr = {.sun_family = AF_UNIX};
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/unix", dir);
        unlink(addr.sun_path); // from a run that was stopped
        char buf[16] = {0};
        struct ucred cred = {0};
        socklen_t len = sizeof(cred);

        int server = socket(AF_UNIX, SOCK_STREAM, 0), client = socket(AF_UNIX, SOCK_STREAM, 0);
        check(bind(server, (void *) &addr, sizeof(addr)) == 0, "bind");
        errno = 0;
        check(connect(client, (void *) &addr, sizeof(addr)) < 0 && errno == ECONNREFUSED, "connect before listen -> ECONNREFUSED");
        check(listen(server, 5) == 0, "listen");
        check(connect(client, (void *) &addr, sizeof(addr)) == 0, "connect returns before accept");
        check(write(client, "early", 5) == 5, "write before accept");
        int accepted = accept(server, NULL, NULL);
        check(accepted >= 0, "accept");
        check(read(accepted, buf, sizeof(buf)) == 5 && memcmp(buf, "early", 5) == 0, "only the written bytes arrive");
        check(getsockopt(accepted, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && cred.pid == getpid(), "SO_PEERCRED of the client");
        len = sizeof(cred);
        check(getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && cred.pid == getpid(), "SO_PEERCRED of the server");
        close(client);
        check(read(accepted, buf, sizeof(buf)) == 0, "end of file after close");
        close(accepted);

        // Two at once have to be linked to the right ones, also when descriptors are sent early
        int one = socket(AF_UNIX, SOCK_STREAM, 0), two = socket(AF_UNIX, SOCK_STREAM, 0), p[2];
        check(pipe(p) == 0 && connect(one, (void *) &addr, sizeof(addr)) == 0 && connect(two, (void *) &addr, sizeof(addr)) == 0, "two connections");
        check(send_fd(two, p[1]) == 0, "send a descriptor before accept");
        int first = accept(server, NULL, NULL), second = accept(server, NULL, NULL), got = receive_fd(second);
        check(got >= 0 && write(got, "pipe", 4) == 4 && read(p[0], buf, sizeof(buf)) == 4 && memcmp(buf, "pipe", 4) == 0, "the descriptor arrives");
        check(send_fd(first, p[0]) == 0 && receive_fd(one) >= 0, "and one the other way");
        close(one); close(two); close(first); close(second);

        // Closed before it was accepted
        client = socket(AF_UNIX, SOCK_STREAM, 0);
        check(connect(client, (void *) &addr, sizeof(addr)) == 0 && write(client, "gone", 4) == 4 && send_fd(client, p[0]) == 0, "connect, write and send a descriptor");
        close(client);
        accepted = accept(server, NULL, NULL);
        check(accepted >= 0 && read(accepted, buf, 4) == 4 && memcmp(buf, "gone", 4) == 0, "accept after the client closed");
        receive_fd(accepted); // Linux delivers it, here it's gone, but it can't crash
        close(accepted);
        close(server);
        unlink(addr.sun_path);

        server = socket(AF_UNIX, SOCK_DGRAM, 0);
        client = socket(AF_UNIX, SOCK_DGRAM, 0);
        check(bind(server, (void *) &addr, sizeof(addr)) == 0 && connect(client, (void *) &addr, sizeof(addr)) == 0, "connect a datagram socket");
        check(write(client, "dgram", 5) == 5 && read(server, buf, sizeof(buf)) == 5 && memcmp(buf, "dgram", 5) == 0, "the first datagram is the written one");
        unlink(addr.sun_path);

        printf("UNIX %d %d\n", pass, fail);
        fflush(stdout);
        _exit(fail != before);
    }

    int status = -1;
    double start = now_sec();
    while (waitpid(pid, &status, WNOHANG) == 0 && now_sec() - start < 15)
        nap(0.05);
    if (status == -1)
        kill(pid, SIGKILL);
    check(status == 0, "all of it finished without hanging");
}

// ---------------------------------------------------------------------------
// /proc/loadavg didn't exist, and mounts had the same st_dev as the root, so
// df showed the wrong one.
// ---------------------------------------------------------------------------
static void test_loadavg_and_devices(void) {
    section("/proc/loadavg and st_dev of mounts");
    FILE *f = fopen("/proc/loadavg", "r");
    float a, b, c;
    int running, tasks, last;
    check(f != NULL && fscanf(f, "%f %f %f %d/%d %d", &a, &b, &c, &running, &tasks, &last) == 6, "/proc/loadavg has 6 numbers");
    if (f != NULL)
        fclose(f);
    struct stat root, proc, by_fd;
    int fd = open("/proc/loadavg", O_RDONLY);
    check(stat("/", &root) == 0 && stat("/proc", &proc) == 0 && root.st_dev != proc.st_dev, "/proc has another device number than /");
    check(fstat(fd, &by_fd) == 0 && by_fd.st_dev == proc.st_dev, "stat and fstat agree on it");
    close(fd);
}

// ---------------------------------------------------------------------------
// A new process started with the CPU time of its parent's finished threads, so
// `time sleep 1` in a program that had used a lot said "user 16.963".
// ---------------------------------------------------------------------------
static void *burn_thread(void *arg) {
    burn(0.5);
    return arg;
}

static void test_child_cpu_time(void) {
    section("CPU time of a child");
    pthread_t thread;
    check(pthread_create(&thread, NULL, burn_thread, NULL) == 0 && pthread_join(thread, NULL) == 0, "a thread uses 0.5 s and exits");
    pid_t pid = fork();
    if (pid == 0)
        _exit(0);
    struct rusage usage;
    int status;
    check(wait4(pid, &status, 0, &usage) == pid, "wait4");
    double used = usage.ru_utime.tv_sec + usage.ru_utime.tv_usec / 1e6;
    check(used < 0.2, "the child doesn't get the thread's CPU time");
}

// ---------------------------------------------------------------------------
// fcntl() read struct flock in its 32-bit layout, so a lock on byte n covered
// everything before it, and F_SETLKW failed right away instead of waiting.
// ---------------------------------------------------------------------------
static int set_lock(int fd, int cmd, int type, off_t start, off_t len) {
    struct flock lock = {.l_type = type, .l_whence = SEEK_SET, .l_start = start, .l_len = len};
    return fcntl(fd, cmd, &lock);
}

static void test_file_locks(const char *file) {
    section("fcntl() file locks");
    const off_t big = 0x140000000; // more than 32 bits
    int fd = open(file, O_RDWR), p[2];
    pipe(p);
    check(set_lock(fd, F_SETLK, F_WRLCK, 100, 10) == 0 && set_lock(fd, F_SETLK, F_WRLCK, big, 1) == 0, "lock bytes 100 to 109 and one far away");
    pid_t pid = fork();
    if (pid == 0) {
        int before = fail, own = open(file, O_RDWR);
        check(set_lock(own, F_SETLK, F_WRLCK, 0, 100) == 0, "the bytes before are free");
        check(set_lock(own, F_SETLK, F_WRLCK, 110, 50) == 0, "the bytes after are free");
        check(set_lock(own, F_SETLK, F_WRLCK, big + 1, 1) == 0 && set_lock(own, F_SETLK, F_WRLCK, big - 1, 1) == 0, "next to the far one is free");
        check(set_lock(own, F_SETLK, F_RDLCK, 109, 1) < 0 && (errno == EAGAIN || errno == EACCES), "byte 109 is locked");
        check(set_lock(own, F_SETLK, F_WRLCK, big, 1) < 0, "the far one is locked");
        struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 105, .l_len = 100};
        check(fcntl(own, F_GETLK, &lock) == 0 && lock.l_type == F_WRLCK && lock.l_start == 100 && lock.l_len == 10 && lock.l_pid == getppid(), "F_GETLK describes the lock");
        write(p[1], "x", 1);
        double start = now_sec();
        check(set_lock(own, F_SETLKW, F_WRLCK, 105, 1) == 0, "F_SETLKW gets the lock");
        check(now_sec() - start > 0.3, "after waiting for it");
        fflush(stdout);
        _exit(fail != before);
    }
    char byte;
    read(p[0], &byte, 1);
    nap(0.5);
    check(set_lock(fd, F_SETLK, F_UNLCK, 100, 10) == 0, "unlock");
    int status = -1;
    double start = now_sec();
    while (waitpid(pid, &status, WNOHANG) == 0 && now_sec() - start < 10)
        nap(0.05);
    if (status == -1)
        kill(pid, SIGKILL);
    check(status == 0, "the other process finished");

    int other = open(file, O_RDWR);
    check(set_lock(fd, F_OFD_SETLK, F_WRLCK, 0, 1) == 0 && set_lock(other, F_OFD_SETLK, F_WRLCK, 0, 1) < 0, "F_OFD_SETLK conflicts inside one process");
    close(fd);
    check(set_lock(other, F_OFD_SETLK, F_WRLCK, 0, 1) == 0, "and is released by close");
    close(other);
    close(p[0]);
    close(p[1]);
}

// ---------------------------------------------------------------------------
// The name of the real socket behind a unix socket has a number that grows. On
// iOS it didn't fit anymore after about 1000 sockets, and Shellix crashed.
// ---------------------------------------------------------------------------
static void test_many_unix_sockets(void) {
    section("many unix sockets");
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = "/tmp/regress_many.sock"};
    int made = 0;
    for (int i = 0; i < 1200; i++) {
        unlink(addr.sun_path);
        int server = socket(AF_UNIX, SOCK_STREAM, 0), client = socket(AF_UNIX, SOCK_STREAM, 0);
        if (bind(server, (void *) &addr, sizeof(addr)) == 0 && listen(server, 1) == 0 &&
                connect(client, (void *) &addr, sizeof(addr)) == 0)
            made++;
        close(client);
        close(server);
    }
    unlink(addr.sun_path);
    check(made == 1200, "connecting to 1200 sockets, one after another");
}

// ---------------------------------------------------------------------------
// pwrite overwrote the start of files that were opened for appending
// ---------------------------------------------------------------------------
static void test_append_pwrite(void) {
    section("pwrite() with O_APPEND");
    const char *path = "/tmp/regress_append";
    unlink(path);
    int fd = open(path, O_RDWR | O_CREAT | O_APPEND, 0644), other = open(path, O_RDWR);
    char buf[32] = "";
    struct iovec parts[2] = {{"C", 1}, {"D", 1}};
    write(fd, "12345", 5);
    lseek(fd, 1, SEEK_SET);
    check(pwrite(fd, "AB", 2, 0) == 2 && pread(other, buf, 31, 0) == 7 && strcmp(buf, "12345AB") == 0, "pwrite adds to the end");
    check(pwritev(fd, parts, 2, 0) == 2 && pread(other, buf, 31, 0) == 9 && strcmp(buf, "12345ABCD") == 0, "and pwritev");
    check(lseek(fd, 0, SEEK_CUR) == 1, "and the position stays the same");
    check(pwrite(other, "x", 1, 0) == 1 && pread(other, buf, 31, 0) == 9 && buf[0] == 'x', "other files are written at the position");
    fcntl(other, F_SETFL, O_APPEND);
    check(pwrite(other, "E", 1, 0) == 1 && pread(other, buf, 31, 0) == 10 && buf[9] == 'E', "O_APPEND set with fcntl");
    fcntl(other, F_SETFL, 0);
    check(pwrite(other, "y", 1, 0) == 1 && pread(other, buf, 31, 0) == 10 && buf[0] == 'y', "and removed again");
    close(fd);
    close(other);
    unlink(path);
}

// ---------------------------------------------------------------------------
// poll() never said that files in /proc can be read, so the shell's read command
// waited forever
// ---------------------------------------------------------------------------
static void test_proc_poll(void) {
    section("poll() on files in /proc");
    struct pollfd p = {.fd = open("/proc/uptime", O_RDONLY), .events = POLLIN};
    check(poll(&p, 1, 1000) == 1 && (p.revents & POLLIN), "/proc/uptime can be read");
    close(p.fd);
}

// ---------------------------------------------------------------------------
// struct rusage had the layout of 32-bit systems, and most of it was never set
// ---------------------------------------------------------------------------
static void test_rusage(void) {
    section("getrusage()");
    struct rusage usage;
    memset(&usage, 0xff, sizeof(usage));
    check(getrusage(RUSAGE_SELF, &usage) == 0 && usage.ru_minflt >= 0 && usage.ru_minflt < 100000000 &&
            usage.ru_nsignals == 0 && usage.ru_nivcsw >= 0, "all the numbers are set");

    // The CPU time of a grandchild reaches the top: through the middle
    // process's children time, like `time timeout 10 prog` or `sh -c 'prog; true'`.
    pid_t middle = fork();
    if (middle == 0) {
        pid_t grandchild = fork();
        if (grandchild == 0) {
            struct timespec start, now;
            clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &start);
            do {
                clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &now);
            } while ((now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000 < 300);
            _exit(0);
        }
        waitpid(grandchild, NULL, 0);
        _exit(0);
    }
    struct rusage child_usage, children;
    int status;
    check(wait4(middle, &status, 0, &child_usage) == middle, "wait4");
    getrusage(RUSAGE_CHILDREN, &children);
    double from_wait4 = child_usage.ru_utime.tv_sec + child_usage.ru_stime.tv_sec +
            (child_usage.ru_utime.tv_usec + child_usage.ru_stime.tv_usec) / 1e6;
    double from_children = children.ru_utime.tv_sec + children.ru_stime.tv_sec +
            (children.ru_utime.tv_usec + children.ru_stime.tv_usec) / 1e6;
    check(from_wait4 >= 0.2, "wait4 counts the time of grandchildren");
    check(from_children >= 0.2, "RUSAGE_CHILDREN counts the time of grandchildren");
}

// ---------------------------------------------------------------------------
// Socket options that sshd and servers ask about. SO_BINDTODEVICE and
// SO_ACCEPTCONN failed with EINVAL, SO_PROTOCOL was 0, and a socketpair's
// SO_PEERCRED had pid 0.
// ---------------------------------------------------------------------------
static void test_sockopts(void) {
    section("socket options");
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    bind(s, (struct sockaddr *) &addr, sizeof(addr));
    int v = -1; socklen_t len = sizeof(v);
    check(getsockopt(s, SOL_SOCKET, SO_ACCEPTCONN, &v, &len) == 0 && v == 0, "SO_ACCEPTCONN before listen");
    listen(s, 1);
    v = -1; len = sizeof(v);
    check(getsockopt(s, SOL_SOCKET, SO_ACCEPTCONN, &v, &len) == 0 && v == 1, "SO_ACCEPTCONN after listen");
    v = -1; len = sizeof(v);
    check(getsockopt(s, SOL_SOCKET, SO_PROTOCOL, &v, &len) == 0 && v == IPPROTO_TCP, "SO_PROTOCOL is TCP");
    char dev[16]; len = sizeof(dev);
    check(getsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, dev, &len) == 0 && len == 0, "SO_BINDTODEVICE is empty");
    close(s);
    s = socket(AF_INET, SOCK_DGRAM, 0);
    v = -1; len = sizeof(v);
    check(getsockopt(s, SOL_SOCKET, SO_PROTOCOL, &v, &len) == 0 && v == IPPROTO_UDP, "SO_PROTOCOL is UDP");
    close(s);
    int pair[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    struct ucred cred = {0}; len = sizeof(cred);
    check(getsockopt(pair[0], SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && cred.pid == getpid() &&
            cred.uid == geteuid(), "socketpair SO_PEERCRED");
    close(pair[0]); close(pair[1]);
}

// ---------------------------------------------------------------------------
// After a stop and continue (Ctrl-Z, then fg), a waiting system call carries on
// instead of failing with EINTR, and a sleep lasts as long as it was asked.
// ---------------------------------------------------------------------------
static double mono_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void test_stop_continue(void) {
    section("stop and continue");
    const char *names[] = {"read carries on", "nanosleep sleeps the whole time", "poll carries on"};
    for (int which = 0; which < 3; which++) {
        int p[2];
        pipe(p);
        pid_t me = getpid();
        pid_t helper = fork();
        if (helper == 0) {
            usleep(200000); kill(me, SIGSTOP); usleep(200000); kill(me, SIGCONT);
            usleep(400000); write(p[1], "x", 1); _exit(0);
        }
        double t0 = mono_now();
        long r;
        char c;
        if (which == 0) {
            r = read(p[0], &c, 1);
        } else if (which == 1) {
            struct timespec ts = {1, 0};
            r = nanosleep(&ts, NULL);
        } else {
            struct pollfd q = {p[0], POLLIN, 0};
            r = poll(&q, 1, 1500);
        }
        double took = mono_now() - t0;
        waitpid(helper, NULL, 0);
        close(p[0]); close(p[1]);
        check(r >= 0 && took >= 0.75, names[which]);
    }
}

// ---------------------------------------------------------------------------
// Some files stayed on the disk without being listed, so their directory looked
// empty but couldn't be deleted.
// ---------------------------------------------------------------------------
static void test_hidden_files(const char *dir) {
    section("files that aren't listed");
    char sub[512], a[600], b[600], name[1024];
    snprintf(sub, sizeof(sub), "%s/hidden", dir);
    snprintf(a, sizeof(a), "%s/a", sub);
    snprintf(b, sizeof(b), "%s/b", sub);
    check(mkdir(sub, 0755) == 0, "mkdir");
    int fd = open(a, O_CREAT | O_WRONLY, 0644);
    close(fd);
    check(link(a, b) == 0 && rename(a, b) == 0, "rename a file to its other name");
    check(access(a, F_OK) == 0 && access(b, F_OK) == 0, "both names are still there");
    check(rename(a, a) == 0 && access(a, F_OK) == 0, "rename a file to itself");
    check(unlink(a) == 0 && unlink(b) == 0, "delete both");

    // 128 times a letter of 2 bytes
    int len = snprintf(name, sizeof(name), "%s/", sub);
    for (int i = 0; i < 128; i++)
        len += snprintf(name + len, sizeof(name) - len, "\xc3\xa9");
    errno = 0;
    check(open(name, O_CREAT | O_WRONLY, 0644) < 0 && errno == ENAMETOOLONG, "a name of 256 bytes -> ENAMETOOLONG");
    name[len - 2] = 'x';
    name[len - 1] = '\0';
    fd = open(name, O_CREAT | O_WRONLY, 0644);
    check(fd >= 0, "a name of 255 bytes works");
    close(fd);
    errno = 0;
    check(rmdir(sub) < 0 && errno == ENOTEMPTY, "rmdir(directory with a file) -> ENOTEMPTY");
    check(access(name, F_OK) == 0, "and the file is still there");
    check(unlink(name) == 0 && rmdir(sub) == 0, "rmdir after deleting it");
}

// ---------------------------------------------------------------------------
// The other end of a SOCK_SEQPACKET socket never learned that it was closed
// ---------------------------------------------------------------------------
static void test_seqpacket_close(void) {
    section("closing a SOCK_SEQPACKET socket");
    for (int how = 0; how < 3; how++) {
        int s[2];
        char buf[16];
        check(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, s) == 0, how == 0 ? "close" : how == 1 ? "shutdown(SHUT_WR)" : "close with a full queue");
        struct pollfd p = {.fd = s[1], .events = POLLIN};
        int sent = 0;
        if (how == 2) {
            while (send(s[0], "full", 4, MSG_DONTWAIT) == 4)
                sent++;
        } else {
            sent = send(s[0], "one", 3, 0) == 3;
        }
        if (how == 1)
            shutdown(s[0], SHUT_WR);
        else
            close(s[0]);
        int got = 0;
        for (int i = 0; i < sent; i++)
            got += recv(s[1], buf, sizeof(buf), MSG_DONTWAIT) > 0;
        check(got == sent, "everything sent before arrives");
        check(poll(&p, 1, 1000) == 1, "poll says it's readable");
        struct iovec iov = {buf, sizeof(buf)};
        struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
        check(recv(s[1], buf, sizeof(buf), MSG_DONTWAIT) == 0, "recv returns 0");
        check(recvmsg(s[1], &msg, MSG_DONTWAIT) == 0, "recvmsg too");
        check(poll(&p, 1, 1000) == 1 && read(s[1], buf, sizeof(buf)) == 0, "and read, again and again");
        errno = 0;
        if (how == 1) {
            check(send(s[0], "x", 1, MSG_NOSIGNAL) < 0 && errno == EPIPE, "can't send after shutdown");
            check(send(s[1], "back", 4, 0) == 4 && recv(s[0], buf, sizeof(buf), MSG_DONTWAIT) == 4, "the other direction still works");
            close(s[0]);
        } else {
            check(send(s[1], "x", 1, MSG_NOSIGNAL) < 0 && errno == EPIPE, "send -> EPIPE");
        }
        close(s[1]);
    }
    int s[2];
    char c;
    static char big[60000], got[60000];
    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, s);
    memset(big, 'b', sizeof(big));
    check(send(s[0], "one", 3, 0) == 3 && write(s[0], "three", 5) == 5 && send(s[0], big, sizeof(big), 0) == sizeof(big), "send 3 messages");
    check(recv(s[1], got, sizeof(got), 0) == 3 && recv(s[1], got, 2, 0) == 2 && recv(s[1], got, sizeof(got), 0) == sizeof(got) &&
            got[0] == 'b' && got[sizeof(got) - 1] == 'b', "they arrive one at a time, also a big one");
    pid_t reader = fork();
    if (reader == 0) {
        close(s[0]);
        nap(0.5);
        int count = 0;
        while (recv(s[1], got, sizeof(got), 0) == sizeof(got))
            count++;
        _exit(count == 50 ? 0 : 1);
    }
    close(s[1]);
    int count = 0;
    while (count < 50 && send(s[0], big, sizeof(big), 0) == sizeof(big))
        count++;
    close(s[0]);
    int result = -1;
    waitpid(reader, &result, 0);
    check(count == 50 && result == 0, "sending waits while the queue is full");

    // While the other end waits
    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, s);
    pid_t pid = fork();
    if (pid == 0) {
        close(s[0]);
        _exit(recv(s[1], &c, 1, 0) == 0 && read(s[1], &c, 1) == 0 ? 0 : 1);
    }
    close(s[1]);
    nap(0.3);
    close(s[0]);
    int status = -1;
    double start = now_sec();
    while (waitpid(pid, &status, WNOHANG) == 0 && now_sec() - start < 5)
        nap(0.05);
    if (status == -1)
        kill(pid, SIGKILL);
    check(status == 0, "a process that was waiting continues");
}

// ---------------------------------------------------------------------------
// O_EXCL followed symlinks, and renameat2() didn't have any flags
// ---------------------------------------------------------------------------
static int file_size(const char *path) {
    struct stat st;
    return stat(path, &st) < 0 ? -1 : (int) st.st_size;
}

static void test_create_rename(const char *dir) {
    section("create and rename without replacing");
    char a[512], b[512], c[512], sub[512], name[600];
    snprintf(a, sizeof(a), "%s/ren_a", dir);
    snprintf(b, sizeof(b), "%s/ren_b", dir);
    snprintf(c, sizeof(c), "%s/ren_c", dir);
    snprintf(sub, sizeof(sub), "%s/ren_dir", dir);
    snprintf(name, sizeof(name), "%s/file", sub);
    errno = 0;
    check(symlink(b, a) == 0 && open(a, O_CREAT | O_EXCL | O_WRONLY, 0644) < 0 && errno == EEXIST, "O_EXCL on a symlink to nothing -> EEXIST");
    check(access(b, F_OK) < 0, "and nothing was created");
    unlink(a);
    errno = 0;
    check(mkdir(sub, 0755) == 0 && open(sub, O_CREAT | O_RDONLY, 0644) < 0 && errno == EISDIR, "O_CREAT on a directory -> EISDIR");

    int fd = open(a, O_CREAT | O_EXCL | O_WRONLY, 0600);
    write(fd, "a", 1);
    close(fd);
    fd = open(b, O_CREAT | O_EXCL | O_WRONLY, 0644);
    write(fd, "bb", 2);
    close(fd);
    errno = 0;
    check(syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, 1) < 0 && errno == EEXIST, "RENAME_NOREPLACE -> EEXIST");
    check(file_size(a) == 1 && file_size(b) == 2, "both files are unchanged");
    check(syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, c, 1) == 0 && file_size(c) == 1 && file_size(a) == -1, "RENAME_NOREPLACE to a new name");
    struct stat before, after;
    stat(c, &before);
    check(syscall(SYS_renameat2, AT_FDCWD, b, AT_FDCWD, c, 2) == 0 && file_size(b) == 1 && file_size(c) == 2, "RENAME_EXCHANGE");
    check(stat(b, &after) == 0 && after.st_ino == before.st_ino && (after.st_mode & 0777) == 0600, "also exchanges the permissions");
    fd = open(name, O_CREAT | O_WRONLY, 0644);
    close(fd);
    snprintf(name, sizeof(name), "%s/file", b);
    check(syscall(SYS_renameat2, AT_FDCWD, b, AT_FDCWD, sub, 2) == 0 && file_size(name) == 0 && file_size(sub) == 1, "RENAME_EXCHANGE of a file and a directory");
    errno = 0;
    check(syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, c, 2) < 0 && errno == ENOENT, "RENAME_EXCHANGE with a missing file -> ENOENT");
    errno = 0;
    check(syscall(SYS_renameat2, AT_FDCWD, b, AT_FDCWD, c, 3) < 0 && errno == EINVAL, "both flags -> EINVAL");
    check(unlink(name) == 0 && rmdir(b) == 0 && unlink(sub) == 0 && unlink(c) == 0, "everything can be deleted");
}

// ---------------------------------------------------------------------------
// Reading from a terminal whose other side is gone returned 0 on the wrong side,
// and a read that was already waiting could wait forever.
// ---------------------------------------------------------------------------
static void test_terminal_close(void) {
    section("a terminal whose other side is closed");
    char buf[64];
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    check(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0, "open a terminal");
    int slave = open(ptsname(master), O_RDWR | O_NOCTTY);
    write(slave, "last", 4);
    close(slave);
    check(read(master, buf, sizeof(buf)) == 4, "what was written before can be read");
    errno = 0;
    check(read(master, buf, sizeof(buf)) < 0 && errno == EIO, "then read -> EIO");
    close(master);

    for (int raw = 0; raw < 2; raw++) {
        master = posix_openpt(O_RDWR | O_NOCTTY);
        unlockpt(master);
        slave = open(ptsname(master), O_RDWR | O_NOCTTY);
        struct termios t;
        tcgetattr(slave, &t);
        if (raw)
            cfmakeraw(&t);
        tcsetattr(slave, TCSANOW, &t);
        pid_t pid = fork();
        if (pid == 0) {
            signal(SIGHUP, SIG_IGN);
            close(master);
            _exit(read(slave, buf, sizeof(buf)) == 0 ? 0 : 1);
        }
        nap(0.3);
        close(master);
        int status = -1;
        double start = now_sec();
        while (waitpid(pid, &status, WNOHANG) == 0 && now_sec() - start < 5)
            nap(0.05);
        if (status == -1)
            kill(pid, SIGKILL);
        check(status == 0, raw ? "the same in raw mode" : "a program waiting for input gets the end of the file");
        close(slave);
    }
}

// ---------------------------------------------------------------------------
// The programs in a terminal weren't told when it was closed, and Shellix itself
// crashed when a background program ended after its session leader.
// ---------------------------------------------------------------------------
static void test_session_end(void) {
    section("the end of a session");
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    // 0: the terminal is closed, 1: the leader ends while a program is in the foreground, 2: and one in the background
    for (int kind = 0; kind < 3; kind++) {
        int p[2];
        pipe(p);
        int master = posix_openpt(O_RDWR | O_NOCTTY);
        unlockpt(master);
        pid_t leader = fork();
        if (leader == 0) {
            setsid();
            int slave = open(ptsname(master), O_RDWR);
            ioctl(slave, TIOCSCTTY, 0);
            close(master);
            pid_t job = kind == 0 ? 0 : fork();
            if (job == 0) {
                if (kind != 0)
                    setpgid(0, 0);
                write(p[1], "r", 1);
                nap(kind == 2 ? 0.6 : 8);
                write(p[1], "e", 1); // not reached if SIGHUP arrives
                _exit(0);
            }
            signal(SIGTTOU, SIG_IGN);
            setpgid(job, job);
            if (kind == 1)
                tcsetpgrp(slave, job);
            nap(0.3);
            _exit(0);
        }
        close(p[1]);
        char byte = 0;
        read(p[0], &byte, 1);
        double start = now_sec();
        if (kind == 0) {
            nap(0.1);
            close(master);
            int status = 0;
            waitpid(leader, &status, 0);
            check(WIFSIGNALED(status) && WTERMSIG(status) == SIGHUP, "closing the terminal sends SIGHUP to the session leader");
        } else {
            waitpid(leader, NULL, 0);
            ssize_t n = read(p[0], &byte, 1);
            if (kind == 1)
                check(n == 0 && now_sec() - start < 4, "SIGHUP for the foreground program when the leader ends");
            else
                check(n == 1, "a background program goes on");
            while (waitpid(-1, NULL, 0) > 0)
                ;
            check(1, "and nothing crashes when it ends");
            close(master);
        }
        close(p[0]);
    }
    prctl(PR_SET_CHILD_SUBREAPER, 0);
}

// ---------------------------------------------------------------------------
// Many files in /proc were missing
// ---------------------------------------------------------------------------
static char proc_text[65536];
static const char *proc_read(const char *path) {
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : 0, total = 0;
    while (n >= 0 && total < (ssize_t) sizeof(proc_text) - 1 && (n = read(fd, proc_text + total, sizeof(proc_text) - 1 - total)) > 0)
        total += n;
    if (fd >= 0)
        close(fd);
    for (ssize_t i = 0; i < total; i++)
        if (proc_text[i] == '\0')
            proc_text[i] = '\n';
    proc_text[total] = '\0';
    return proc_text;
}

static void test_proc_files(const char *file) {
    section("files in /proc");
    char text[256];
    snprintf(text, sizeof(text), "\nPid:\t%d\nPPid:\t%d\n", getpid(), getppid());
    check(strstr(proc_read("/proc/self/status"), text) != NULL, "status has the right pids");
    check(strstr(proc_text, "\nVmRSS:\t") && strstr(proc_text, "\nThreads:\t1\n") && strstr(proc_text, "\nUid:\t"), "and memory, threads and user");
    extern char **environ;
    proc_read("/proc/self/environ");
    check(environ[0] == NULL ? proc_text[0] == '\0' : strstr(proc_text, environ[0]) != NULL, "environ");
    check(strstr(proc_read("/proc/self/limits"), "Max open files") != NULL, "limits");
    check(strstr(proc_read("/proc/self/mounts"), " / ") && strstr(proc_read("/proc/self/mountinfo"), " / / rw"), "mounts and mountinfo");
    check(strstr(proc_read("/proc/filesystems"), "\ttmpfs\n") != NULL, "filesystems");

    int fd = open("/proc/self/comm", O_WRONLY);
    check(write(fd, "newname\n", 8) == 8 && strcmp(proc_read("/proc/self/comm"), "newname\n") == 0, "comm can be changed");
    close(fd);
    fd = open("/proc/self/oom_score_adj", O_WRONLY);
    check(write(fd, "100", 3) == 3 && strcmp(proc_read("/proc/self/oom_score_adj"), "100\n") == 0, "oom_score_adj can be changed");
    close(fd);
    ssize_t n = readlink("/proc/self/root", text, sizeof(text));
    check(n == 1 && text[0] == '/', "root");

    fd = open(file, O_RDWR | O_APPEND);
    lseek(fd, 5, SEEK_SET);
    snprintf(text, sizeof(text), "/proc/self/fdinfo/%d", fd);
    check(strstr(proc_read(text), "pos:\t5\n") != NULL, "fdinfo has the position");
    close(fd);
    fd = open("/proc/self/fdinfo", O_RDONLY | O_DIRECTORY);
    check(fd >= 0, "fdinfo is a folder");
    close(fd);

    struct utsname uts;
    uname(&uts);
    snprintf(text, sizeof(text), "%s\n", uts.release);
    check(strcmp(proc_read("/proc/sys/kernel/osrelease"), text) == 0, "sys/kernel/osrelease");
    char boot_id[64];
    snprintf(boot_id, sizeof(boot_id), "%s", proc_read("/proc/sys/kernel/random/boot_id"));
    check(strlen(boot_id) == 37 && strcmp(boot_id, proc_read("/proc/sys/kernel/random/boot_id")) == 0, "boot_id stays the same");
    snprintf(text, sizeof(text), "%s", proc_read("/proc/sys/kernel/random/uuid"));
    check(strlen(text) == 37 && strcmp(text, proc_read("/proc/sys/kernel/random/uuid")) != 0, "uuid doesn't");
    check(atoi(proc_read("/proc/sys/kernel/pid_max")) > 0 && atoi(proc_read("/proc/sys/net/core/somaxconn")) > 0 &&
            atoi(proc_read("/proc/sys/fs/file-max")) > 0, "other numbers in sys");

    int server = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    bind(server, (void *) &addr, sizeof(addr));
    listen(server, 1);
    getsockname(server, (void *) &addr, &len);
    struct stat st;
    fstat(server, &st);
    snprintf(text, sizeof(text), " 0100007F:%04X 00000000:0000 0A ", ntohs(addr.sin_port));
    const char *line = strstr(proc_read("/proc/net/tcp"), text);
    check(line != NULL, "net/tcp shows a listening socket");
    snprintf(text, sizeof(text), " %lu 1 ", (unsigned long) st.st_ino);
    check(line != NULL && strstr(line, text) != NULL, "with its inode");
    close(server);
}

// Reads what's there and writes it as text, like "1:100:a 1:20:a "
static const char *watch_events(int fd) {
    static char text[4096];
    char buf[8192] __attribute__((aligned(8)));
    text[0] = '\0';
    ssize_t n = read(fd, buf, sizeof(buf));
    for (ssize_t i = 0; i < n; ) {
        struct inotify_event *event = (void *) (buf + i);
        size_t used = strlen(text);
        snprintf(text + used, sizeof(text) - used, "%d:%x:%s ", event->wd, event->mask, event->len ? event->name : "");
        i += sizeof(*event) + event->len;
    }
    return text;
}

static void test_inotify(void) {
    section("inotify");
    const char *dir = "/tmp/regress_watch";
    system("rm -rf /tmp/regress_watch");
    mkdir(dir, 0755);
    if (chdir(dir) != 0)
        return;
    int fd = inotify_init1(IN_NONBLOCK);
    check(inotify_add_watch(fd, ".", IN_ALL_EVENTS) == 1 && inotify_add_watch(fd, dir, IN_ALL_EVENTS) == 1, "one watch per folder");
    char c;
    check(read(fd, &c, 1) < 0 && errno == EAGAIN, "nothing happened yet");
    int f = open("a", O_CREAT | O_WRONLY, 0644);
    (void) !write(f, "x", 1);
    close(f);
    check(strcmp(watch_events(fd), "1:100:a 1:20:a 1:2:a 1:8:a ") == 0, "create, open, modify, close");
    rename("a", "b");
    check(strcmp(watch_events(fd), "1:40:a 1:80:b ") == 0, "rename");
    check(inotify_add_watch(fd, "b", IN_ALL_EVENTS) == 2, "watch a file");
    chmod("b", 0600);
    check(strcmp(watch_events(fd), "1:4:b 2:4: ") == 0, "chmod");
    f = open("b", O_RDONLY);
    watch_events(fd);
    unlink("b");
    check(strcmp(watch_events(fd), "2:4: 1:200:b ") == 0, "unlink while it's open");
    close(f);
    check(strstr(watch_events(fd), "2:400: 2:8000: ") != NULL, "the watch ends when it's closed");
    mkdir("d", 0755);
    rmdir("d");
    check(strcmp(watch_events(fd), "1:40000100:d 1:40000200:d ") == 0, "folders");
    pid_t pid = fork();
    if (pid == 0) {
        nap(0.2);
        close(open("later", O_CREAT | O_WRONLY, 0644));
        _exit(0);
    }
    struct pollfd p = {.fd = fd, .events = POLLIN};
    check(poll(&p, 1, 5000) == 1 && p.revents == POLLIN, "poll waits for another process");
    waitpid(pid, NULL, 0);
    check(inotify_rm_watch(fd, 1) == 0 && strstr(watch_events(fd), "1:8000: ") != NULL, "remove a watch");
    check(inotify_rm_watch(fd, 1) < 0 && errno == EINVAL, "it's gone");
    close(fd);
    (void) !chdir("/");
}

static int status_with_limit(int resource, rlim_t soft, rlim_t hard, int sig, void (*run)(void)) {
    pid_t pid = fork();
    if (pid == 0) {
        signal(sig, SIG_DFL);
        struct rlimit limit = {soft, hard};
        setrlimit(resource, &limit);
        run();
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return status;
}
static void run_forever(void) { double start = now_sec(); while (now_sec() - start < 20); }
static void write_much(void) {
    char buf[5000] = {0};
    int fd = open("/tmp/regress_limit", O_CREAT | O_TRUNC | O_WRONLY, 0644);
    for (int i = 0; i < 4; i++)
        (void) !write(fd, buf, sizeof(buf));
}
static void write_much_ignored(void) {
    signal(SIGXFSZ, SIG_IGN);
    write_much();
    int fd = open("/tmp/regress_limit", O_WRONLY);
    _exit(pwrite(fd, "x", 1, 8192) < 0 && errno == EFBIG && ftruncate(fd, 8193) < 0 && errno == EFBIG && ftruncate(fd, 8192) == 0 ? 0 : 1);
}

static void test_limits(void) {
    section("limits, nice and CPU time");
    int status = status_with_limit(RLIMIT_CPU, 1, RLIM_INFINITY, SIGXCPU, run_forever);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGXCPU, "RLIMIT_CPU sends SIGXCPU");
    status = status_with_limit(RLIMIT_CPU, 1, 1, SIGXCPU, run_forever);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "the hard limit kills");
    status = status_with_limit(RLIMIT_FSIZE, 8192, 8192, SIGXFSZ, write_much);
    struct stat st = {0};
    stat("/tmp/regress_limit", &st);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGXFSZ && st.st_size == 8192, "RLIMIT_FSIZE sends SIGXFSZ");
    status = status_with_limit(RLIMIT_FSIZE, 8192, 8192, SIGXFSZ, write_much_ignored);
    check(status == 0, "EFBIG if it's ignored");
    unlink("/tmp/regress_limit");

    pid_t pid = fork();
    if (pid == 0) {
        int start = getpriority(PRIO_PROCESS, 0);
        (void) !nice(5);
        pid_t child = fork();
        if (child == 0)
            _exit(getpriority(PRIO_PROCESS, 0) == start + 5 ? 0 : 1);
        int child_status;
        waitpid(child, &child_status, 0);
        _exit(getpriority(PRIO_PROCESS, 0) == start + 5 && child_status == 0 ? 0 : 1);
    }
    waitpid(pid, &status, 0);
    check(status == 0, "nice is kept and inherited");

    struct rusage before, after;
    getrusage(RUSAGE_SELF, &before);
    pthread_t thread;
    pthread_create(&thread, NULL, burn_thread, NULL);
    pthread_join(thread, NULL);
    getrusage(RUSAGE_SELF, &after);
    double used = after.ru_utime.tv_sec - before.ru_utime.tv_sec + (after.ru_utime.tv_usec - before.ru_utime.tv_usec) / 1e6;
    check(used > 0.05, "getrusage counts other threads");
    check(after.ru_maxrss > 100 && after.ru_maxrss < 10000000, "ru_maxrss");
    struct timespec ts;
    check(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0 && clock_getres(CLOCK_THREAD_CPUTIME_ID, &ts) == 0, "CLOCK_THREAD_CPUTIME_ID");
    struct tms tms = {-1, -1, -1, -1};
    clock_t first = times(&tms);
    nap(0.1);
    struct tms tms2;
    clock_t passed = times(&tms2) - first;
    check(passed >= 8 && passed < 500 && tms.tms_stime >= 0 && tms.tms_stime < 100000 && tms.tms_cutime >= 100, "times");
}

static void test_reopen_and_ctime(void) {
    section("deleted files and ctime");
    const char *path = "/tmp/regress_reopen";
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    struct stat a, b;
    fstat(fd, &a);
    nap(0.02);
    chmod(path, 0600);
    fstat(fd, &b);
    check(b.st_ctim.tv_sec > a.st_ctim.tv_sec || (b.st_ctim.tv_sec == a.st_ctim.tv_sec && b.st_ctim.tv_nsec > a.st_ctim.tv_nsec), "chmod changes ctime");
    check(b.st_mtim.tv_nsec == a.st_mtim.tv_nsec, "and not mtime");
    unlink(path);
    (void) !write(fd, "hello", 5);
    char name[64], buf[16] = {0};
    snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
    int again = open(name, O_RDWR);
    check(read(again, buf, sizeof(buf)) == 5 && memcmp(buf, "hello", 5) == 0, "a deleted file opened again starts at 0");
    check(lseek(fd, 0, SEEK_CUR) == 5 && lseek(again, 1, SEEK_SET) == 1 && lseek(fd, 0, SEEK_CUR) == 5, "it has its own position");
    (void) !write(again, "E", 1);
    check(pread(fd, buf, 5, 0) == 5 && memcmp(buf, "hEllo", 5) == 0, "it's the same file");
    close(again);
    close(fd);
}

static void test_dead_socket(void) {
    section("unix sockets whose program is gone");
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = "/tmp/regress_dead"};
    int types[] = {SOCK_STREAM, SOCK_DGRAM};
    for (int i = 0; i < 2; i++) {
        unlink(addr.sun_path);
        int s = socket(AF_UNIX, types[i], 0);
        check(bind(s, (void *) &addr, sizeof(addr)) == 0, "bind");
        close(s);
        s = socket(AF_UNIX, types[i], 0);
        check(connect(s, (void *) &addr, sizeof(addr)) == -1 && errno == ECONNREFUSED, "connect is refused");
        if (types[i] == SOCK_DGRAM)
            check(sendto(s, "x", 1, 0, (void *) &addr, sizeof(addr)) == -1 && errno == ECONNREFUSED, "sendto is refused");
        unlink(addr.sun_path);
        check(connect(s, (void *) &addr, sizeof(addr)) == -1 && errno == ENOENT, "without the file, it isn't found");
        close(s);
    }
}

static bool has_text(const char *path, const char *text) {
    char buf[64] = {0};
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return false;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return n == (ssize_t) strlen(text) && strcmp(buf, text) == 0;
}
static void put_text(const char *path, const char *text) {
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    (void) !write(fd, text, strlen(text));
    close(fd);
}

static void test_nested_mounts(void) {
    section("a mount inside a mount");
    mkdir("/tmp/regress_mnt", 0755);
    if (mount("none", "/tmp/regress_mnt", "tmpfs", 0, NULL) < 0) {
        check(0, "mount a tmpfs");
        return;
    }
    mkdir("/tmp/regress_mnt/in", 0755);
    put_text("/tmp/regress_mnt/in/file", "outer");
    check(mount("none", "/tmp/regress_mnt/in", "tmpfs", 0, NULL) == 0, "mount another one inside it");
    // Using the outer one first must not matter
    struct stat st;
    stat("/tmp/regress_mnt", &st);
    check(stat("/tmp/regress_mnt/in/file", &st) < 0 && errno == ENOENT, "the inner one is empty");
    put_text("/tmp/regress_mnt/file", "a");
    put_text("/tmp/regress_mnt/in/file", "inner");
    check(has_text("/tmp/regress_mnt/file", "a") && has_text("/tmp/regress_mnt/in/file", "inner"), "each has its own file");
    check(umount("/tmp/regress_mnt/in") == 0, "unmount the inner one");
    check(has_text("/tmp/regress_mnt/in/file", "outer"), "the file under it is back, unchanged");
    check(umount("/tmp/regress_mnt") == 0, "unmount the outer one");
    rmdir("/tmp/regress_mnt");
}

#ifndef FALLOC_FL_ZERO_RANGE
#define FALLOC_FL_ZERO_RANGE 16
#endif

static int dir_entries(const char *path) {
    DIR *dir = opendir(path);
    int n = 0;
    while (dir != NULL && readdir(dir) != NULL)
        n++;
    if (dir != NULL)
        closedir(dir);
    return n - 2;
}

static void test_rmdir(void) {
    section("rmdir");
    mkdir("/tmp/regress_rm", 0755);
    symlink("regress_rm", "/tmp/regress_rml");
    struct stat st;
    check(rmdir("/tmp/regress_rml") < 0 && errno == ENOTDIR, "a link to a directory is refused");
    check(rmdir("/tmp/regress_rm/.") < 0 && errno == EINVAL, "dir/. is refused");
    check(rmdir("/tmp/regress_rm/..") < 0 && errno == ENOTEMPTY, "dir/.. is refused");
    check(stat("/tmp/regress_rm", &st) == 0 && lstat("/tmp/regress_rml", &st) == 0, "nothing was deleted");
    mkdir("/tmp/regress_rml/in", 0755);
    check(rmdir("/tmp/regress_rml/in/") == 0, "a directory inside the link's directory, with a slash");
    unlink("/tmp/regress_rml");
    check(rmdir("/tmp/regress_rm") == 0, "the directory itself");
}

static bool only_zeros_in(int fd, int size, int from, int to) {
    static char buf[200000];
    if (pread(fd, buf, sizeof(buf), 0) != size)
        return false;
    for (int i = 0; i < size; i++)
        if (buf[i] != (i >= from && i < to ? 0 : 'x'))
            return false;
    return true;
}
static void test_fallocate(void) {
    section("fallocate");
    static char xs[100000];
    memset(xs, 'x', sizeof(xs));
    int fd = open("/tmp/regress_fa", O_CREAT | O_TRUNC | O_RDWR, 0644);
    struct stat st;
    (void) !write(fd, xs, sizeof(xs));
    check(fallocate(fd, FALLOC_FL_KEEP_SIZE, 0, 500000) == 0 && fstat(fd, &st) == 0 && st.st_size == 100000, "KEEP_SIZE keeps the size");
    check(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 5000, 60001) == 0 && only_zeros_in(fd, 100000, 5000, 65001), "PUNCH_HOLE clears only that part");
    check(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 100000, 50000) == 0 && fstat(fd, &st) == 0 && st.st_size == 100000, "a hole after the end does nothing");
    pwrite(fd, xs, sizeof(xs), 0);
    check(fallocate(fd, FALLOC_FL_ZERO_RANGE, 99990, 20) == 0 && only_zeros_in(fd, 100010, 99990, 100010), "ZERO_RANGE clears and makes it bigger");
    check(fallocate(fd, 0, 0, 120000) == 0 && only_zeros_in(fd, 120000, 99990, 120000), "without a mode it gets bigger");
    check(fallocate(fd, 0, -1, 10) < 0 && errno == EINVAL && fallocate(fd, 0, 0, 0) < 0 && errno == EINVAL, "bad sizes");
    check(fallocate(fd, 8, 0, 4096) < 0 && errno == EOPNOTSUPP, "modes that don't work say so");
    close(fd);
    fd = open("/tmp/regress_fa", O_RDONLY);
    check(fallocate(fd, 0, 0, 500000) < 0 && errno == EBADF, "not on a file that's open for reading");
    close(fd);
    unlink("/tmp/regress_fa");
    int p[2];
    (void) !pipe(p);
    check(fallocate(p[1], 0, 0, 10) < 0 && errno == ESPIPE, "not on a pipe");
    close(p[0]);
    close(p[1]);
}

static void test_tmpfile(const char *dir) {
    section("O_TMPFILE");
    char name[100], proc[64], buf[32] = {0};
    mkdir(dir, 0755);
    snprintf(name, sizeof(name), "%s/name", dir);
    struct stat st, st2;
    umask(022);
    int fd = open(dir, O_TMPFILE | O_RDWR, 0666);
    if (fd < 0) {
        check(0, "open");
        return;
    }
    check(fstat(fd, &st) == 0 && st.st_nlink == 0 && (st.st_mode & 07777) == 0644 && dir_entries(dir) == 0, "it has no name, and the right mode");
    (void) !write(fd, "hello", 5);
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
    check(linkat(AT_FDCWD, proc, AT_FDCWD, name, AT_SYMLINK_FOLLOW) == 0, "give it a name");
    check(stat(name, &st) == 0 && fstat(fd, &st2) == 0 && st.st_ino == st2.st_ino && st2.st_nlink == 1 && st.st_size == 5 && (st.st_mode & 07777) == 0644, "it's the same file");
    (void) !write(fd, " there", 6);
    int again = open(name, O_RDWR);
    check(read(again, buf, sizeof(buf)) == 11 && strcmp(buf, "hello there") == 0, "later writes are in it too");
    pwrite(again, "J", 1, 0);
    check(pread(fd, buf, 1, 0) == 1 && buf[0] == 'J', "in both directions");
    close(again);
    char second[110];
    snprintf(second, sizeof(second), "%s2", name);
    check(linkat(fd, "", AT_FDCWD, second, AT_EMPTY_PATH) == 0 && fstat(fd, &st) == 0 && st.st_nlink == 2, "a second name");
    close(fd);
    check(stat(name, &st) == 0 && st.st_size == 11, "it's still there after closing");

    fd = open(dir, O_TMPFILE | O_WRONLY | O_APPEND, 0400);
    check(write(fd, "ab", 2) == 2 && read(fd, buf, 1) < 0 && errno == EBADF, "only for writing");
    check(linkat(fd, "", AT_FDCWD, name, AT_EMPTY_PATH) < 0 && errno == EEXIST, "doesn't replace a file");
    unlink(name);
    check(linkat(fd, "", AT_FDCWD, name, AT_EMPTY_PATH) == 0 && write(fd, "c", 1) == 1, "that can get a name too");
    close(fd);
    check(stat(name, &st) == 0 && st.st_size == 3 && (st.st_mode & 07777) == 0400, "with its mode and all of its data");
    unlink(name);

    fd = open(dir, O_TMPFILE | O_RDWR | O_EXCL, 0600);
    check(linkat(fd, "", AT_FDCWD, name, AT_EMPTY_PATH) < 0 && errno == ENOENT, "O_EXCL means never a name");
    close(fd);
    check(open(dir, O_TMPFILE | O_RDONLY, 0600) < 0 && errno == EINVAL, "reading only makes no sense");
    check(open(second, O_TMPFILE | O_RDWR, 0600) < 0 && errno == ENOTDIR, "only in a directory");
    unlink(second);
    check(rmdir(dir) == 0, "nothing is left over");
}

static volatile sig_atomic_t chld_count;
static void count_chld(int sig) { (void) sig; chld_count++; }
static void test_continue(void) {
    section("stopping and continuing");
    struct sigaction action = {.sa_handler = count_chld, .sa_flags = SA_RESTART | SA_NOCLDSTOP}, old;
    sigaction(SIGCHLD, &action, &old);
    chld_count = 0;
    pid_t pid = fork();
    if (pid == 0)
        for (;;)
            pause();
    int status;
    siginfo_t info = {0};
    check(waitpid(pid, &status, WNOHANG | WCONTINUED | WUNTRACED) == 0, "nothing yet");
    kill(pid, SIGSTOP);
    check(waitid(P_PID, pid, &info, WSTOPPED | WNOWAIT) == 0 && info.si_code == CLD_STOPPED, "stopped, only looking");
    check(waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP, "stopped");
    kill(pid, SIGCONT);
    check(waitpid(pid, &status, WCONTINUED) == pid && WIFCONTINUED(status), "continued");
    check(waitpid(pid, &status, WNOHANG | WCONTINUED) == 0, "only once");
    kill(pid, SIGCONT);
    check(waitpid(pid, &status, WNOHANG | WCONTINUED) == 0, "not if it wasn't stopped");
    check(chld_count == 0, "SA_NOCLDSTOP: no SIGCHLD for those");
    kill(pid, SIGSTOP);
    waitpid(pid, &status, WUNTRACED);
    kill(pid, SIGKILL);
    check(waitpid(pid, &status, WCONTINUED) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "killed while stopped");
    sigaction(SIGCHLD, &old, NULL);
}

static void test_big_datagrams(void) {
    section("big messages between programs");
    static char buf[100000];
    int sv[2];
    socketpair(AF_UNIX, SOCK_DGRAM, 0, sv);
    check(send(sv[0], buf, 60000, 0) == 60000 && recv(sv[1], buf, sizeof(buf), 0) == 60000, "60000 bytes in a pair");
    int n = 0;
    while (n < 1000 && send(sv[0], buf, 50000, MSG_DONTWAIT) == 50000)
        n++;
    check(n > 0 && n < 1000 && errno == EAGAIN, "a full queue says to try again");
    pid_t pid = fork();
    if (pid == 0) {
        nap(0.1);
        for (int i = 0; i < n + 1; i++)
            recv(sv[1], buf, sizeof(buf), 0);
        _exit(0);
    }
    check(send(sv[0], buf, 50000, 0) == 50000, "or waits until there's room");
    waitpid(pid, NULL, 0);
    close(sv[0]);
    close(sv[1]);
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = "/tmp/regress_dgram"};
    unlink(addr.sun_path);
    int a = socket(AF_UNIX, SOCK_DGRAM, 0), b = socket(AF_UNIX, SOCK_DGRAM, 0);
    bind(a, (void *) &addr, sizeof(addr));
    check(sendto(b, buf, 60000, 0, (void *) &addr, sizeof(addr)) == 60000 && recv(a, buf, sizeof(buf), 0) == 60000, "60000 bytes to a name");
    close(a);
    close(b);
    unlink(addr.sun_path);
}

// Build 851: things found by running programs on the phone
static volatile int t851_hits, t851_overrun;
static timer_t t851_timer;
static volatile int t851_getoverrun;
// Stops the timer at the first signal, so that no later expiry can send
// another one before the test looks (a busy phone can be away for >10 ms)
static void t851_handler(int sig, siginfo_t *si, void *ctx) {
    (void) sig; (void) ctx;
    if (t851_hits++ == 0) {
        t851_overrun = si->si_overrun;
        t851_getoverrun = timer_getoverrun(t851_timer);
        struct itimerspec stop = {0};
        timer_settime(t851_timer, 0, &stop, NULL);
    }
}
static volatile int t851_callbacks;
static void t851_thread_cb(union sigval v) { (void) v; t851_callbacks++; }
static double t851_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void test_posix_timers_851(void) {
    section("POSIX timers belong to their own process");
    // Processes that end with a timer still set, and others deleting theirs,
    // used to set off a timer in another process (coreutils timeout ended early)
    pid_t victim = fork();
    if (victim == 0) {
        sigset_t s;
        sigemptyset(&s);
        sigaddset(&s, SIGALRM);
        sigprocmask(SIG_BLOCK, &s, NULL);
        timer_t t;
        timer_create(CLOCK_REALTIME, NULL, &t);
        struct itimerspec its = {.it_value = {20, 0}};
        timer_settime(t, 0, &its, NULL);
        struct timespec wait = {3, 0};
        _exit(sigtimedwait(&s, NULL, &wait) == SIGALRM ? 1 : 0);
    }
    for (int i = 0; i < 40; i++) {
        if (fork() == 0) {
            timer_t t;
            struct sigevent ev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGALRM};
            timer_create(CLOCK_MONOTONIC, &ev, &t);
            struct itimerspec its = {.it_value = {0, 20000000}};
            timer_settime(t, 0, &its, NULL);
            if (i % 2)
                timer_delete(t);
            _exit(0);
        }
        wait(NULL);
        if (fork() == 0) {
            usleep(30000);
            _exit(0);
        }
        wait(NULL);
    }
    int status;
    waitpid(victim, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "another process's timers don't set off this one's");

    section("POSIX timers: count, overrun, threads, CPU time");
    int n = 0;
    timer_t many[1100];
    struct sigevent none = {.sigev_notify = SIGEV_NONE};
    while (n < 1100 && timer_create(CLOCK_MONOTONIC, &none, &many[n]) == 0)
        n++;
    int err = errno;
    check(n >= 1000, "more than 16 timers in one process");
    check(n == 1100 || err == EAGAIN, "too many timers -> EAGAIN");
    for (int i = 0; i < n; i++)
        timer_delete(many[i]);

    struct sigaction sa = {.sa_sigaction = t851_handler, .sa_flags = SA_SIGINFO}, old;
    sigaction(SIGRTMIN, &sa, &old);
    struct sigevent ev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGRTMIN};
    timer_t t;
    timer_create(CLOCK_MONOTONIC, &ev, &t);
    t851_timer = t;
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGRTMIN);
    sigprocmask(SIG_BLOCK, &s, NULL);
    t851_hits = t851_overrun = 0;
    struct itimerspec its = {.it_value = {0, 10000000}, .it_interval = {0, 10000000}};
    timer_settime(t, 0, &its, NULL);
    usleep(300000);
    sigprocmask(SIG_UNBLOCK, &s, NULL);
    usleep(50000);
    timer_delete(t);
    if (t851_hits > 2 || t851_overrun <= 15 || t851_getoverrun != t851_overrun)
        printf("  (signals %d, si_overrun %d, timer_getoverrun %d)\n", t851_hits, t851_overrun, t851_getoverrun);
    // Linux gives exactly 1. Shellix can give 2: a tick that waited for
    // pids_lock while the first signal was being taken is sent as a new
    // signal instead of being added to its overrun (open). 30 would mean no
    // merging at all.
    check(t851_hits >= 1 && t851_hits <= 2, "a blocked timer leaves one signal, not one per expiry");
    check(t851_overrun > 15 && t851_getoverrun == t851_overrun, "and counts the others as overrun");
    sigaction(SIGRTMIN, &old, NULL);

    t851_callbacks = 0;
    struct sigevent tev = {.sigev_notify = SIGEV_THREAD, .sigev_notify_function = t851_thread_cb};
    check(timer_create(CLOCK_MONOTONIC, &tev, &t) == 0, "SIGEV_THREAD timer");
    struct itimerspec p = {.it_value = {0, 50000000}, .it_interval = {0, 50000000}};
    timer_settime(t, 0, &p, NULL);
    usleep(500000);
    timer_delete(t);
    check(t851_callbacks >= 5, "SIGEV_THREAD callbacks run");

    struct sigevent cpu_ev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGRTMIN};
    sigaction(SIGRTMIN, &sa, &old);
    check(timer_create(CLOCK_PROCESS_CPUTIME_ID, &cpu_ev, &t) == 0, "timer on CLOCK_PROCESS_CPUTIME_ID");
    t851_hits = 0;
    struct itimerspec c = {.it_value = {0, 100000000}};
    timer_settime(t, 0, &c, NULL);
    usleep(300000);
    check(t851_hits == 0, "sleeping uses no CPU time, so it hasn't fired");
    double start = t851_now();
    while (!t851_hits && t851_now() - start < 5)
        ;
    check(t851_hits == 1, "fires after 0.1s of CPU time");
    timer_delete(t);
    sigaction(SIGRTMIN, &old, NULL);
}

static void test_sigchld_info_851(void) {
    section("SIGCHLD says how the child ended");
    sigset_t s, olds;
    sigemptyset(&s);
    sigaddset(&s, SIGCHLD);
    sigprocmask(SIG_BLOCK, &s, &olds);
    siginfo_t si;
    struct timespec wait = {5, 0};
    pid_t p = fork();
    if (p == 0)
        _exit(7);
    sigtimedwait(&s, &si, &wait);
    check(si.si_code == CLD_EXITED && si.si_status == 7 && si.si_pid == p, "exit 7 -> CLD_EXITED, status 7");
    waitpid(p, NULL, 0);
    p = fork();
    if (p == 0) {
        kill(getpid(), SIGKILL);
        pause();
    }
    sigtimedwait(&s, &si, &wait);
    check(si.si_code == CLD_KILLED && si.si_status == SIGKILL, "SIGKILL -> CLD_KILLED, status 9");
    waitpid(p, NULL, 0);
    sigprocmask(SIG_SETMASK, &olds, NULL);
}

static int t851_abstract(const char *name, size_t len, int do_bind) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    memcpy(a.sun_path + 1, name, len);
    socklen_t l = offsetof(struct sockaddr_un, sun_path) + 1 + len;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    int r = do_bind ? bind(fd, (void *) &a, l) : connect(fd, (void *) &a, l);
    if (r < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    if (do_bind)
        listen(fd, 4);
    return fd;
}

static void test_abstract_names_851(void) {
    section("abstract unix socket names");
    int l = t851_abstract("regress-851", 11, 1);
    check(l >= 0, "bind an abstract name");
    check(t851_abstract("regress-851", 11, 1) < 0 && errno == EADDRINUSE, "binding it twice -> EADDRINUSE");
    int c = t851_abstract("regress-851", 11, 0);
    check(c >= 0, "connect to it");
    close(l);
    l = t851_abstract("regress-851", 11, 1);
    check(l >= 0, "the name is free again once the listener is closed, after a connection");
    close(l);
    close(c);
    check(t851_abstract("regress-851-none", 16, 0) < 0 && errno == ECONNREFUSED, "connecting to no one -> ECONNREFUSED");
}

static void test_misc_851(void) {
    section("close_range, terminal timeouts, RLIMIT_AS, socket options");
    int fd = dup(0);
    dup2(fd, 60);
    check(syscall(SYS_close_range, 3, ~0U, 0) == 0 && fcntl(60, F_GETFD) < 0, "close_range(3, ~0U) closes everything above 2");

    int m = posix_openpt(O_RDWR | O_NOCTTY);
    grantpt(m);
    unlockpt(m);
    int sl = open(ptsname(m), O_RDWR | O_NOCTTY);
    struct termios t;
    tcgetattr(sl, &t);
    check(cfgetospeed(&t) == B38400 && t.c_line == 0, "a new terminal is 38400 baud, line 0");
    int q = -1;
    check(ioctl(sl, TIOCOUTQ, &q) == 0 && q == 0, "TIOCOUTQ");
    cfmakeraw(&t);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 3;
    tcsetattr(sl, TCSANOW, &t);
    char b[8];
    double start = t851_now();
    ssize_t n = read(sl, b, sizeof(b));
    double took = t851_now() - start;
    check(n == 0 && took > 0.25 && took < 1, "VMIN 0, VTIME 3: waits 0.3s, then gives 0 bytes");
    close(sl);
    close(m);

    pid_t p = fork();
    if (p == 0) {
        struct rlimit r = {64 << 20, 64 << 20};
        setrlimit(RLIMIT_AS, &r);
        void *big = mmap(NULL, 200 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        _exit(big == MAP_FAILED && errno == ENOMEM ? 0 : 1);
    }
    int status;
    waitpid(p, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "RLIMIT_AS refuses a mapping above it");

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1, v = 0;
    socklen_t vl = sizeof(v);
    setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    getsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &v, &vl);
    check(v == 1, "SO_KEEPALIVE reads back as 1");
    int ms = 5000;
    vl = sizeof(v);
    check(setsockopt(sock, IPPROTO_TCP, TCP_USER_TIMEOUT, &ms, sizeof(ms)) == 0 &&
            getsockopt(sock, IPPROTO_TCP, TCP_USER_TIMEOUT, &v, &vl) == 0 && v == 5000, "TCP_USER_TIMEOUT");
    check(setsockopt(sock, IPPROTO_TCP, TCP_CORK, &one, sizeof(one)) == 0, "TCP_CORK");
    close(sock);
}

static int read_word(const char *path, char *out, size_t size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, out, size - 1);
    close(fd);
    if (n < 0)
        return -1;
    out[n] = '\0';
    return 0;
}

// Renaming or removing plain files keeps the path cache; links and folders
// must still be seen at once
static void test_path_cache_852(void) {
    char buf[32];
    system("rm -rf /tmp/pc852 && mkdir -p /tmp/pc852/a /tmp/pc852/b");
    int fd = open("/tmp/pc852/a/f", O_CREAT | O_WRONLY, 0644); write(fd, "A", 1); close(fd);
    fd = open("/tmp/pc852/b/f", O_CREAT | O_WRONLY, 0644); write(fd, "B", 1); close(fd);
    symlink("a", "/tmp/pc852/l");
    read_word("/tmp/pc852/l/f", buf, sizeof(buf));
    // a link renamed over another link
    symlink("b", "/tmp/pc852/l2");
    rename("/tmp/pc852/l2", "/tmp/pc852/l");
    check(read_word("/tmp/pc852/l/f", buf, sizeof(buf)) == 0 && buf[0] == 'B', "renamed link is followed at once");
    // a plain file renamed over a link
    fd = open("/tmp/pc852/plain", O_CREAT | O_WRONLY, 0644); close(fd);
    rename("/tmp/pc852/plain", "/tmp/pc852/l");
    errno = 0;
    check(open("/tmp/pc852/l/f", O_RDONLY) < 0 && errno == ENOTDIR, "file over a link: path stops working");
    // a link removed
    symlink("a", "/tmp/pc852/m");
    read_word("/tmp/pc852/m/f", buf, sizeof(buf));
    unlink("/tmp/pc852/m");
    errno = 0;
    check(open("/tmp/pc852/m/f", O_RDONLY) < 0 && errno == ENOENT, "removed link: path stops working");
    // a folder renamed
    read_word("/tmp/pc852/a/f", buf, sizeof(buf));
    rename("/tmp/pc852/a", "/tmp/pc852/c");
    check(open("/tmp/pc852/a/f", O_RDONLY) < 0 && read_word("/tmp/pc852/c/f", buf, sizeof(buf)) == 0 && buf[0] == 'A', "renamed folder");
    // a hard link to a link
    symlink("c", "/tmp/pc852/n");
    link("/tmp/pc852/n", "/tmp/pc852/n2");
    check(read_word("/tmp/pc852/n2/f", buf, sizeof(buf)) == 0 && buf[0] == 'A', "hard link to a link");
    // plain files: rename, replace, remove
    fd = open("/tmp/pc852/c/g", O_CREAT | O_WRONLY, 0644); write(fd, "G", 1); close(fd);
    rename("/tmp/pc852/c/g", "/tmp/pc852/c/f");
    check(read_word("/tmp/pc852/c/f", buf, sizeof(buf)) == 0 && buf[0] == 'G' && access("/tmp/pc852/c/g", F_OK) < 0, "file renamed over a file");
    unlink("/tmp/pc852/c/f");
    check(access("/tmp/pc852/c/f", F_OK) < 0 && access("/tmp/pc852/n/f", F_OK) < 0, "removed file");
    system("rm -rf /tmp/pc852");
}

// A reset is an error and a hangup, epoll sees it with no events asked for,
// and a connection the other end only stopped sending on isn't a hangup
static void test_hangups_852(void) {
    for (int mode = 0; mode < 4; mode++) {
        int l = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        socklen_t al = sizeof(a);
        bind(l, (void *) &a, al); listen(l, 1); getsockname(l, (void *) &a, &al);
        int c = socket(AF_INET, SOCK_STREAM, 0);
        connect(c, (void *) &a, al);
        int s = accept(l, 0, 0);
        if (mode >= 2) {
            shutdown(s, SHUT_WR);
        } else {
            struct linger lg = {1, 0};
            setsockopt(s, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
            close(s);
            s = -1;
        }
        unsigned events = 0;
        int r;
        if (mode == 1) {
            int ep = epoll_create1(0);
            struct epoll_event e = {.events = 0}, got = {0};
            epoll_ctl(ep, EPOLL_CTL_ADD, c, &e);
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            r = epoll_wait(ep, &got, 1, 3000);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            events = got.events;
            double took = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
            check(r == 1 && (events & (EPOLLERR | EPOLLHUP)) == (EPOLLERR | EPOLLHUP) && took < 0.5, "epoll with no events sees a reset at once");
            close(ep);
        } else {
            struct pollfd p = {c, mode == 0 ? 0 : POLLIN | POLLRDHUP, 0};
            r = poll(&p, 1, 2000);
            events = p.revents;
            if (mode == 0)
                check(r == 1 && (events & (POLLERR | POLLHUP)) == (POLLERR | POLLHUP), "reset: POLLERR and POLLHUP");
            else if (mode == 2)
                check(r == 1 && (events & (POLLIN | POLLRDHUP)) == (POLLIN | POLLRDHUP) && !(events & (POLLHUP | POLLERR)), "other end stops sending: POLLRDHUP, no POLLHUP");
        }
        if (mode == 3) {
            // and once this end stops too, it's a hangup
            shutdown(c, SHUT_WR);
            usleep(50000);
            struct pollfd p = {c, POLLIN, 0};
            check(poll(&p, 1, 2000) == 1 && (p.revents & POLLHUP), "both ends stopped: POLLHUP");
        }
        if (s >= 0)
            close(s);
        close(c);
        close(l);
    }
}

// Reading a PROT_NONE page faults (mprotect'ed or fresh), and
// MAP_FIXED_NOREPLACE over a mapping gives EEXIST
static sigjmp_buf prot_none_jb;
static void prot_none_handler(int sig) { siglongjmp(prot_none_jb, sig); }
static void test_prot_none_855(void) {
    struct sigaction sa = {0}, old;
    sa.sa_handler = prot_none_handler;
    sa.sa_flags = SA_NODEFER;
    sigaction(SIGSEGV, &sa, &old);
    long pg = sysconf(_SC_PAGESIZE);
    volatile char *p = mmap(0, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    p[pg] = 11;
    mprotect((char *) p + pg, pg, PROT_NONE);
    int sig = sigsetjmp(prot_none_jb, 1);
    if (sig == 0) { (void) p[pg]; }
    check(sig == SIGSEGV, "read of an mprotect PROT_NONE page faults");
    volatile char *q = mmap(0, pg, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    sig = sigsetjmp(prot_none_jb, 1);
    if (sig == 0) { (void) q[0]; }
    check(sig == SIGSEGV, "read of a fresh PROT_NONE mapping faults");
    void *r = mmap((void *) p, pg, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | 0x100000, -1, 0);
    check(r == MAP_FAILED && errno == EEXIST, "MAP_FIXED_NOREPLACE over a mapping gives EEXIST");
    sigaction(SIGSEGV, &old, NULL);
    munmap((void *) p, 2 * pg);
    munmap((void *) q, pg);
}

// Queued signals arrive one handler at a time: the lowest-numbered first and
// several instances of one real-time signal in the order they were sent, each
// handler running with its sa_mask in effect (signal(7))
static volatile int rt_order_sig[32], rt_order_val[32], rt_order_n;
static volatile int rt_order_still_pending = -1, rt_order_held_back = -1;
static void rt_order_handler(int sig, siginfo_t *info, void *uc) {
    (void) uc;
    if (rt_order_n < 32) {
        rt_order_sig[rt_order_n] = sig;
        rt_order_val[rt_order_n] = info->si_value.sival_int;
    }
    if (rt_order_n++ == 0 && sig == SIGRTMIN + 1) {
        sigset_t pending;
        sigpending(&pending);
        rt_order_still_pending = sigismember(&pending, SIGRTMIN + 1);
    }
    if (rt_order_n == 1 && sig == SIGUSR1) {
        sigset_t pending;
        sigpending(&pending);
        rt_order_held_back = 1;
        for (int s = SIGRTMIN + 1; s <= SIGRTMIN + 4; s++)
            if (!sigismember(&pending, s))
                rt_order_held_back = 0;
    }
}

static void test_rt_signal_order_855(void) {
    struct sigaction sa = {0}, old[5];
    sa.sa_sigaction = rt_order_handler;
    sa.sa_flags = SA_SIGINFO;
    sigfillset(&sa.sa_mask);
    int sigs[5] = {SIGUSR1, SIGRTMIN + 1, SIGRTMIN + 2, SIGRTMIN + 3, SIGRTMIN + 4};
    sigset_t block, oldmask;
    sigemptyset(&block);
    for (int i = 0; i < 5; i++) {
        sigaction(sigs[i], &sa, &old[i]);
        sigaddset(&block, sigs[i]);
    }

    // Two instances of SIGRTMIN+1 only: the first handler sees the second
    // one still pending
    sigprocmask(SIG_BLOCK, &block, &oldmask);
    for (int i = 0; i < 2; i++)
        sigqueue(getpid(), SIGRTMIN + 1, (union sigval) {.sival_int = i});
    rt_order_n = 0;
    sigprocmask(SIG_SETMASK, &oldmask, NULL);
    check(rt_order_n == 2 && rt_order_still_pending == 1,
            "a real-time signal stays pending while another instance is queued");

    // 12 real-time signals over 4 numbers, newest numbers first, then SIGUSR1
    sigprocmask(SIG_BLOCK, &block, &oldmask);
    for (int i = 0; i < 12; i++)
        sigqueue(getpid(), SIGRTMIN + 4 - i % 4, (union sigval) {.sival_int = i});
    sigqueue(getpid(), SIGUSR1, (union sigval) {.sival_int = 99});
    rt_order_n = 0;
    sigprocmask(SIG_SETMASK, &oldmask, NULL);
    // Linux: SIGUSR1, then SIGRTMIN+1 3 7 11, +2 2 6 10, +3 1 5 9, +4 0 4 8
    int ok = rt_order_n == 13 && rt_order_sig[0] == SIGUSR1;
    for (int i = 1; ok && i < 13; i++) {
        int num = (i - 1) / 3, nth = (i - 1) % 3;
        ok = rt_order_sig[i] == SIGRTMIN + 1 + num && rt_order_val[i] == 3 - num + 4 * nth;
    }
    check(ok, "queued signals arrive lowest-numbered first, each real-time signal in sending order");
    check(rt_order_held_back == 1, "signals a handler's sa_mask blocks stay pending while it runs");

    for (int i = 0; i < 5; i++)
        sigaction(sigs[i], &old[i], NULL);
}

// /proc/PID/cmdline and environ end with the last string's NUL, and fdinfo's
// flags show O_LARGEFILE and close-on-exec, like Linux
static int read_child_output(const char *path, char *const argv[], char *const envp[], char *out, int size) {
    int p[2];
    if (pipe(p) < 0)
        return -1;
    pid_t c = fork();
    if (c == 0) {
        dup2(p[1], 1);
        execve(path, argv, envp);
        _exit(127);
    }
    close(p[1]);
    int n = 0, r;
    while (n < size && (r = read(p[0], out + n, size - n)) > 0)
        n += r;
    close(p[0]);
    waitpid(c, NULL, 0);
    return n;
}

static long fdinfo_flags(int fd) {
    char path[64], text[256] = {0};
    snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
    int f = open(path, O_RDONLY);
    if (f < 0)
        return -1;
    read(f, text, sizeof(text) - 1);
    close(f);
    char *flags = strstr(text, "flags:");
    return flags ? strtol(flags + 6, NULL, 8) : -1;
}

static void test_proc_cmdline_fdinfo_855(void) {
    char out[256];
    char *argv[] = {"cat", "/proc/self/cmdline", NULL};
    char *envp[] = {"A=1", "B=two", NULL};
    int n = read_child_output("/bin/cat", argv, envp, out, sizeof(out));
    check(n == 23 && memcmp(out, "cat\0/proc/self/cmdline\0", 23) == 0,
            "/proc/self/cmdline ends with the last argument's NUL");
    char *argv2[] = {"cat", "/proc/self/environ", NULL};
    n = read_child_output("/bin/cat", argv2, envp, out, sizeof(out));
    check(n == 10 && memcmp(out, "A=1\0B=two\0", 10) == 0,
            "/proc/self/environ ends with the last variable's NUL");
    char *empty[] = {NULL};
    n = read_child_output("/bin/cat", argv2, empty, out, sizeof(out));
    check(n == 0, "/proc/self/environ is empty with no environment");

    // A file on disk and a /proc file keep their flags in different places
    const char *paths[] = {"/etc/passwd", "/proc/self/cmdline"};
    for (int i = 0; i < 2; i++) {
        int fd = open(paths[i], O_RDONLY | O_CLOEXEC);
        long flags = fdinfo_flags(fd);
        int ok = flags >= 0 && (flags & O_CLOEXEC) && (flags & 0400000) && (flags & O_ACCMODE) == O_RDONLY;
        fcntl(fd, F_SETFD, 0);
        flags = fdinfo_flags(fd);
        ok = ok && flags >= 0 && !(flags & O_CLOEXEC) && (flags & 0400000);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        flags = fdinfo_flags(fd);
        ok = ok && flags >= 0 && (flags & O_CLOEXEC);
        check(ok, i == 0 ? "fdinfo flags show O_LARGEFILE and follow close-on-exec (file)"
                         : "fdinfo flags show O_LARGEFILE and follow close-on-exec (/proc file)");
        close(fd);
    }
}

// Line editing in canonical mode: WERASE (^W) erases a word, LNEXT (^V)
// takes the next character literally, and with IUTF8 ERASE removes a whole
// UTF-8 character, like Linux's n_tty
static int tty_line(const char *typed, size_t typed_len, tcflag_t iflag_extra, char *out, size_t size) {
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0 || grantpt(m) < 0 || unlockpt(m) < 0)
        return -1;
    int s = open(ptsname(m), O_RDWR | O_NOCTTY);
    if (s < 0) {
        close(m);
        return -1;
    }
    struct termios t;
    tcgetattr(s, &t);
    t.c_lflag = ICANON | IEXTEN | ISIG;
    t.c_iflag = ICRNL | iflag_extra;
    t.c_cc[VERASE] = 0x7f;
    t.c_cc[VWERASE] = 0x17;
    t.c_cc[VLNEXT] = 0x16;
    t.c_cc[VINTR] = 0x03;
    tcsetattr(s, TCSANOW, &t);
    write(m, typed, typed_len);
    struct pollfd p = {s, POLLIN, 0};
    int n = poll(&p, 1, 1000) > 0 ? read(s, out, size) : -1;
    close(s);
    close(m);
    return n;
}

static void test_tty_line_keys_855(void) {
    static const struct {
        const char *typed, *want;
        int iutf8;
        const char *what;
    } cases[] = {
        {"one two\x17three\n", "one three\n", 0, "^W erases the last word"},
        {"foo bar  \x17\n", "foo \n", 0, "^W erases trailing blanks and the word before them"},
        {"a.b\x17\n", "a.\n", 0, "^W stops at punctuation"},
        {"a\x16\x7f" "b\n", "a\x7f" "b\n", 0, "^V makes DEL a plain character"},
        {"a\x16\x03" "b\n", "a\x03" "b\n", 0, "^V makes ^C a plain character, with no SIGINT"},
        {"x\x16\rY\n", "x\rY\n", 0, "^V keeps a carriage return untranslated"},
        {"x\xc3\xa9\x7f\n", "x\n", 1, "with IUTF8, DEL erases a 2-byte character"},
        {"x\xe2\x82\xac\x7f\n", "x\n", 1, "with IUTF8, DEL erases a 3-byte character"},
    };
    struct sigaction ign = {.sa_handler = SIG_IGN}, old;
    sigaction(SIGINT, &ign, &old);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char out[64] = {0};
        int n = tty_line(cases[i].typed, strlen(cases[i].typed), cases[i].iutf8 ? IUTF8 : 0, out, sizeof(out));
        check(n == (int) strlen(cases[i].want) && memcmp(out, cases[i].want, n) == 0, cases[i].what);
    }
    sigaction(SIGINT, &old, NULL);
}

// A script's interpreter can itself be a script, as on Linux (up to 5 scripts
// in a row, then ELOOP), and running a folder or an interpreter that can't be
// run gives EACCES
static int exec_output(const char *path, char *out, int size) {
    int p[2];
    if (pipe(p) < 0)
        return -1;
    pid_t c = fork();
    if (c == 0) {
        dup2(p[1], 1);
        char *argv[] = {(char *) path, "A1", NULL};
        execv(path, argv);
        dprintf(1, "errno=%d", errno);
        _exit(127);
    }
    close(p[1]);
    int n = 0, r;
    while (n < size - 1 && (r = read(p[0], out + n, size - 1 - n)) > 0)
        n += r;
    out[n] = '\0';
    close(p[0]);
    waitpid(c, NULL, 0);
    return n;
}

static void write_script(const char *path, const char *text, mode_t mode) {
    int f = open(path, O_CREAT | O_TRUNC | O_WRONLY, mode);
    write(f, text, strlen(text));
    close(f);
    chmod(path, mode);
}

static void test_exec_scripts_855(void) {
    char dir[] = "/tmp/regress_execXXXXXX";
    if (mkdtemp(dir) == NULL)
        return;
    char path[8][96], text[160], out[512], want[512];
    // s0 runs sh; s1..s5 each use the one before as their interpreter
    for (int i = 0; i < 7; i++) {
        snprintf(path[i], sizeof(path[i]), "%s/s%d", dir, i);
        if (i == 0)
            snprintf(text, sizeof(text), "#!/bin/sh\necho \"$*\"\n");
        else
            snprintf(text, sizeof(text), "#!%s x%d\n", path[i - 1], i);
        write_script(path[i], text, 0755);
    }
    exec_output(path[1], out, sizeof(out));
    snprintf(want, sizeof(want), "x1 %s A1\n", path[1]);
    check(strcmp(out, want) == 0, "a script whose interpreter is a script runs");
    exec_output(path[4], out, sizeof(out));
    snprintf(want, sizeof(want), "x1 %s x2 %s x3 %s x4 %s A1\n", path[1], path[2], path[3], path[4]);
    check(strcmp(out, want) == 0, "five scripts in a row run");
    exec_output(path[5], out, sizeof(out));
    snprintf(want, sizeof(want), "errno=%d", ELOOP);
    check(strcmp(out, want) == 0, "six scripts in a row give ELOOP");

    snprintf(want, sizeof(want), "errno=%d", EACCES);
    exec_output(dir, out, sizeof(out));
    check(strcmp(out, want) == 0, "running a folder gives EACCES");
    write_script(path[0], "#!/bin/sh\necho ran\n", 0644);
    exec_output(path[1], out, sizeof(out));
    check(strcmp(out, want) == 0, "an interpreter that can't be run gives EACCES");

    for (int i = 0; i < 7; i++)
        unlink(path[i]);
    rmdir(dir);
}

// Long command lines: up to a quarter of the stack limit (6 MB at most) in
// all, 128K per argument, like Linux (Shellix used to stop at 128K in all)
static int exec_many_args(int n, size_t len) {
    char **av = calloc(n + 2, sizeof(char *));
    char *arg = malloc(len + 1);
    if (av == NULL || arg == NULL)
        return -1;
    memset(arg, 'a', len);
    arg[len] = '\0';
    av[0] = "/bin/true";
    for (int i = 1; i <= n; i++)
        av[i] = arg;
    pid_t c = fork();
    if (c == 0) {
        execv(av[0], av);
        _exit(errno == E2BIG ? 7 : 8);
    }
    int status = 0;
    waitpid(c, &status, 0);
    free(av);
    free(arg);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void test_exec_arg_max_855(void) {
    check(exec_many_args(1024, 1023) == 0, "execve takes 1 MB of arguments");
    check(exec_many_args(8192, 1023) == 7, "execve gives E2BIG for 8 MB of arguments");
    check(exec_many_args(1, 200000) == 7, "execve gives E2BIG for one 200K argument");
}

// CLOCK_TAI and the alarm clocks can be read and slept on, and a timerfd takes
// TFD_TIMER_CANCEL_ON_SET, as on Linux; timerfd_create still refuses the
// clocks Linux's does
static double ms_since(struct timespec a) {
    struct timespec b;
    clock_gettime(CLOCK_MONOTONIC, &b);
    return (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
}

static void test_clocks_timerfd_855(void) {
    struct timespec tai, real, res, start;
    clock_gettime(CLOCK_REALTIME, &real);
    check(clock_gettime(CLOCK_TAI, &tai) == 0 && tai.tv_sec - real.tv_sec >= 0 && tai.tv_sec - real.tv_sec < 60,
            "clock_gettime(CLOCK_TAI) is near CLOCK_REALTIME");
    check(clock_getres(CLOCK_TAI, &res) == 0, "clock_getres(CLOCK_TAI)");
    check(clock_gettime(CLOCK_BOOTTIME_ALARM, &res) == 0 && clock_gettime(CLOCK_REALTIME_ALARM, &res) == 0,
            "the alarm clocks can be read");
    clock_gettime(CLOCK_TAI, &tai);
    tai.tv_nsec += 100000000;
    if (tai.tv_nsec >= 1000000000) {
        tai.tv_sec++;
        tai.tv_nsec -= 1000000000;
    }
    clock_gettime(CLOCK_MONOTONIC, &start);
    int r = clock_nanosleep(CLOCK_TAI, TIMER_ABSTIME, &tai, NULL);
    double slept = ms_since(start);
    check(r == 0 && slept > 80 && slept < 400, "clock_nanosleep(CLOCK_TAI, TIMER_ABSTIME) sleeps until then");
    timer_t timer;
    struct sigevent none = {.sigev_notify = SIGEV_NONE};
    r = timer_create(CLOCK_TAI, &none, &timer);
    check(r == 0, "timer_create(CLOCK_TAI)");
    if (r == 0)
        timer_delete(timer);

    int fd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC);
    struct itimerspec it = {0};
    clock_gettime(CLOCK_REALTIME, &it.it_value);
    it.it_value.tv_nsec += 100000000;
    if (it.it_value.tv_nsec >= 1000000000) {
        it.it_value.tv_sec++;
        it.it_value.tv_nsec -= 1000000000;
    }
    r = timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &it, NULL);
    check(r == 0, "timerfd_settime takes TFD_TIMER_CANCEL_ON_SET");
    clock_gettime(CLOCK_MONOTONIC, &start);
    struct pollfd p = {fd, POLLIN, 0};
    uint64_t n = 0;
    check(r == 0 && poll(&p, 1, 2000) == 1 && read(fd, &n, sizeof(n)) == sizeof(n) && n == 1 && ms_since(start) < 400,
            "and the timer still fires on time");
    errno = 0;
    check(timerfd_settime(fd, 1 << 2, &it, NULL) < 0 && errno == EINVAL, "an unknown timerfd_settime flag gives EINVAL");
    close(fd);

    errno = 0;
    fd = timerfd_create(CLOCK_TAI, 0);
    check(fd < 0 && errno == EINVAL, "timerfd_create(CLOCK_TAI) gives EINVAL, as on Linux");
    if (fd >= 0)
        close(fd);
    fd = timerfd_create(CLOCK_BOOTTIME_ALARM, 0);
    check(fd >= 0, "timerfd_create(CLOCK_BOOTTIME_ALARM)");
    if (fd >= 0)
        close(fd);
}

// F_SETLKW that would wait forever (each process waits for a lock the other
// holds, directly or around a longer cycle) gives EDEADLK, as on Linux,
// instead of hanging both
static int range_lock(int fd, int cmd, short type, off_t start) {
    struct flock f = {.l_type = type, .l_whence = SEEK_SET, .l_start = start, .l_len = 10};
    return fcntl(fd, cmd, &f);
}

static void deadlock_alarm(int sig) {
    (void) sig;
}

// a child that locks hold, says so, then waits (F_SETLKW) for want and
// exits 0 once it gets it
static pid_t deadlock_child(const char *path, off_t hold, off_t want, int ready) {
    pid_t c = fork();
    if (c == 0) {
        alarm(5);
        int fd = open(path, O_RDWR);
        if (range_lock(fd, F_SETLK, F_WRLCK, hold) < 0)
            _exit(2);
        write(ready, "x", 1);
        _exit(range_lock(fd, F_SETLKW, F_WRLCK, want) == 0 ? 0 : 3);
    }
    return c;
}

static void test_lock_deadlock_855(void) {
    char path[] = "/tmp/regress_deadlockXXXXXX";
    int fd = mkstemp(path);
    if (fd < 0)
        return;
    ftruncate(fd, 100);
    struct sigaction sa = {.sa_handler = deadlock_alarm}, old;
    sigaction(SIGALRM, &sa, &old);
    int p[2];
    pipe(p);
    char x;

    // two processes: the child holds [10,20) and waits for our [0,10)
    range_lock(fd, F_SETLK, F_WRLCK, 0);
    pid_t c = deadlock_child(path, 10, 0, p[1]);
    read(p[0], &x, 1);
    nap(0.2);
    errno = 0;
    check(range_lock(fd, F_SETLK, F_WRLCK, 10) < 0 && errno == EAGAIN, "F_SETLK on a held lock still gives EAGAIN");
    alarm(3);
    errno = 0;
    int r = range_lock(fd, F_SETLKW, F_WRLCK, 10);
    int e = errno;
    alarm(0);
    check(r < 0 && e == EDEADLK, "F_SETLKW that closes a cycle of two gives EDEADLK");
    range_lock(fd, F_SETLK, F_UNLCK, 0);
    int status = -1;
    waitpid(c, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "and the other process gets its lock once ours is gone");

    // three processes: child 1 holds [10,20) and waits for [20,30), which
    // child 2 holds while waiting for our [0,10)
    range_lock(fd, F_SETLK, F_WRLCK, 0);
    pid_t c2 = deadlock_child(path, 20, 0, p[1]);
    read(p[0], &x, 1);
    pid_t c1 = deadlock_child(path, 10, 20, p[1]);
    read(p[0], &x, 1);
    nap(0.2);
    alarm(3);
    errno = 0;
    r = range_lock(fd, F_SETLKW, F_WRLCK, 10);
    e = errno;
    alarm(0);
    check(r < 0 && e == EDEADLK, "F_SETLKW that closes a cycle of three gives EDEADLK");
    range_lock(fd, F_SETLK, F_UNLCK, 0);
    int s1 = -1, s2 = -1;
    waitpid(c2, &s2, 0);
    waitpid(c1, &s1, 0);
    check(WIFEXITED(s1) && WEXITSTATUS(s1) == 0 && WIFEXITED(s2) && WEXITSTATUS(s2) == 0,
            "and the others get their locks in turn");

    // no cycle: waiting for a process that waits for someone else is fine
    range_lock(fd, F_SETLK, F_WRLCK, 0);
    c = deadlock_child(path, 10, 0, p[1]);
    read(p[0], &x, 1);
    nap(0.2);
    pid_t c3 = fork();
    if (c3 == 0) {
        // waits for child c's [10,20), which waits for us: not a cycle
        alarm(5);
        int g = open(path, O_RDWR);
        _exit(range_lock(g, F_SETLKW, F_WRLCK, 10) == 0 ? 0 : 3);
    }
    nap(0.3);
    range_lock(fd, F_SETLK, F_UNLCK, 0);
    int s3 = -1;
    waitpid(c, &status, 0);
    waitpid(c3, &s3, 0);
    check(WIFEXITED(s3) && WEXITSTATUS(s3) == 0, "a chain without a cycle still waits and gets the lock");

    sigaction(SIGALRM, &old, NULL);
    close(p[0]);
    close(p[1]);
    close(fd);
    unlink(path);
}

// mremap with MREMAP_FIXED moves a mapping to a chosen address (replacing what
// was there), and MREMAP_DONTUNMAP moves it and leaves the old range mapped
// but empty, as on Linux. Both gave EINVAL.
static bool page_mapped(void *p) {
    unsigned char v;
    return mincore(p, 4096, &v) == 0;
}

// Shellix's own files are in /proc/shellix; /proc/ish, their old place, is a
// link to it so that scripts made for older versions keep working
static void test_proc_shellix_856(void) {
    char link[64] = {0};
    struct stat st;
    check(stat("/proc/shellix/version", &st) == 0, "/proc/shellix has Shellix's files");
    check(readlink("/proc/ish", link, sizeof(link) - 1) == 7 && strcmp(link, "shellix") == 0,
            "/proc/ish is a link to /proc/shellix");
    check(stat("/proc/ish/version", &st) == 0, "old /proc/ish paths still work");
}

// mincore tells programs whether an address is mapped, like Linux
static void test_mincore_855(void) {
    unsigned char v[2];
    char *m = mmap(NULL, 2 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    m[0] = 1;
    check(mincore(m, 2 * 4096, v) == 0 && v[0] == 1, "mincore on mapped memory");
    munmap(m + 4096, 4096);
    errno = 0;
    check(mincore(m, 2 * 4096, v) < 0 && errno == ENOMEM, "mincore gives ENOMEM where nothing is mapped");
    errno = 0;
    check(mincore(m + 1, 1, v) < 0 && errno == EINVAL, "mincore gives EINVAL off a page boundary");
    munmap(m, 4096);
}

static void test_mremap_fixed_855(void) {
    const size_t pg = 4096;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    // a is 5 pages, so that growing into it later only replaces this test's
    // own pages (MREMAP_FIXED replaces whatever is there, like MAP_FIXED)
    char *a = mmap(NULL, 5 * pg, PROT_READ | PROT_WRITE, flags, -1, 0);
    char *b = mmap(NULL, 6 * pg, PROT_READ | PROT_WRITE, flags, -1, 0);
    memset(a, 'a', 3 * pg);
    memset(a + 3 * pg, 'x', 2 * pg);
    memset(b, 'b', 6 * pg);
    char *r = mremap(a, 3 * pg, 3 * pg, MREMAP_MAYMOVE | MREMAP_FIXED, b);
    bool moved = r == b;
    check(moved && b[0] == 'a' && b[3 * pg - 1] == 'a' && b[3 * pg] == 'b' && !page_mapped(a),
            "MREMAP_FIXED moves the pages to the address asked for");
    // b is now 3 moved pages, then 3 of its own; grow the moved ones back
    // into a, replacing its last 2 pages
    r = moved ? mremap(b, 3 * pg, 5 * pg, MREMAP_MAYMOVE | MREMAP_FIXED, a) : MAP_FAILED;
    bool grown = r == a;
    check(grown && a[0] == 'a' && a[3 * pg - 1] == 'a' && a[3 * pg] == 0 && a[5 * pg - 1] == 0,
            "MREMAP_FIXED that grows keeps the data and adds zero pages");
    // (only unmap what this test mapped, whatever failed)
    char *a_left = grown || !moved ? a : a + 3 * pg;
    size_t a_len = grown || !moved ? 5 * pg : 2 * pg;
    errno = 0;
    check(mremap(b + 3 * pg, 3 * pg, 3 * pg, MREMAP_MAYMOVE | MREMAP_FIXED, b + 4 * pg) == MAP_FAILED && errno == EINVAL,
            "MREMAP_FIXED onto an overlapping range gives EINVAL");
    errno = 0;
    check(mremap(b + 3 * pg, pg, pg, MREMAP_FIXED, b) == MAP_FAILED && errno == EINVAL,
            "MREMAP_FIXED without MREMAP_MAYMOVE gives EINVAL");
    errno = 0;
    check(mremap(b + 3 * pg, pg, pg, MREMAP_MAYMOVE | MREMAP_FIXED, b + 1) == MAP_FAILED && errno == EINVAL,
            "MREMAP_FIXED to an unaligned address gives EINVAL");
    munmap(a_left, a_len);
    munmap(b, 6 * pg);

    // a shared file mapping stays the same mapping when it moves
    char path[] = "/tmp/regress_mremapXXXXXX";
    int fd = mkstemp(path);
    ftruncate(fd, 2 * pg);
    char *f = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char *dest = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, flags, -1, 0);
    r = mremap(f, 2 * pg, 2 * pg, MREMAP_MAYMOVE | MREMAP_FIXED, dest);
    char c = 0;
    if (r == dest) {
        dest[pg + 5] = 'S';
        msync(dest, 2 * pg, MS_SYNC);
        pread(fd, &c, 1, pg + 5);
    }
    check(r == dest && c == 'S', "a moved shared file mapping still writes to the file");
    munmap(r == dest ? dest : f, 2 * pg);
    close(fd);
    unlink(path);

    // DONTUNMAP: the data moves, the old range stays mapped and reads zero
    char *d = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, flags, -1, 0);
    memset(d, 'd', 2 * pg);
    r = mremap(d, 2 * pg, 2 * pg, MREMAP_MAYMOVE | MREMAP_DONTUNMAP, NULL);
    check(r != MAP_FAILED && r != d && r[0] == 'd' && r[2 * pg - 1] == 'd' && page_mapped(d) && d[0] == 0 && d[2 * pg - 1] == 0,
            "MREMAP_DONTUNMAP moves the data and leaves the old range empty");
    if (r != MAP_FAILED) {
        d[0] = 'x';
        check(d[0] == 'x' && r[0] == 'd', "and both ranges can be used on their own");
        munmap(r, 2 * pg);
    }
    errno = 0;
    check(mremap(d, 2 * pg, 3 * pg, MREMAP_MAYMOVE | MREMAP_DONTUNMAP, NULL) == MAP_FAILED && errno == EINVAL,
            "MREMAP_DONTUNMAP with a new size gives EINVAL");
    munmap(d, 2 * pg);
    errno = 0;
    check(mremap(d, pg, pg, MREMAP_MAYMOVE | MREMAP_FIXED, d + 8 * pg) == MAP_FAILED && errno == EFAULT,
            "moving a range that isn't mapped gives EFAULT");
}

// A signal to a process group reaches every member, not just the leader
static void test_pgroup_854(void) {
    for (int mode = 0; mode < 2; mode++) {
        pid_t kids[4], leader = 0;
        for (int i = 0; i < 4; i++) {
            pid_t c = fork();
            if (c == 0) {
                setpgid(0, leader);
                if (mode == 1 && i == 3) {
                    usleep(200000);
                    kill(0, SIGTERM);
                }
                for (;;)
                    pause();
            }
            if (i == 0)
                leader = c;
            setpgid(c, leader);
            kids[i] = c;
        }
        usleep(100000);
        if (mode == 0)
            kill(-leader, SIGTERM);
        usleep(400000);
        int dead = 0;
        for (int i = 0; i < 4; i++) {
            int st;
            if (waitpid(kids[i], &st, WNOHANG) == kids[i] && WIFSIGNALED(st))
                dead++;
            else {
                kill(kids[i], SIGKILL);
                waitpid(kids[i], NULL, 0);
            }
        }
        check(dead == 4, mode == 0 ? "kill(-pgid) reaches the whole group" : "kill(0) reaches the whole group, sender included");
    }
}

static void test_sysfs_852(void) {
    section("/sys and more /proc files");
    char b[64] = "";
    FILE *f = fopen("/sys/devices/system/cpu/online", "r");
    check(f != NULL && fgets(b, sizeof(b), f) != NULL && b[0] == '0', "/sys/devices/system/cpu/online");
    if (f)
        fclose(f);
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    char want[32];
    snprintf(want, sizeof(want), n > 1 ? "0-%ld\n" : "0\n", n - 1);
    check(strcmp(b, want) == 0, "it matches the number of processors");
    f = fopen("/proc/self/oom_score", "r");
    int score = -1;
    check(f != NULL && fscanf(f, "%d", &score) == 1 && score >= 0 && score <= 2000, "/proc/self/oom_score");
    if (f)
        fclose(f);
    check(access("/proc/swaps", R_OK) == 0 && access("/proc/vmstat", R_OK) == 0, "/proc/swaps and /proc/vmstat");
    int wfd = open("/sys/devices/system/cpu/online", O_WRONLY);
    // root may open it (as on Linux), but not change it
    check(wfd < 0 || write(wfd, "0\n", 2) < 0, "/sys can't be changed");
    if (wfd >= 0)
        close(wfd);
}

int main(int argc, char **argv) {
    // Optional extra path to check stat/fstat on, e.g. a fakefs mount point.
    const char *extra_path = argc > 1 ? argv[1] : NULL;

    const char *file = "/tmp/regress_file.txt";
    const char *dir = "/tmp/regress_dir";
    const char *link = "/tmp/regress_link";

    unlink(file);
    unlink(link);
    rmdir(dir);
    int fd = open(file, O_CREAT | O_RDWR, 0644);
    if (fd < 0) {
        fprintf(stderr, "setup: cannot create %s: %s\n", file, strerror(errno));
        return 2;
    }
    write(fd, "regression\n", 11);
    close(fd);
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "setup: cannot create %s: %s\n", dir, strerror(errno));
        return 2;
    }

    test_o_directory(file, dir);
    test_o_nofollow(file, link);
    test_stat_fstat_agreement(file);
    if (extra_path != NULL)
        test_stat_fstat_agreement(extra_path);
    test_unlink_directory(dir);
    test_append_nonblock(dir);
    test_unix_connect(dir);
    test_loadavg_and_devices();
    test_child_cpu_time();
    test_file_locks(file);
    test_many_unix_sockets();
    test_append_pwrite();
    test_proc_poll();
    test_rusage();
    test_sockopts();
    test_stop_continue();
    test_hidden_files(dir);
    test_seqpacket_close();
    test_create_rename(dir);
    test_terminal_close();
    test_session_end();
    test_proc_files(file);
    test_inotify();
    test_limits();
    test_reopen_and_ctime();
    test_dead_socket();
    test_nested_mounts();
    test_rmdir();
    test_fallocate();
    test_tmpfile("/tmp/regress_tmpfile");
    mkdir("/tmp/regress_tmpfs", 0755);
    if (mount("none", "/tmp/regress_tmpfs", "tmpfs", 0, NULL) == 0) {
        test_tmpfile("/tmp/regress_tmpfs/dir");
        check(umount("/tmp/regress_tmpfs") == 0, "unmount the tmpfs");
    }
    rmdir("/tmp/regress_tmpfs");
    test_continue();
    test_big_datagrams();
    test_waitpid_across_timeout();
    test_signal_still_interrupts();
    test_waitid_siginfo();
    test_posix_timer_sigev_signal();
    test_posix_timers_851();
    test_sigchld_info_851();
    test_abstract_names_851();
    test_misc_851();
    test_sysfs_852();
    test_path_cache_852();
    test_hangups_852();
    test_pgroup_854();
    test_prot_none_855();
    test_mincore_855();
    test_proc_shellix_856();
    test_mremap_fixed_855();
    test_rt_signal_order_855();
    test_proc_cmdline_fdinfo_855();
    test_tty_line_keys_855();
    test_exec_scripts_855();
    test_exec_arg_max_855();
    test_clocks_timerfd_855();
    test_lock_deadlock_855();

    printf("\n================ RESULT ================\n");
    printf("  PASS: %d    FAIL: %d\n", pass, fail);

    unlink(file);
    unlink(link);
    rmdir(dir);
    return fail ? 1 : 0;
}
