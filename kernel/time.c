#ifdef __linux__
#define _GNU_SOURCE
#include <sys/resource.h>
#endif
#include "debug.h"
#include <time.h>
#include <signal.h>
#include <sched.h>
#include <sys/time.h>
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/resource.h"
#include "kernel/time.h"
#include "fs/poll.h"

#define TIMER_ABSTIME_ (1 << 0)
#define TFD_TIMER_CANCEL_ON_SET_ (1 << 1)

static int clockid_to_real(uint_t clock, clockid_t *real) {
    switch (clock) {
        case CLOCK_REALTIME_:
        case CLOCK_REALTIME_COARSE_:
        case CLOCK_REALTIME_ALARM_:
        // TAI is REALTIME plus the TAI offset, which is 0 here, as on Linux
        // until something sets it with adjtimex (and sys_adjtimex reports 0)
        case CLOCK_TAI_:
            *real = CLOCK_REALTIME; break;
        case CLOCK_MONOTONIC_:
        case CLOCK_MONOTONIC_RAW_:
        case CLOCK_MONOTONIC_COARSE_:
        case CLOCK_BOOTTIME_:
        case CLOCK_BOOTTIME_ALARM_:
            *real = CLOCK_MONOTONIC; break;
        default: return _EINVAL;
    }
    return 0;
}

static struct timer_spec timer_spec_to_real(struct itimerspec_ itspec) {
    struct timer_spec spec = {
        .value.tv_sec = itspec.value.sec,
        .value.tv_nsec = itspec.value.nsec,
        .interval.tv_sec = itspec.interval.sec,
        .interval.tv_nsec = itspec.interval.nsec,
    };
    return spec;
};

static struct itimerspec_ timer_spec_from_real(struct timer_spec spec) {
    struct itimerspec_ itspec = {
        .value.sec = spec.value.tv_sec,
        .value.nsec = spec.value.tv_nsec,
        .interval.sec = spec.interval.tv_sec,
        .interval.nsec = spec.interval.tv_nsec,
    };
    return itspec;
};

dword_t sys_time(addr_t time_out) {
    dword_t now = time(NULL);
    if (time_out != 0)
        if (user_put(time_out, now))
            return _EFAULT;
    return now;
}

dword_t sys_stime(addr_t UNUSED(time)) {
    return _EPERM;
}

dword_t sys_clock_gettime(dword_t clock, addr_t tp) {
    STRACE("clock_gettime(%d, 0x%x)", clock, tp);

    struct timespec ts;
    if (clock == CLOCK_PROCESS_CPUTIME_ID_ || clock == CLOCK_THREAD_CPUTIME_ID_) {
        struct rusage_ rusage = clock == CLOCK_THREAD_CPUTIME_ID_ ? rusage_get_current() : rusage_get_group();
        ts.tv_sec = rusage.utime.sec + rusage.stime.sec;
        ts.tv_nsec = (rusage.utime.usec + rusage.stime.usec) * 1000;
        ts = timespec_normalize(ts);
    } else {
        clockid_t clock_id;
        if (clockid_to_real(clock, &clock_id)) return _EINVAL;
        int err = clock_gettime(clock_id, &ts);
        if (err < 0)
            return errno_map();
    }
    struct timespec_ t;
    t.sec = ts.tv_sec;
    t.nsec = ts.tv_nsec;
    if (user_put(tp, t))
        return _EFAULT;
    STRACE(" {%llds %lldns}", (long long)t.sec, (long long)t.nsec);
    return 0;
}

dword_t sys_clock_getres(dword_t clock, addr_t res_addr) {
    STRACE("clock_getres(%d, %#x)", clock, res_addr);
    struct timespec res = {.tv_nsec = 1000};
    if (clock != CLOCK_PROCESS_CPUTIME_ID_ && clock != CLOCK_THREAD_CPUTIME_ID_) {
        clockid_t clock_id;
        if (clockid_to_real(clock, &clock_id)) return _EINVAL;
        int err = clock_getres(clock_id, &res);
        if (err < 0)
            return errno_map();
    }
    struct timespec_ t;
    t.sec = res.tv_sec;
    t.nsec = res.tv_nsec;
    if (user_put(res_addr, t))
        return _EFAULT;
    return 0;
}

dword_t sys_clock_settime(dword_t UNUSED(clock), addr_t UNUSED(tp)) {
    return _EPERM;
}

static void itimer_notify(struct task *task) {
    struct siginfo_ info = {
        .code = SI_TIMER_,
    };
    send_signal(task, SIGALRM_, info);
}

static int itimer_set(struct tgroup *group, int which, struct timer_spec spec, struct timer_spec *old_spec) {
    if (which != ITIMER_REAL_) {
        FIXME("unimplemented setitimer %d", which);
        return _EINVAL;
    }

    if (!group->itimer) {
        struct timer *timer = timer_new(CLOCK_REALTIME, (timer_callback_t) itimer_notify, current);
        if (IS_ERR(timer))
            return PTR_ERR(timer);
        group->itimer = timer;
    }

    return timer_set(group->itimer, spec, old_spec);
}

int_t sys_setitimer(int_t which, addr_t new_val_addr, addr_t old_val_addr) {
    struct itimerval_ val;
    if (user_get(new_val_addr, val))
        return _EFAULT;
    STRACE("setitimer(%d, {%llds %lldus, %llds %lldus}, 0x%x)",
        which,
        (long long)val.value.sec, (long long)val.value.usec,
        (long long)val.interval.sec, (long long)val.interval.usec,
        old_val_addr);

    struct timer_spec spec = {
        .interval.tv_sec = val.interval.sec,
        .interval.tv_nsec = val.interval.usec * 1000,
        .value.tv_sec = val.value.sec,
        .value.tv_nsec = val.value.usec * 1000,
    };
    struct timer_spec old_spec;

    struct tgroup *group = current->group;
    int err;
    if (which == ITIMER_VIRTUAL_ || which == ITIMER_PROF_) {
        if (spec.value.tv_nsec < 0 || spec.value.tv_nsec >= 1000000000 ||
                spec.interval.tv_nsec < 0 || spec.interval.tv_nsec >= 1000000000)
            return _EINVAL;
        err = cpu_itimer_set(group, which, spec, &old_spec);
    } else {
        lock(&group->lock);
        err = itimer_set(group, which, spec, &old_spec);
        unlock(&group->lock);
    }
    if (err < 0)
        return err;

    if (old_val_addr != 0) {
        struct itimerval_ old_val;
        old_val.interval.sec = old_spec.interval.tv_sec;
        old_val.interval.usec = old_spec.interval.tv_nsec / 1000;
        old_val.value.sec = old_spec.value.tv_sec;
        old_val.value.usec = old_spec.value.tv_nsec / 1000;
        if (user_put(old_val_addr, old_val))
            return _EFAULT;
    }

    return 0;
}

int_t sys_getitimer(int_t which, addr_t val_addr) {
    STRACE("getitimer(%d, %#llx)", which, (long long) val_addr);
    if (which < 0 || which > 2)
        return _EINVAL;
    struct timer_spec spec = {};
    struct tgroup *group = current->group;
    if (which != ITIMER_REAL_) {
        spec = cpu_itimer_get(group, which);
    } else {
        lock(&group->lock);
        if (group->itimer != NULL)
            spec = timer_get(group->itimer);
        unlock(&group->lock);
    }
    struct itimerval_ val;
    val.interval.sec = spec.interval.tv_sec;
    val.interval.usec = spec.interval.tv_nsec / 1000;
    val.value.sec = spec.value.tv_sec;
    val.value.usec = spec.value.tv_nsec / 1000;
    if (user_put(val_addr, val))
        return _EFAULT;
    return 0;
}

// The same as struct timex
struct timex_ {
    dword_t modes, _pad0;
    sqword_t offset, freq, maxerror, esterror;
    int_t status, _pad1;
    sqword_t constant, precision, tolerance;
    struct timeval_ time;
    sqword_t tick, ppsfreq, jitter;
    int_t shift, _pad2;
    sqword_t stabil, jitcnt, calcnt, errcnt, stbcnt;
    int_t tai, _pad3[11];
};
int_t sys_adjtimex(addr_t timex_addr) {
    STRACE("adjtimex(%#llx)", (long long) timex_addr);
    struct timex_ timex;
    if (user_get(timex_addr, timex))
        return _EFAULT;
    // It's only possible to look
    if (timex.modes != 0)
        return _EPERM;
    struct timespec now = timespec_now(CLOCK_REALTIME);
    timex = (struct timex_) {.precision = 1, .tolerance = 500 << 16, .tick = 10000, .time = {.sec = now.tv_sec, .usec = now.tv_nsec / 1000}};
    if (user_put(timex_addr, timex))
        return _EFAULT;
    return 0;
}
int_t sys_clock_adjtime(int_t clock, addr_t timex_addr) {
    if (clock != CLOCK_REALTIME_)
        return _EOPNOTSUPP;
    return sys_adjtimex(timex_addr);
}

uint_t sys_alarm(uint_t seconds) {
    STRACE("alarm(%d)", seconds);
    struct timer_spec spec = {
        .value.tv_sec = seconds,
    };
    struct timer_spec old_spec;

    struct tgroup *group = current->group;
    lock(&group->lock);
    int err = itimer_set(group, ITIMER_REAL_, spec, &old_spec);
    unlock(&group->lock);
    if (err < 0)
        return err;

    // Round up, and make sure to not return 0 if old_spec is > 0
    seconds = old_spec.value.tv_sec;
    if (old_spec.value.tv_nsec >= 500000000)
        seconds++;
    if (seconds == 0 && !timespec_is_zero(old_spec.value))
        seconds = 1;
    return seconds;
}


// [T-shellix-nanosleep-uninterruptible] A guest sleep must be interruptible by a
// guest signal.
//
// Both nanosleep paths used to call the HOST's nanosleep() directly. That is a
// host-level block: Shellix's signal machinery cannot reach a thread parked inside
// it, so a SIGTERM sent to a sleeping task just sat in the pending queue until
// the host sleep ran to completion on its own. `sleep 8` therefore always slept
// the full 8 seconds no matter what was sent to it.
//
// What that broke, and why it looked like the posix-timer bug: GNU coreutils
// `timeout` arms its deadline with timer_create (fixed separately in
// e1d57948), then on expiry signals its child. With the timer fixed, `timeout
// 3 sleep 8` DOES fire at 3s and does return 124 -- but the child ignored the
// signal until its own 8s elapsed, so the observable behaviour ("the process is
// still alive at t=7") did not change at all. Two bugs in series; fixing only
// the first one shows no improvement, which is exactly what the field reports
// described.
//
// Wait on a private condition with a timeout instead. wait_for() returns
// _EINTR the moment a signal is pending, which is the behaviour nanosleep(2)
// is specified to have. `rem` matters: sleep(1) and friends resume with the
// remainder, so an interrupted sleep that reports a wrong remainder either
// returns early or loops forever.
static dword_t nanosleep_interruptible(struct timespec *req, addr_t rem_addr, bool relative) {
    struct timespec start;
    if (clock_gettime(CLOCK_MONOTONIC, &start) < 0)
        return errno_map();
    long long req_ns = (long long) req->tv_sec * 1000000000LL + req->tv_nsec;

    // Private cond/lock. Nothing ever notifies it deliberately, so the wait is
    // meant to end by timeout or by signal.
    cond_t sleep_cond = COND_INITIALIZER;
    lock_t sleep_lock;
    lock_init(&sleep_lock);
    cond_init(&sleep_cond);

    long long left_ns = req_ns;
    int err = _ETIMEDOUT;
    lock(&sleep_lock);
    // Loop until the deadline is actually reached. wait_for() returns 0 for a
    // wakeup that is neither a timeout nor a deliverable signal, and that is
    // reachable here, not just theoretical: deliver_signal() notifies
    // waiting_cond for EVERY signal, while is_signal_pending() masks out
    // BLOCKED ones — so a blocked signal (a shell blocking SIGCHLD around a
    // critical section, say) wakes this cond and reports 0. Returning success
    // on that would silently truncate the sleep, which is exactly the bug the
    // caller is relying on us not to have. Every other wait_for() caller in
    // the kernel loops for the same reason (eventfd.c:32, time.c timerfd,
    // exit.c) — this one must too.
    //
    // The timeout passed to wait_for is RELATIVE
    // (pthread_cond_timedwait_relative_np on Darwin), so it has to be
    // recomputed from the remaining time on each pass, never re-passed as the
    // original `req`.
    while (left_ns > 0) {
        struct timespec wait_ts = {
            .tv_sec = (time_t) (left_ns / 1000000000LL),
            .tv_nsec = (long) (left_ns % 1000000000LL),
        };
        err = wait_for(&sleep_cond, &sleep_lock, &wait_ts);

        // Re-measure BEFORE acting on the result: the _EINTR path reports
        // `left_ns` as the remainder, so it has to reflect time actually
        // elapsed. Breaking out first would hand back the full original
        // duration and make an interrupted sleep restart from scratch.
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
            long long elapsed_ns = (long long) (now.tv_sec - start.tv_sec) * 1000000000LL
                                 + (long long) (now.tv_nsec - start.tv_nsec);
            left_ns = req_ns - elapsed_ns;
        } else if (err != _EINTR) {
            break;   // cannot measure progress and not interrupted; treat as complete
        }

        if (err == _EINTR)
            break;
        if (err == _ETIMEDOUT)
            break;   // the deadline is what expired; done regardless of drift
    }
    unlock(&sleep_lock);
    cond_destroy(&sleep_cond);

    // Only an interrupted sleep reports a remainder; a completed one reports
    // zero. Clamp: the signal can arrive after the deadline has already passed.
    struct timespec_ rem_ts = {.sec = 0, .nsec = 0};
    if (err == _EINTR && left_ns > 0) {
        rem_ts.sec = left_ns / 1000000000LL;
        rem_ts.nsec = left_ns % 1000000000LL;
    }
    if (rem_addr != 0 && user_put(rem_addr, rem_ts))
        return _EFAULT;
    // if no handler runs, the sleep goes on for what's left (restart_syscall)
    if (err == _EINTR && relative && left_ns > 0) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long long deadline = (long long) now.tv_sec * 1000000000LL + now.tv_nsec + left_ns;
        current->restart_deadline.tv_sec = deadline / 1000000000LL;
        current->restart_deadline.tv_nsec = deadline % 1000000000LL;
        current->restart_sleep = true;
    }
    return err == _EINTR ? _EINTR : 0;
}

dword_t sys_restart_syscall(void) {
    STRACE("restart_syscall()");
    if (current->restart_futex)
        return futex_wait_restart();
    if (!current->restart_sleep)
        return _EINTR;
    current->restart_sleep = false;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long long left_ns = (long long) (current->restart_deadline.tv_sec - now.tv_sec) * 1000000000LL +
        (current->restart_deadline.tv_nsec - now.tv_nsec);
    if (left_ns <= 0)
        return 0;
    struct timespec left = {.tv_sec = left_ns / 1000000000LL, .tv_nsec = left_ns % 1000000000LL};
    return nanosleep_interruptible(&left, 0, true);
}

dword_t sys_nanosleep(addr_t req_addr, addr_t rem_addr) {
    struct timespec_ req_ts;
    if (user_get(req_addr, req_ts))
        return _EFAULT;
    STRACE("nanosleep({%lld, %lld}, 0x%x", (long long)req_ts.sec, (long long)req_ts.nsec, rem_addr);

    // Short-circuit only truly tiny sleeps (<=50us: Go's usleep(3..20) inside
    // scheduler spin loops) into a yield. This used to be <=1ms, which turned
    // every Go timer / sysmon back-off sleep into a spin — the twin of the
    // futex sub-ms bug fixed in kernel/futex.c ([T-shellix-futex-subms-timeout]).
    // 50us..1ms now sleep for real through the interruptible helper below.
    if (req_ts.sec == 0 && req_ts.nsec <= 50000) {
        sched_yield();
        if (rem_addr != 0) {
            struct timespec_ rem_ts = {.sec = 0, .nsec = 0};
            if (user_put(rem_addr, rem_ts))
                return _EFAULT;
        }
        return 0;
    }

    struct timespec req;
    req.tv_sec = req_ts.sec;
    req.tv_nsec = req_ts.nsec;
    // [T-shellix-nanosleep-uninterruptible] interruptible; see the helper above.
    return nanosleep_interruptible(&req, rem_addr, true);
}

dword_t sys_clock_nanosleep(dword_t clock, dword_t flags, addr_t req_addr, addr_t rem_addr) {
    struct timespec_ req_ts;
    if (user_get(req_addr, req_ts))
        return _EFAULT;
    STRACE("clock_nanosleep(%d, %d, {%lld, %lld}, 0x%x)", clock, flags,
           (long long)req_ts.sec, (long long)req_ts.nsec, rem_addr);

    clockid_t real_clock;
    if (clockid_to_real(clock, &real_clock))
        return _EINVAL;

    struct timespec req;
    req.tv_sec = req_ts.sec;
    req.tv_nsec = req_ts.nsec;

    if (flags & TIMER_ABSTIME_) {
        // Convert absolute time to relative by subtracting current time
        struct timespec now;
        if (clock_gettime(real_clock, &now) < 0)
            return errno_map();
        req.tv_sec -= now.tv_sec;
        req.tv_nsec -= now.tv_nsec;
        if (req.tv_nsec < 0) {
            req.tv_sec--;
            req.tv_nsec += 1000000000;
        }
        if (req.tv_sec < 0)
            return 0; // Already past the target time
    }

    // [T-shellix-nanosleep-uninterruptible] interruptible; see the helper above.
    // POSIX: with TIMER_ABSTIME the remainder is NOT written back (the caller
    // already knows the absolute deadline), so pass 0 to suppress it.
    return nanosleep_interruptible(&req, (flags & TIMER_ABSTIME_) ? 0 : rem_addr, !(flags & TIMER_ABSTIME_));
}

sqword_t sys_times(addr_t tbuf) {
    STRACE("times(0x%x)", tbuf);
    if (tbuf) {
        struct tms_ tmp;
        struct rusage_ rusage = rusage_get_group();
        tmp.tms_utime = clock_from_timeval(rusage.utime);
        tmp.tms_stime = clock_from_timeval(rusage.stime);
        lock(&current->group->lock);
        rusage = current->group->children_rusage;
        unlock(&current->group->lock);
        tmp.tms_cutime = clock_from_timeval(rusage.utime);
        tmp.tms_cstime = clock_from_timeval(rusage.stime);
        if (user_put(tbuf, tmp))
            return _EFAULT;
    }
    struct timespec now = timespec_now(CLOCK_MONOTONIC);
    return (sqword_t) now.tv_sec * 100 + now.tv_nsec / 10000000;
}

dword_t sys_gettimeofday(addr_t tv, addr_t tz) {
    STRACE("gettimeofday(0x%x, 0x%x)", tv, tz);
    struct timeval timeval;
    struct timezone timezone;
    if (gettimeofday(&timeval, &timezone) < 0) {
        return errno_map();
    }
    struct timeval_ tv_;
    struct timezone_ tz_;
    tv_.sec = timeval.tv_sec;
    tv_.usec = timeval.tv_usec;
    tz_.minuteswest = timezone.tz_minuteswest;
    tz_.dsttime = timezone.tz_dsttime;
    if ((tv && user_put(tv, tv_)) || (tz && user_put(tz, tz_))) {
        return _EFAULT;
    }
    return 0;
}

dword_t sys_settimeofday(addr_t UNUSED(tv), addr_t UNUSED(tz)) {
    return _EPERM;
}

// Must hold pids_lock. Like Linux, a timer has at most one signal waiting:
// while it does, more expirations only raise its overrun count.
static bool posix_timer_coalesce(struct task *target, struct posix_timer *timer) {
    struct task *task;
    list_for_each_entry(&target->group->threads, task, group_links) {
        if (task->sighand == NULL)
            continue;
        bool found = false;
        lock(&task->sighand->lock);
        struct sigqueue *sigqueue;
        list_for_each_entry(&task->queue, sigqueue, queue) {
            if (sigqueue->info.code == SI_TIMER_ && sigqueue->info.timer.timer == timer->timer_id &&
                    sigqueue->info.sig == timer->signal) {
                if (sigqueue->info.timer.overrun < INT32_MAX)
                    sigqueue->info.timer.overrun++;
                found = true;
                break;
            }
        }
        unlock(&task->sighand->lock);
        if (found)
            return true;
    }
    return false;
}

// Must hold pids_lock
static void posix_timer_fire(struct posix_timer *timer, int overrun) {
    struct task *thread = pid_get_task(timer->thread_pid);
    // the pid may be another process's by now
    if (thread == NULL || thread->group != timer->tgroup || atomic_load(&timer->deleting))
        return;
    if (posix_timer_coalesce(thread, timer))
        return;
    struct siginfo_ info = {
        .code = SI_TIMER_,
        .timer.timer = timer->timer_id,
        .timer.overrun = overrun,
        .timer.value = timer->sig_value,
    };
    send_signal(thread, timer->signal, info);
}

void posix_timer_note_received(struct task *task, const struct siginfo_ *info) {
    if (info->code != SI_TIMER_ || task->group == NULL)
        return;
    uint32_t id = (uint32_t) info->timer.timer;
    atomic_store(&task->group->timer_overrun[id % TIMER_OVERRUN_SLOTS],
            (uint64_t) id << 32 | (uint32_t) info->timer.overrun);
}

// Must hold pids_lock
static uint64_t posix_timer_cpu_used_us(struct posix_timer *timer) {
    struct rusage_ used;
    if (timer->cpu_clock == CLOCK_THREAD_CPUTIME_ID_) {
        struct task *task = pid_get_task(timer->cpu_tid);
        if (task == NULL || task->group != timer->tgroup)
            return 0;
        used = rusage_get_task(task);
    } else {
        // safe to follow: the group deletes its timers before it's freed,
        // and that waits for this callback
        used = rusage_get_tgroup(timer->tgroup);
    }
    return (used.utime.sec + used.stime.sec) * 1000000ull + used.utime.usec + used.stime.usec;
}

// Runs on the timer's thread, with the timer's lock held
static void posix_timer_callback(struct posix_timer *timer) {
    if (timer->cpu_clock != 0) {
        // checked again in 5ms if pids_lock is busy
        if (atomic_load(&timer->deleting) || trylock(&pids_lock) != 0)
            return;
        uint64_t next = atomic_load(&timer->cpu_next_us);
        uint64_t used = posix_timer_cpu_used_us(timer);
        if (next != 0 && used >= next) {
            uint64_t interval = atomic_load(&timer->cpu_interval_us);
            int overrun = 0;
            if (interval == 0) {
                atomic_store(&timer->cpu_next_us, 0);
                timer->timer->interval = (struct timespec) {}; // stop checking
            } else {
                uint64_t late = (used - next) / interval;
                overrun = late > INT32_MAX ? INT32_MAX : (int) late;
                atomic_store(&timer->cpu_next_us, next + (late + 1) * interval);
            }
            if (timer->tgroup != NULL)
                posix_timer_fire(timer, overrun);
        }
        unlock(&pids_lock);
        return;
    }
    if (timer->tgroup == NULL)
        return;
    // A process that's ending deletes its timers with pids_lock held, which
    // waits for this timer's lock. So don't wait for pids_lock while the
    // timer is being deleted.
    while (trylock(&pids_lock) != 0) {
        if (atomic_load(&timer->deleting))
            return;
        usleep(200);
    }
    posix_timer_fire(timer, 0);
    unlock(&pids_lock);
}

static void posix_timer_destroy(struct posix_timer *timer) {
    atomic_store(&timer->deleting, true);
    // when this returns, the callback isn't running and won't run again
    timer_free(timer->timer);
    free(timer);
}

void posix_timers_delete_all(struct tgroup *group) {
    lock(&group->posix_timers_lock);
    struct posix_timer **timers = group->posix_timers;
    unsigned size = group->posix_timers_size;
    group->posix_timers = NULL;
    group->posix_timers_size = 0;
    unlock(&group->posix_timers_lock);
    for (unsigned i = 0; i < size; i++)
        if (timers[i] != NULL)
            posix_timer_destroy(timers[i]);
    free(timers);
}

// Must hold group->posix_timers_lock
static struct posix_timer *posix_timer_get(struct tgroup *group, dword_t timer_id) {
    if (timer_id >= group->posix_timers_size)
        return NULL;
    return group->posix_timers[timer_id];
}

#define SIGEV_SIGNAL_ 0
#define SIGEV_NONE_ 1
#define SIGEV_THREAD_ID_ 4

int_t sys_timer_create(dword_t clock, addr_t sigevent_addr, addr_t timer_addr) {
    STRACE("timer_create(%d, %#x, %#x)", clock, sigevent_addr, timer_addr);
    clockid_t real_clockid = CLOCK_MONOTONIC;
    int cpu_clock = 0;
    if (clock == CLOCK_PROCESS_CPUTIME_ID_ || clock == CLOCK_THREAD_CPUTIME_ID_)
        cpu_clock = clock;
    else if (clockid_to_real(clock, &real_clockid))
        return _EINVAL;
    struct sigevent_ sigev;
    if (sigevent_addr == 0) {
        // NULL sigevent: POSIX/Linux default is SIGEV_SIGNAL delivering SIGALRM
        // to the process, with sival_int = timer id. musl's timer_create passes
        // NULL for the common `timer_create(clock, NULL, &id)` form (e.g.
        // coreutils `timeout`).
        sigev = (struct sigevent_){0};
        sigev.method = SIGEV_SIGNAL_;
        sigev.signo = SIGALRM_;
    } else if (user_get(sigevent_addr, sigev)) {
        return _EFAULT;
    }
    if (sigev.method != SIGEV_SIGNAL_ && sigev.method != SIGEV_NONE_ && sigev.method != SIGEV_THREAD_ID_)
        return _EINVAL;
    if (sigev.method != SIGEV_NONE_ && (sigev.signo < 1 || sigev.signo >= NUM_SIGS))
        return _EINVAL;

    struct tgroup *group = current->group;
    pid_t_ target = group->leader->pid;
    if (sigev.method == SIGEV_THREAD_ID_) {
        // a thread of this process
        lock(&pids_lock);
        struct task *thread = pid_get_task(sigev.tid);
        bool ok = thread != NULL && thread->group == group;
        unlock(&pids_lock);
        if (!ok)
            return _EINVAL;
        target = sigev.tid;
    }

    struct posix_timer *timer = calloc(1, sizeof(*timer));
    if (timer == NULL)
        return _ENOMEM;
    timer->signal = sigev.signo;
    timer->sig_value = sigev.value;
    timer->thread_pid = target;
    timer->cpu_clock = cpu_clock;
    timer->cpu_tid = current->pid;
    // a CPU-time timer follows its group's CPU time even without a signal
    timer->tgroup = sigev.method == SIGEV_NONE_ && !cpu_clock ? NULL : group;

    lock(&group->posix_timers_lock);
    // the first free id, making room up to the limit on queued signals (Linux
    // counts timers against it too, and says EAGAIN when it's reached)
    unsigned timer_id;
    for (timer_id = 0; timer_id < group->posix_timers_size; timer_id++)
        if (group->posix_timers[timer_id] == NULL)
            break;
    if (timer_id == group->posix_timers_size) {
        lock(&group->lock);
        rlim_t_ limit = group->limits[RLIMIT_SIGPENDING_].cur;
        unlock(&group->lock);
        if (limit > 65536)
            limit = 65536;
        if (timer_id >= limit) {
            unlock(&group->posix_timers_lock);
            free(timer);
            return _EAGAIN;
        }
        unsigned new_size = group->posix_timers_size ? group->posix_timers_size * 2 : 16;
        if (new_size > limit)
            new_size = limit;
        struct posix_timer **bigger = realloc(group->posix_timers, new_size * sizeof(*bigger));
        if (bigger == NULL) {
            unlock(&group->posix_timers_lock);
            free(timer);
            return _EAGAIN;
        }
        for (unsigned i = group->posix_timers_size; i < new_size; i++)
            bigger[i] = NULL;
        group->posix_timers = bigger;
        group->posix_timers_size = new_size;
    }
    if (user_put(timer_addr, timer_id)) {
        unlock(&group->posix_timers_lock);
        free(timer);
        return _EFAULT;
    }
    timer->timer_id = timer_id;
    timer->timer = timer_new(real_clockid, (timer_callback_t) posix_timer_callback, timer);
    group->posix_timers[timer_id] = timer;
    atomic_store(&group->timer_overrun[timer_id % TIMER_OVERRUN_SLOTS], 0);
    unlock(&group->posix_timers_lock);
    return 0;
}

static uint64_t timespec_to_us(struct timespec t) {
    return t.tv_sec * 1000000ull + (t.tv_nsec + 999) / 1000;
}
static struct timespec us_to_timespec(uint64_t us) {
    return (struct timespec) {.tv_sec = us / 1000000, .tv_nsec = us % 1000000 * 1000};
}

// Must hold group->posix_timers_lock
static struct timer_spec posix_timer_get_spec(struct posix_timer *pt) {
    if (pt->cpu_clock == 0)
        return timer_get(pt->timer);
    lock(&pids_lock);
    uint64_t used = posix_timer_cpu_used_us(pt);
    unlock(&pids_lock);
    uint64_t next = atomic_load(&pt->cpu_next_us);
    struct timer_spec spec = {.interval = us_to_timespec(atomic_load(&pt->cpu_interval_us))};
    if (next != 0)
        spec.value = us_to_timespec(next > used ? next - used : 1);
    return spec;
}

int_t sys_timer_settime(dword_t timer_id, int_t flags, addr_t new_value_addr, addr_t old_value_addr) {
    STRACE("timer_settime(%d, %d, %#x, %#x)", timer_id, flags, new_value_addr, old_value_addr);
    struct itimerspec_ value;
    if (user_get(new_value_addr, value))
        return _EFAULT;
    if (value.value.nsec < 0 || value.value.nsec >= 1000000000 || value.interval.nsec < 0 || value.interval.nsec >= 1000000000)
        return _EINVAL;

    struct tgroup *group = current->group;
    lock(&group->posix_timers_lock);
    struct posix_timer *timer = posix_timer_get(group, timer_id);
    if (timer == NULL) {
        unlock(&group->posix_timers_lock);
        return _EINVAL;
    }
    struct timer_spec spec = timer_spec_to_real(value);
    struct timer_spec old_spec;
    int err = 0;
    if (timer->cpu_clock != 0) {
        old_spec = posix_timer_get_spec(timer);
        lock(&pids_lock);
        uint64_t used = posix_timer_cpu_used_us(timer);
        unlock(&pids_lock);
        uint64_t when = timespec_to_us(spec.value);
        if (when != 0 && !(flags & TIMER_ABSTIME_))
            when += used;
        if (when != 0 && when <= used)
            when = used + 1;
        atomic_store(&timer->cpu_interval_us, timespec_to_us(spec.interval));
        atomic_store(&timer->cpu_next_us, when);
        struct timer_spec check = {};
        if (when != 0)
            check.value.tv_nsec = check.interval.tv_nsec = 5000000;
        timer_set(timer->timer, check, NULL);
    } else {
        if ((flags & TIMER_ABSTIME_) && !timespec_is_zero(spec.value)) {
            struct timespec now = timespec_now(timer->timer->clockid);
            spec.value = timespec_subtract(spec.value, now);
            // already past: fire right away, rather than not at all
            if (!timespec_positive(spec.value))
                spec.value = (struct timespec) {0, 1};
        }
        err = timer_set(timer->timer, spec, &old_spec);
    }
    unlock(&group->posix_timers_lock);
    if (err < 0)
        return err;

    if (old_value_addr) {
        struct itimerspec_ old_value = timer_spec_from_real(old_spec);
        if (user_put(old_value_addr, old_value))
            return _EFAULT;
    }
    return 0;
}

int_t sys_timer_gettime(dword_t timer_id, addr_t curr_value_addr) {
    STRACE("timer_gettime(%d, %#x)", timer_id, curr_value_addr);
    struct tgroup *group = current->group;
    lock(&group->posix_timers_lock);
    struct posix_timer *pt = posix_timer_get(group, timer_id);
    if (pt == NULL) {
        unlock(&group->posix_timers_lock);
        return _EINVAL;
    }
    struct timer_spec spec = posix_timer_get_spec(pt);
    unlock(&group->posix_timers_lock);

    struct itimerspec_ value = timer_spec_from_real(spec);
    if (user_put(curr_value_addr, value))
        return _EFAULT;
    return 0;
}

int_t sys_timer_getoverrun(dword_t timer_id) {
    STRACE("timer_getoverrun(%d)", timer_id);
    struct tgroup *group = current->group;
    lock(&group->posix_timers_lock);
    struct posix_timer *pt = posix_timer_get(group, timer_id);
    unlock(&group->posix_timers_lock);
    if (pt == NULL)
        return _EINVAL;
    uint64_t slot = atomic_load(&group->timer_overrun[timer_id % TIMER_OVERRUN_SLOTS]);
    return (slot >> 32) == timer_id ? (int_t) (uint32_t) slot : 0;
}

int_t sys_timer_delete(dword_t timer_id) {
    STRACE("timer_delete(%d)\n", timer_id);
    struct tgroup *group = current->group;
    lock(&group->posix_timers_lock);
    struct posix_timer *timer = posix_timer_get(group, timer_id);
    if (timer == NULL) {
        unlock(&group->posix_timers_lock);
        return _EINVAL;
    }
    group->posix_timers[timer_id] = NULL;
    unlock(&group->posix_timers_lock);
    posix_timer_destroy(timer);
    return 0;
}

static struct fd_ops timerfd_ops;

static void timerfd_callback(struct fd *fd) {
    lock(&fd->lock);
    fd->timerfd.expirations++;
    notify(&fd->cond);
    unlock(&fd->lock);
    poll_wakeup(fd, POLL_READ);
}

fd_t sys_timerfd_create(int_t clockid, int_t flags) {
    STRACE("timerfd_create(%d, %#x)", clockid, flags);
    if (flags & ~(O_CLOEXEC_ | O_NONBLOCK_))
        return _EINVAL;
    // the clocks Linux's timerfd_create takes (not TAI, RAW or COARSE)
    if (clockid != CLOCK_REALTIME_ && clockid != CLOCK_MONOTONIC_ &&
            clockid != CLOCK_BOOTTIME_ && clockid != CLOCK_REALTIME_ALARM_ &&
            clockid != CLOCK_BOOTTIME_ALARM_)
        return _EINVAL;
    clockid_t real_clockid;
    if (clockid_to_real(clockid, &real_clockid)) return _EINVAL;

    struct fd *fd = adhoc_fd_create(&timerfd_ops);
    if (fd == NULL)
        return _ENOMEM;

    fd->timerfd.timer = timer_new(real_clockid, (timer_callback_t) timerfd_callback, fd);
    return f_install(fd, flags);
}

int_t sys_timerfd_settime(fd_t f, int_t flags, addr_t new_value_addr, addr_t old_value_addr) {
    STRACE("timerfd_settime(%d, %d, %#x, %#x)", f, flags, new_value_addr, old_value_addr);
    // TFD_TIMER_CANCEL_ON_SET asks for ECANCELED when CLOCK_REALTIME is set.
    // Programs can't set the clock here (clock_settime gives EPERM), so it's
    // accepted and never triggers, which is what Linux does for a clock
    // nobody sets
    if (flags & ~(TIMER_ABSTIME_ | TFD_TIMER_CANCEL_ON_SET_))
        return _EINVAL;
    struct fd *fd = f_get(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->ops != &timerfd_ops)
        return _EINVAL;
    struct itimerspec_ value;
    if (user_get(new_value_addr, value))
        return _EFAULT;
    struct timer_spec spec = timer_spec_to_real(value);
    struct timer_spec old_spec;
    if (flags & TIMER_ABSTIME_) {
        struct timespec now = timespec_now(fd->timerfd.timer->clockid);
        spec.value = timespec_subtract(spec.value, now);
    }

    lock(&fd->lock);
    int err = timer_set(fd->timerfd.timer, spec, &old_spec);
    unlock(&fd->lock);
    if (err < 0)
        return err;

    if (old_value_addr) {
        struct itimerspec_ old_value = timer_spec_from_real(old_spec);
        if (user_put(old_value_addr, old_value))
            return _EFAULT;
    }

    return 0;
}

int_t sys_timerfd_gettime(fd_t f, addr_t curr_value_addr) {
    STRACE("timerfd_gettime(%d, %#x)", f, curr_value_addr);
    struct fd *fd = f_get(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->ops != &timerfd_ops)
        return _EINVAL;

    struct timer_spec spec;
    lock(&fd->lock);
    spec.interval = fd->timerfd.timer->interval;
    if (fd->timerfd.timer->active) {
        struct timespec now = timespec_now(fd->timerfd.timer->clockid);
        struct timespec remaining = timespec_subtract(fd->timerfd.timer->end, now);
        if (timespec_positive(remaining))
            spec.value = remaining;
        else
            spec.value = (struct timespec) {0, 0};
    } else {
        spec.value = (struct timespec) {0, 0};
    }
    unlock(&fd->lock);

    struct itimerspec_ value = timer_spec_from_real(spec);
    if (user_put(curr_value_addr, value))
        return _EFAULT;
    return 0;
}

static ssize_t timerfd_read(struct fd *fd, void *buf, size_t bufsize) {
    if (bufsize < sizeof(uint64_t))
        return _EINVAL;
    lock(&fd->lock);
    while (fd->timerfd.expirations == 0) {
        if (fd->flags & O_NONBLOCK_) {
            unlock(&fd->lock);
            return _EAGAIN;
        }
        int err = wait_for(&fd->cond, &fd->lock, NULL);
        if (err < 0) {
            unlock(&fd->lock);
            return err;
        }
    }

    *(uint64_t *) buf = fd->timerfd.expirations;
    fd->timerfd.expirations = 0;
    unlock(&fd->lock);
    return sizeof(uint64_t);
}
static int timerfd_poll(struct fd *fd) {
    int res = 0;
    lock(&fd->lock);
    if (fd->timerfd.expirations != 0)
        res |= POLL_READ;
    unlock(&fd->lock);
    return res;
}
static int timerfd_close(struct fd *fd) {
    timer_free(fd->timerfd.timer);
    return 0;
}

static struct fd_ops timerfd_ops = {
    .read = timerfd_read,
    .poll = timerfd_poll,
    .close = timerfd_close,
};
