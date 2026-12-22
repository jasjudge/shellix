#include <pthread.h>
#if __linux__
// pull in RUSAGE_THREAD
#define _GNU_SOURCE
#include <sys/resource.h>
#elif __APPLE__
// pull in thread_info and friends
#include <mach/mach.h>
#else
#error
#endif

#include <limits.h>
#include <string.h>
#include "kernel/calls.h"
#include "util/timer.h"

static bool resource_valid(int resource) {
    return resource >= 0 && resource < RLIMIT_NLIMITS_;
}

static int rlimit_get(struct task *task, int resource, struct rlimit_ *limit) {
    if (!resource_valid(resource))
        return _EINVAL;
    struct tgroup *group = task->group;
    lock(&group->lock);
    *limit = group->limits[resource];
    unlock(&group->lock);
    return 0;
}

static int rlimit_set(struct task *task, int resource, struct rlimit_ limit) {
    if (!resource_valid(resource))
        return _EINVAL;
    struct tgroup *group = task->group;
    lock(&group->lock);
    group->limits[resource] = limit;
    unlock(&group->lock);
    if (resource == RLIMIT_CPU_)
        cpu_limit_start(group);
    return 0;
}

rlim_t_ rlimit(int resource) {
    struct rlimit_ limit;
    if (rlimit_get(current, resource, &limit) != 0)
        die("invalid resource %d", resource);
    return limit.cur;
}

static int do_getrlimit32(int resource, struct rlimit32_ *rlimit32) {
    STRACE("getlimit(%d)", resource);
    struct rlimit_ rlimit;
    int err = rlimit_get(current, resource, &rlimit);
    if (err < 0)
        return err;
    STRACE(" {cur=%#x, max=%#x}", rlimit.cur, rlimit.max);

    rlimit32->max = rlimit.max;
    rlimit32->cur = rlimit.cur;
    return 0;
}

dword_t sys_getrlimit32(dword_t resource, addr_t rlim_addr) {
    struct rlimit32_ rlimit;
    int err = do_getrlimit32(resource, &rlimit);
    if (err < 0)
        return err;
    if (user_put(rlim_addr, rlimit))
        return _EFAULT;
    return 0;
}

dword_t sys_old_getrlimit32(dword_t resource, addr_t rlim_addr) {
    struct rlimit32_ rlimit;
    int err = do_getrlimit32(resource, &rlimit);
    if (err < 0)
        return err;

    // This version of the call is for programs that aren't aware of rlim_t
    // being 64 bit. RLIM_INFINITY looks like -1 when truncated to 32 bits.
    if (rlimit.cur > INT_MAX)
        rlimit.cur = INT_MAX;
    if (rlimit.max > INT_MAX)
        rlimit.max = INT_MAX;

    if (user_put(rlim_addr, rlimit))
        return _EFAULT;
    return 0;
}

static int check_setrlimit(int resource, struct rlimit_ new_limit) {
    if (new_limit.cur > new_limit.max)
        return _EINVAL;
    if (superuser())
        return 0;
    struct rlimit_ old_limit;
    int err = rlimit_get(current, resource, &old_limit);
    if (err < 0)
        return err;
    if (new_limit.max > old_limit.max)
        return _EPERM;
    return 0;
}

dword_t sys_setrlimit32(dword_t resource, addr_t rlim_addr) {
    struct rlimit_ rlimit;
    if (user_get(rlim_addr, rlimit))
        return _EFAULT;
    STRACE("setrlimit(%d, {cur=%#x, max=%#x})", resource, rlimit.cur, rlimit.max);
    int err = check_setrlimit(resource, rlimit);
    if (err < 0)
        return err;
    return rlimit_set(current, resource, rlimit);
}

// 64-bit getrlimit/setrlimit for ARM64 (struct rlimit with 64-bit cur/max)
dword_t sys_getrlimit64(dword_t resource, addr_t rlim_addr) {
    STRACE("getrlimit64(%d)", resource);
    struct rlimit_ rlimit;
    int err = rlimit_get(current, resource, &rlimit);
    if (err < 0)
        return err;
    STRACE(" {cur=%#llx, max=%#llx}", (unsigned long long)rlimit.cur, (unsigned long long)rlimit.max);
    if (user_put(rlim_addr, rlimit))
        return _EFAULT;
    return 0;
}

dword_t sys_setrlimit64(dword_t resource, addr_t rlim_addr) {
    struct rlimit_ rlimit;
    if (user_get(rlim_addr, rlimit))
        return _EFAULT;
    STRACE("setrlimit64(%d, {cur=%#llx, max=%#llx})", resource, (unsigned long long)rlimit.cur, (unsigned long long)rlimit.max);
    int err = check_setrlimit(resource, rlimit);
    if (err < 0)
        return err;
    return rlimit_set(current, resource, rlimit);
}

dword_t sys_prlimit64(pid_t_ pid, dword_t resource, addr_t new_limit_addr, addr_t old_limit_addr) {
    STRACE("prlimit64(%d, %d)", pid, resource);
    if (pid != 0 && pid != current->tgid)
        return _EINVAL;

    if (old_limit_addr != 0) {
        struct rlimit_ rlimit;
        int err = rlimit_get(current, resource, &rlimit);
        if (err < 0)
            return err;
        STRACE(" old={cur=%#x, max=%#x}", rlimit.cur, rlimit.max);
        if (user_put(old_limit_addr, rlimit))
            return _EFAULT;
    }

    if (new_limit_addr != 0) {
        struct rlimit_ rlimit;
        if (user_get(new_limit_addr, rlimit))
            return _EFAULT;
        STRACE(" new={cur=%#x, max=%#x}", rlimit.cur, rlimit.max);
        int err = check_setrlimit(resource, rlimit);
        if (err < 0)
            return err;
        return rlimit_set(current, resource, rlimit);
    }
    return 0;
}

// [T-shellix-port-leak-probe] Mach-port accounting hooks for the embedding app.
//
// The real implementations live in the Minis app's Swift side
// (ResourceDiagnostics, exported via @_cdecl) and exist only when this
// translation unit is linked into that app. Weak no-op defaults here mean
// every other target — the standalone native/CLI build in particular — links
// without them; the strong Swift definitions override these when present.
//
// Same pattern and rationale as `restore_termios` in kernel/exit.c.
#if __APPLE__
__attribute__((weak)) void minis_diag_note_thread_port_acquired(void) {}
__attribute__((weak)) void minis_diag_note_thread_port_released(void) {}
#endif

struct rusage_ rusage_get_current() {
    // only the time fields are currently implemented
    struct rusage_ rusage = {};
#if __linux__
    struct rusage usage;
    int err = getrusage(RUSAGE_THREAD, &usage);
    assert(err == 0);
    rusage.utime.sec = usage.ru_utime.tv_sec;
    rusage.utime.usec = usage.ru_utime.tv_usec;
    rusage.stime.sec = usage.ru_stime.tv_sec;
    rusage.stime.usec = usage.ru_stime.tv_usec;
#elif __APPLE__
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    // [T-shellix-port-leak-probe] `mach_thread_self()` returns a SEND RIGHT that
    // the caller owns and must deallocate. This call site never did, and it is
    // reached from do_exit (exit.c:125) — i.e. exactly once per guest task
    // teardown, which is the shape the field data shows: port_count tracked
    // guestForks at a ratio of 1.000 over 93k forks.
    //
    // Deallocated below, and instrumented so the next run can PROVE the
    // accounting rather than infer it. The counters are read by the app's
    // ResourceDiagnostics sampler.
    mach_port_t self_thread = mach_thread_self();
    thread_info(self_thread, THREAD_BASIC_INFO, (thread_info_t) &info, &count);
    minis_diag_note_thread_port_acquired();
    if (mach_port_deallocate(mach_task_self(), self_thread) == KERN_SUCCESS)
        minis_diag_note_thread_port_released();
    rusage.utime.sec = info.user_time.seconds;
    rusage.utime.usec = info.user_time.microseconds;
    rusage.stime.sec = info.system_time.seconds;
    rusage.stime.usec = info.system_time.microseconds;
#endif
    return rusage;
}

static void timeval_add(struct timeval_ *dst, struct timeval_ *src) {
    dst->sec += src->sec;
    dst->usec += src->usec;
    if (dst->usec >= 1000000) {
        dst->usec -= 1000000;
        dst->sec++;
    }
}

void rusage_add(struct rusage_ *dst, struct rusage_ *src) {
    timeval_add(&dst->utime, &src->utime);
    timeval_add(&dst->stime, &src->stime);
    if (src->maxrss > dst->maxrss)
        dst->maxrss = src->maxrss;
}

static qword_t current_max_memory(void) {
    return (qword_t) current->mem->max_page_count * (PAGE_SIZE / 1024);
}

void rusage_note_memory(void) {
    struct rusage_ memory = {.maxrss = current_max_memory()};
    lock(&current->group->lock);
    rusage_add(&current->group->rusage, &memory);
    unlock(&current->group->lock);
}

// CPU time that another thread used. Must hold pids_lock, which keeps it from going away.
static bool thread_cpu_time(struct task *task, struct rusage_ *rusage) {
    *rusage = (struct rusage_) {};
    if (!task->has_cpu_thread)
        return false;
#if __APPLE__
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(pthread_mach_thread_np(task->cpu_thread), THREAD_BASIC_INFO, (thread_info_t) &info, &count) != KERN_SUCCESS)
        return false;
    rusage->utime = (struct timeval_) {info.user_time.seconds, info.user_time.microseconds};
    rusage->stime = (struct timeval_) {info.system_time.seconds, info.system_time.microseconds};
#else
    clockid_t clock;
    struct timespec time;
    if (pthread_getcpuclockid(task->cpu_thread, &clock) != 0 || clock_gettime(clock, &time) != 0)
        return false;
    rusage->utime = (struct timeval_) {time.tv_sec, time.tv_nsec / 1000};
#endif
    return true;
}

// Must hold pids_lock
static struct rusage_ group_rusage(struct tgroup *group) {
    lock(&group->lock);
    struct rusage_ total = group->rusage;
    struct task *task;
    list_for_each_entry(&group->threads, task, group_links) {
        struct rusage_ rusage;
        if (!task->rusage_counted && thread_cpu_time(task, &rusage))
            rusage_add(&total, &rusage);
    }
    unlock(&group->lock);
    return total;
}

struct rusage_ rusage_get_task(struct task *task) {
    if (task == current)
        return rusage_get_current();
    struct rusage_ rusage;
    thread_cpu_time(task, &rusage);
    return rusage;
}

struct rusage_ rusage_get_tgroup(struct tgroup *group) {
    return group_rusage(group);
}

static bool thread_is_running(struct task *task) {
#if __APPLE__
    if (task->has_cpu_thread) {
        thread_basic_info_data_t info;
        mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
        if (thread_info(pthread_mach_thread_np(task->cpu_thread), THREAD_BASIC_INFO, (thread_info_t) &info, &count) == KERN_SUCCESS)
            return info.run_state == TH_STATE_RUNNING;
    }
#endif
    return !task->blocking;
}

bool tgroup_is_running(struct tgroup *group) {
    struct task *task;
    list_for_each_entry(&group->threads, task, group_links) {
        if (task == current || thread_is_running(task))
            return true;
    }
    return false;
}

struct rusage_ rusage_get_group(void) {
    lock(&pids_lock);
    struct rusage_ rusage = group_rusage(current->group);
    unlock(&pids_lock);
    struct rusage_ memory = {.maxrss = current_max_memory()};
    rusage_add(&rusage, &memory);
    return rusage;
}

dword_t sys_getrusage(dword_t who, addr_t rusage_addr) {
    struct rusage_ rusage;
    switch (who) {
        case RUSAGE_SELF_:
            rusage = rusage_get_group();
            break;
        case RUSAGE_THREAD_:
            rusage = rusage_get_current();
            rusage.maxrss = current_max_memory();
            break;
        case RUSAGE_CHILDREN_:
            lock(&current->group->lock);
            rusage = current->group->children_rusage;
            unlock(&current->group->lock);
            break;
        default:
            return _EINVAL;
    }
    if (user_put(rusage_addr, rusage))
        return _EFAULT;
    return 0;
}

// Runs on the timer's thread with the timer's lock, and sets when it runs next. timer_free is called with pids_lock and
// takes the timer's lock, so this can't wait for pids_lock.
static void cpu_limit_check(void *data) {
    struct tgroup *group = data;
    struct timer *timer = group->cpu_timer;
    if (trylock(&pids_lock) != 0) {
        timer->interval = (struct timespec) {.tv_nsec = 5000000};
        return;
    }
    struct rusage_ used = group_rusage(group);
    uint64_t used_us = (used.utime.sec + used.stime.sec) * 1000000ull + used.utime.usec + used.stime.usec;
    uint64_t seconds = used_us / 1000000;
    lock(&group->lock);
    struct rlimit_ limit = group->limits[RLIMIT_CPU_];
    unlock(&group->lock);

    int sig = 0;
    if (limit.max != RLIM_INFINITY_ && seconds >= limit.max) {
        sig = SIGKILL_;
    } else if (limit.cur != RLIM_INFINITY_ && seconds >= limit.cur && seconds > group->cpu_warned) {
        // Again every second, like Linux does
        group->cpu_warned = seconds;
        sig = SIGXCPU_;
    }
    if (sig != 0) {
        struct task *task;
        list_for_each_entry(&group->threads, task, group_links) {
            if (!task->exiting && task->sighand != NULL) {
                send_signal(task, sig, SIGINFO_NIL);
                break;
            }
        }
    }
    unlock(&pids_lock);

    // The limit can't be reached earlier than with every core busy
    uint64_t next = limit.cur != RLIM_INFINITY_ && seconds < limit.cur ? limit.cur : seconds + 1;
    if (limit.max < next)
        next = limit.max;
    uint64_t wait_us = next * 1000000 > used_us ? (next * 1000000 - used_us) / sysconf(_SC_NPROCESSORS_ONLN) : 0;
    if (wait_us < 20000)
        wait_us = 20000;
    if (wait_us > 3600000000ull)
        wait_us = 3600000000ull;
    timer->interval = (struct timespec) {.tv_sec = wait_us / 1000000, .tv_nsec = wait_us % 1000000 * 1000};
}

void cpu_limit_start(struct tgroup *group) {
    lock(&group->lock);
    struct rlimit_ limit = group->limits[RLIMIT_CPU_];
    unlock(&group->lock);
    lock(&pids_lock);
    struct timer_spec spec = {};
    if (limit.cur != RLIM_INFINITY_ || limit.max != RLIM_INFINITY_) {
        spec.value.tv_nsec = spec.interval.tv_nsec = 20000000;
        if (group->cpu_timer == NULL)
            group->cpu_timer = timer_new(CLOCK_MONOTONIC, cpu_limit_check, group);
        group->cpu_warned = 0;
    }
    if (group->cpu_timer != NULL)
        timer_set(group->cpu_timer, spec, NULL);
    unlock(&pids_lock);
}

void cpu_limit_stop(struct tgroup *group) {
    if (group->cpu_timer != NULL)
        timer_free(group->cpu_timer);
    group->cpu_timer = NULL;
    if (group->cpu_itimer != NULL)
        timer_free(group->cpu_itimer);
    group->cpu_itimer = NULL;
}

// ITIMER_VIRTUAL counts user time, ITIMER_PROF user and system time
static uint64_t itimer_cpu_us(struct tgroup *group, int index) {
    struct rusage_ used = group_rusage(group);
    uint64_t us = used.utime.sec * 1000000ull + used.utime.usec;
    if (index == 1)
        us += used.stime.sec * 1000000ull + used.stime.usec;
    return us;
}

// Like cpu_limit_check: on the timer's thread, which can't wait for pids_lock
static void cpu_itimer_check(void *data) {
    struct tgroup *group = data;
    struct timer *timer = group->cpu_itimer;
    timer->interval = (struct timespec) {.tv_nsec = 5000000};
    if (trylock(&pids_lock) != 0)
        return;
    for (int index = 0; index < 2; index++) {
        if (group->cpu_itimer_next_us[index] == 0)
            continue;
        uint64_t used = itimer_cpu_us(group, index);
        if (used < group->cpu_itimer_next_us[index])
            continue;
        uint64_t interval = group->cpu_itimer_interval_us[index];
        if (interval == 0) {
            group->cpu_itimer_next_us[index] = 0;
        } else {
            while (group->cpu_itimer_next_us[index] <= used)
                group->cpu_itimer_next_us[index] += interval;
        }
        struct task *task;
        list_for_each_entry(&group->threads, task, group_links) {
            if (!task->exiting && task->sighand != NULL) {
                send_signal(task, index == 0 ? SIGVTALRM_ : SIGPROF_, (struct siginfo_) {.code = SI_KERNEL_});
                break;
            }
        }
    }
    unlock(&pids_lock);
}

static uint64_t timespec_us(struct timespec t) {
    return t.tv_sec * 1000000ull + (t.tv_nsec + 999) / 1000;
}
static struct timespec us_timespec(uint64_t us) {
    return (struct timespec) {.tv_sec = us / 1000000, .tv_nsec = us % 1000000 * 1000};
}

int cpu_itimer_set(struct tgroup *group, int which, struct timer_spec spec, struct timer_spec *old_spec) {
    int index = which == ITIMER_VIRTUAL_ ? 0 : 1;
    lock(&pids_lock);
    uint64_t used = itimer_cpu_us(group, index);
    if (old_spec != NULL) {
        uint64_t next = group->cpu_itimer_next_us[index];
        old_spec->value = us_timespec(next > used ? next - used : (next != 0 ? 1 : 0));
        old_spec->interval = us_timespec(group->cpu_itimer_interval_us[index]);
    }
    uint64_t value = timespec_us(spec.value);
    group->cpu_itimer_next_us[index] = value == 0 ? 0 : used + value;
    group->cpu_itimer_interval_us[index] = timespec_us(spec.interval);
    bool any = group->cpu_itimer_next_us[0] != 0 || group->cpu_itimer_next_us[1] != 0;
    if (any && group->cpu_itimer == NULL) {
        struct timer *timer = timer_new(CLOCK_MONOTONIC, cpu_itimer_check, group);
        if (IS_ERR(timer)) {
            unlock(&pids_lock);
            return PTR_ERR(timer);
        }
        group->cpu_itimer = timer;
    }
    if (group->cpu_itimer != NULL) {
        // checked every 5ms while one is set
        struct timer_spec check = {};
        if (any)
            check.value.tv_nsec = check.interval.tv_nsec = 5000000;
        timer_set(group->cpu_itimer, check, NULL);
    }
    unlock(&pids_lock);
    return 0;
}

struct timer_spec cpu_itimer_get(struct tgroup *group, int which) {
    int index = which == ITIMER_VIRTUAL_ ? 0 : 1;
    struct timer_spec spec = {};
    lock(&pids_lock);
    uint64_t next = group->cpu_itimer_next_us[index];
    if (next != 0) {
        uint64_t used = itimer_cpu_us(group, index);
        spec.value = us_timespec(next > used ? next - used : 1);
        spec.interval = us_timespec(group->cpu_itimer_interval_us[index]);
    }
    unlock(&pids_lock);
    return spec;
}

ssize_t fsize_limit(off_t_ offset, size_t size) {
    if (current == NULL || size == 0)
        return size;
    rlim_t_ limit = current->group->limits[RLIMIT_FSIZE_].cur; // without the lock, because it's for every write
    if (limit == RLIM_INFINITY_ || offset < 0 || (rlim_t_) offset + size <= limit)
        return size;
    if ((rlim_t_) offset >= limit) {
        send_signal(current, SIGXFSZ_, SIGINFO_NIL);
        return _EFBIG;
    }
    return limit - offset;
}

int_t sys_sched_getaffinity(pid_t_ pid, dword_t cpusetsize, addr_t cpuset_addr) {
    STRACE("sched_getaffinity(%d, %d, %#x)", pid, cpusetsize, cpuset_addr);
    if (pid != 0) {
        lock(&pids_lock);
        struct task *task = pid_get_task(pid);
        unlock(&pids_lock);
        if (task == NULL)
            return _ESRCH;
    }

    unsigned cpus = sysconf(_SC_NPROCESSORS_ONLN);
    { const char *e = getenv("SHELLIX_FAKE_NCPU"); if (e) { int n = atoi(e); if (n > 0) cpus = n; } }
    char cpuset[cpus / 8 + 1];
    if (cpusetsize < sizeof(cpuset))
        return _EINVAL;
    memset(cpuset, 0, sizeof(cpuset));
    for (unsigned i = 0; i < cpus; i++)
        bit_set(i, cpuset);
    if (user_write(cpuset_addr, cpuset, sizeof(cpuset)))
        return _EFAULT;
    // return the number of bytes written
    return sizeof(cpuset);
}
dword_t sys_getcpu(addr_t cpu_addr, addr_t node_addr) {
    STRACE("getcpu(%#x, %#x)", cpu_addr, node_addr);
    dword_t cpu = 0, node = 0;
#if __APPLE__
    size_t number;
    if (pthread_cpu_number_np(&number) == 0)
        cpu = (dword_t) number;
#endif
    if (cpu_addr != 0 && user_put(cpu_addr, cpu))
        return _EFAULT;
    if (node_addr != 0 && user_put(node_addr, node))
        return _EFAULT;
    return 0;
}

int_t sys_sched_setaffinity(pid_t_ UNUSED(pid), dword_t UNUSED(cpusetsize), addr_t UNUSED(cpuset_addr)) {
    // affinity isn't supported: accept it and ignore it
    return 0;
}

#define PRIO_PROCESS_ 0
#define PRIO_PGRP_ 1
#define PRIO_USER_ 2

static bool priority_matches(struct task *task, int which, dword_t who) {
    switch (which) {
        case PRIO_PROCESS_: return task->pid == (pid_t_) who;
        case PRIO_PGRP_: return task->group->pgid == (pid_t_) who;
        default: return task->uid == who;
    }
}

static int set_nice(struct task *task, int nice) {
    if (!superuser() && current->euid != task->uid && current->euid != task->euid)
        return _EPERM;
    if (nice < task->nice && !superuser()) {
        rlim_t_ limit = task->group->limits[RLIMIT_NICE_].cur;
        if (limit != RLIM_INFINITY_ && nice < 20 - (sqword_t) limit)
            return _EACCES;
    }
    task->nice = nice;
    return 0;
}

// Returns the lowest nice value of what matches if set is NULL
static int_t do_priority(int_t which, pid_t_ who, const int *set, int *lowest) {
    if (which < PRIO_PROCESS_ || which > PRIO_USER_)
        return _EINVAL;
    lock(&pids_lock);
    if (who == 0)
        who = which == PRIO_PROCESS_ ? current->pid : which == PRIO_PGRP_ ? current->group->pgid : (pid_t_) current->uid;
    int_t res = _ESRCH;
    *lowest = 19;
    for (pid_t_ pid = which == PRIO_PROCESS_ ? who : 1; pid > 0 && pid <= MAX_PID; pid++) {
        struct task *task = pid_get_task(pid);
        if (task != NULL && !task->exiting && priority_matches(task, which, who)) {
            int err = set != NULL ? set_nice(task, *set) : 0;
            if (res == _ESRCH || err < 0)
                res = err;
            if (task->nice < *lowest)
                *lowest = task->nice;
        }
        if (which == PRIO_PROCESS_)
            break;
    }
    unlock(&pids_lock);
    return res;
}

// The nice value is remembered and passed on, but it doesn't change how much CPU time a program gets
int_t sys_getpriority(int_t which, pid_t_ who) {
    STRACE("getpriority(%d, %d)", which, who);
    int nice;
    int_t err = do_priority(which, who, NULL, &nice);
    return err < 0 ? err : 20 - nice; // so it's never negative
}
int_t sys_setpriority(int_t which, pid_t_ who, int_t prio) {
    STRACE("setpriority(%d, %d, %d)", which, who, prio);
    int nice = prio < -20 ? -20 : prio > 19 ? 19 : prio, lowest;
    return do_priority(which, who, &nice, &lowest);
}

// realtime scheduling stubs
int_t sys_sched_getparam(pid_t_ UNUSED(pid), addr_t param_addr) {
    int_t sched_priority = 0;
    if (user_put(param_addr, sched_priority))
        return _EFAULT;
    return 0;
}
#define SCHED_OTHER_ 0
int_t sys_sched_getscheduler(pid_t_ UNUSED(pid)) {
    return SCHED_OTHER_;
}
// iOS decides how the CPU is shared, so every policy is accepted and runs like
// SCHED_OTHER. The real-time ones need root, like on Linux.
int_t sys_sched_setscheduler(pid_t_ UNUSED(pid), int_t policy, addr_t param_addr) {
    policy &= ~0x40000000; // SCHED_RESET_ON_FORK
    int_t sched_priority;
    if (user_get(param_addr, sched_priority))
        return _EFAULT;
    switch (policy) {
        case 0: case 3: case 5: // OTHER, BATCH, IDLE
            return sched_priority == 0 ? 0 : _EINVAL;
        case 1: case 2: // FIFO, RR
            if (sched_priority < 1 || sched_priority > 99)
                return _EINVAL;
            return current->euid == 0 ? 0 : _EPERM;
        default:
            return _EINVAL;
    }
}

// The same ranges as Linux: 1 to 99 for SCHED_FIFO and SCHED_RR, and 0 for
// SCHED_OTHER, SCHED_BATCH, SCHED_IDLE and SCHED_DEADLINE.
int_t sys_sched_get_priority_max(int_t policy) {
    STRACE("sched_get_priority_max(%d)", policy);
    switch (policy) {
        case 1: case 2: return 99;
        case 0: case 3: case 5: case 6: return 0;
        default: return _EINVAL;
    }
}
int_t sys_sched_get_priority_min(int_t policy) {
    STRACE("sched_get_priority_min(%d)", policy);
    switch (policy) {
        case 1: case 2: return 1;
        case 0: case 3: case 5: case 6: return 0;
        default: return _EINVAL;
    }
}

int_t sys_ioprio_get(int_t UNUSED(which), int_t UNUSED(who), int_t UNUSED(ioprio)) {
    return 0;
}
int_t sys_ioprio_set(int_t UNUSED(which), int_t UNUSED(who), int_t UNUSED(ioprio)) {
    return 0;
}

int_t sys_sched_setparam(pid_t_ UNUSED(pid), addr_t param_addr) {
    int_t sched_priority;
    if (user_get(param_addr, sched_priority))
        return _EFAULT;
    return sched_priority == 0 ? 0 : _EINVAL;
}
int_t sys_sched_rr_get_interval(pid_t_ pid, addr_t interval_addr) {
    STRACE("sched_rr_get_interval(%d, %#llx)", pid, (long long) interval_addr);
    if (pid < 0)
        return _EINVAL;
    struct timespec_ interval = {.nsec = 4000000};
    return user_put(interval_addr, interval) ? _EFAULT : 0;
}

struct sched_attr_ {
    dword_t size, policy;
    qword_t flags;
    int_t nice;
    dword_t priority;
    qword_t runtime, deadline, period;
};
int_t sys_sched_getattr(pid_t_ pid, addr_t attr_addr, dword_t size, dword_t flags) {
    STRACE("sched_getattr(%d, %#llx, %d, %d)", pid, (long long) attr_addr, size, flags);
    struct sched_attr_ attr = {.size = sizeof(attr), .policy = SCHED_OTHER_};
    if (pid < 0 || flags != 0 || size < sizeof(attr))
        return _EINVAL;
    int err = do_priority(PRIO_PROCESS_, pid, NULL, &attr.nice);
    if (err < 0)
        return err;
    return user_put(attr_addr, attr) ? _EFAULT : 0;
}
int_t sys_sched_setattr(pid_t_ pid, addr_t attr_addr, dword_t flags) {
    STRACE("sched_setattr(%d, %#llx, %d)", pid, (long long) attr_addr, flags);
    struct sched_attr_ attr;
    if (user_get(attr_addr, attr))
        return _EFAULT;
    // SCHED_BATCH and SCHED_IDLE are hints
    if (pid < 0 || flags != 0 || attr.priority != 0)
        return _EINVAL;
    if (attr.policy != SCHED_OTHER_ && attr.policy != 3 && attr.policy != 5)
        return _EPERM;
    int nice = attr.nice < -20 ? -20 : attr.nice > 19 ? 19 : attr.nice, lowest;
    return do_priority(PRIO_PROCESS_, pid, &nice, &lowest);
}
