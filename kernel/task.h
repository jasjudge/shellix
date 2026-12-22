#ifndef TASK_H
#define TASK_H

#include <pthread.h>
#include "emu/cpu.h"
#include "kernel/mm.h"
#include "kernel/fs.h"
#include "kernel/signal.h"
#include "kernel/resource.h"
#include "fs/sockrestart.h"
#include "util/list.h"
#include "util/timer.h"
#include "util/sync.h"

// everything here is private to the thread executing this task and needs no
// locking, unless otherwise specified
struct task {
    struct cpu_state cpu;
    struct mm *mm; // locked by general_lock
    struct mem *mem; // pointer to mm.mem, for convenience
    pthread_t thread;
    uint64_t threadid;

    struct tgroup *group; // immutable
    struct list group_links;
    pid_t_ pid, tgid; // immutable
    uid_t_ uid, gid;
    uid_t_ euid, egid;
    uid_t_ suid, sgid;
#define MAX_GROUPS 32
    unsigned ngroups;
    uid_t_ groups[MAX_GROUPS];
    char comm[16] __strncpy_safe; // locked by general_lock
    bool did_exec; // for that one annoying setsid edge case
    bool undumpable; // prctl(PR_SET_DUMPABLE, 0); inherited by fork, cleared by exec
    int nice; // only remembered, iOS decides what runs
    // Set by the thread itself when it starts, so others can ask how much CPU time it used. Locked by pids_lock.
    pthread_t cpu_thread;
    bool has_cpu_thread;
    bool rusage_counted; // in group->rusage, locked by group->lock
    bool no_new_privs; // setuid and setgid don't do anything
    struct seccomp_filter *seccomp;

    struct fdtable *files;
    struct fs_info *fs;

    // locked by sighand->lock
    struct sighand *sighand;
    sigset_t_ blocked;
    sigset_t_ pending;
    sigset_t_ waiting; // if nonzero, an ongoing call to sigtimedwait is waiting on these
    struct list queue;
    cond_t pause; // please don't signal this
    // private
    sigset_t_ saved_mask;
    bool has_saved_mask;
    // the stack to run signal handlers on, only used by this thread
    addr_t altstack;
    dword_t altstack_size;

    // Set when thread is in a blocking syscall (futex_wait, poll_wait, etc.)
    // Used for deadlock detection: if all threads are blocking, it's a hang.
    bool blocking;
    // Per-thread pipe for futex_wait wakeup (reused across calls to avoid
    // pipe creation overhead in Go runtime spin loops)
    int futex_pipe[2]; // [0]=read, [1]=write; -1 if not yet created

    struct {
        // Locks all ptrace-related things
        lock_t lock;
        cond_t cond;

        bool traced;
        bool stopped;
        // Wait status of a stop the tracer hasn't seen yet (signal number, and
        // event << 8), or 0
        int signal;
        struct siginfo_ info;
        int stop_kind; // PTRACE_STOP_*
        int resume_signal; // signal the tracer passed when resuming
        bool syscall_stops; // resumed with PTRACE_SYSCALL
        bool exit_reported; // PTRACE_EVENT_EXIT stop already done
        dword_t options;
        qword_t message; // for PTRACE_GETEVENTMSG
        int syscall_nr; // the tracer can change it at the entry stop
        struct rusage_ rusage; // CPU time used when it stopped, for wait

        // locked by pids_lock
        struct task *tracer;
        struct list tracee_link; // in tracer->tracees
    } ptrace;
    // Tasks traced by this one, and exits of tracees that aren't its
    // children (struct ptrace_exit). Locked by pids_lock.
    struct list tracees;
    struct list ptrace_exits;

    // locked by pids_lock
    struct task *parent;
    struct list children;
    struct list siblings;

    addr_t clear_tid;
    addr_t robust_list;
    int_t parent_death_signal; // sent when the parent exits, 0 for none

    // SA_RESTART support: on each syscall entry we snapshot the number and the
    // first arg (x0/ebx), which the return value overwrites. If the syscall is
    // interrupted (returns EINTR) and a signal with SA_RESTART is then
    // delivered, receive_signals rewinds PC to the syscall instruction and
    // restores the original first arg so the syscall re-executes — matching
    // Linux. Without it, JSC's SIGPWR-based GC safepoint handshake (which
    // registers SA_RESTART) livelocks on a futex that keeps returning EINTR.
    unsigned syscall_restart_num;
    uint64_t syscall_restart_arg0;
    uint64_t syscall_restart_pc; // cpu.pc at syscall entry (== svc_addr+4); the
                                 // SA_RESTART rewind only fires when cpu.pc still
                                 // equals this, so a stale syscall_restartable
                                 // flag can't corrupt PC on a later interrupt.
    bool syscall_restartable; // this syscall returned EINTR and may restart
    // Any system call that returned EINTR, fast path included. If no handler
    // runs for the signals that interrupted it (a stop and continue, say), it
    // continues as if nothing happened, like on Linux.
    bool syscall_interrupted;
    bool signal_handler_ran; // receive_signals set up a handler's frame
    // An interrupted relative sleep: restart_syscall sleeps until this
    // CLOCK_MONOTONIC time instead of starting the full time again.
    bool restart_sleep;
    struct timespec restart_deadline;
    // An interrupted FUTEX_WAIT with a timeout, which Linux also continues
    // until the time it would have ended (futex_wait_restart), through
    // restart_syscall with these, and restart_deadline
    bool restart_futex;
    addr_t restart_futex_addr;
    dword_t restart_futex_val;

    // locked by pids_lock
    dword_t exit_code;
    bool zombie;
    bool exiting;
    // [T-shellix-mm-leak-refcount-handoff] Set by the do_exit_group safety valve
    // when it orphans a thread stuck in an uninterruptible host syscall: the
    // valve can't mm_release() now (the thread may still hold mem->lock inside
    // user_write → UAF, see T-shellix-mem-uaf-user-write), so it hands the release
    // off to this thread's own pthread cleanup handler, which runs only after
    // the thread has left the read_wrlock critical section. Prevents the mm
    // (whole guest address space) from leaking forever when the thread never
    // re-enters do_exit(). Cleared once released so it never double-frees.
    bool mm_release_deferred;
    // [T-shellix-exit-valve-progress] Set by the thread itself on entering
    // do_exit, before it queues for pids_lock. do_exit_group's safety valve
    // reads it to tell a thread that is already exiting (merely waiting its
    // turn for the lock) from one stuck elsewhere.
    _Atomic bool exit_started;

    // this structure is allocated on the stack of the parent's clone() call
    struct vfork_info {
        bool done;
        cond_t cond;
        lock_t lock;
    } *vfork;
    int exit_signal;

    // lock for anything that needs locking but is not covered by some other lock
    // specifically: comm, mm
    lock_t general_lock;

    // [T-shellix-fork-rate] How hard THIS task has been forking lately: an
    // exponentially weighted forks-per-second with a 1 s time constant, only
    // ever touched by the task itself inside sys_clone. A fresh shell doing a
    // handful of forks (a tool call) stays "light" and bypasses the global
    // fork-rate governor; the looping shells of a fork storm do not.
    uint64_t fork_rate_last_ns;
    double fork_rate_ewma;

    struct task_sockrestart sockrestart;

    // current condition/lock, so it can be notified in case of a signal
    cond_t *waiting_cond;
    lock_t *waiting_lock;
    lock_t waiting_cond_lock;
};

// current will always give the process that is currently executing
// if I have to stop using __thread, current will become a macro
extern __thread struct task *current;

static inline void task_set_mm(struct task *task, struct mm *mm) {
    task->mm = mm;
    task->mem = &task->mm->mem;
    task->cpu.mmu = &task->mem->mmu;
}

// Creates a new process, initializes most fields from the parent. Specify
// parent as NULL to create the init process. Returns NULL if out of memory.
// Ends with an underscore because there's a mach function by the same name
struct task *task_create_(struct task *parent);
// Removes the process from the process table and frees it. Must be called with pids_lock.
void task_destroy(struct task *task);

// misc
void vfork_notify(struct task *task);
pid_t_ task_setsid(struct task *task);
void task_leave_session(struct task *task);

// Each one is its own allocation, given to its timer's thread, so it never
// moves and isn't inside memory that's freed while the timer can still fire.
struct posix_timer {
    struct timer *timer;
    int_t timer_id;
    struct tgroup *tgroup; // NULL for SIGEV_NONE; only compared, never followed
    pid_t_ thread_pid;
    int_t signal;
    union sigval_ sig_value;
    _Atomic bool deleting; // see posix_timer_callback
    // CPU-time clocks: a host timer checks every 5ms how much has been used
    int cpu_clock; // 0, CLOCK_PROCESS_CPUTIME_ID_ or CLOCK_THREAD_CPUTIME_ID_
    pid_t_ cpu_tid;
    _Atomic uint64_t cpu_next_us, cpu_interval_us;
};
// Stops and frees all of a process's POSIX timers, when it ends or execs
void posix_timers_delete_all(struct tgroup *group);
// Remembers the overrun of a timer signal that was just taken off the queue
struct siginfo_;
void posix_timer_note_received(struct task *task, const struct siginfo_ *info);

// struct thread_group is way too long to type comfortably
struct tgroup {
    struct list threads; // locked by pids_lock, by majority vote
    struct task *leader; // immutable
    struct rusage_ rusage; // of threads that exited

    // locked by pids_lock
    pid_t_ sid, pgid;
    struct list session;
    struct list pgroup;

    bool stopped;
    // PR_SET_CHILD_SUBREAPER: orphaned descendants come here, not to init.
    // Not inherited by fork. Locked by pids_lock.
    bool child_subreaper;
    bool continued; // and no parent has waited for that yet
    bool tell_continued; // the parent has to be told
    cond_t stopped_cond;

    struct tty *tty;
    struct timer *itimer;
    // POSIX timers, by id. Grows up to RLIMIT_SIGPENDING. Locked by
    // posix_timers_lock, which is taken before a timer's own lock (a timer's
    // callback takes pids_lock and group->lock, so it can't be group->lock).
    lock_t posix_timers_lock;
    struct posix_timer **posix_timers;
    unsigned posix_timers_size;
    // timer id << 32 | overrun of the last signal received from it, for
    // timer_getoverrun; written when the signal is taken off the queue
#define TIMER_OVERRUN_SLOTS 64
    _Atomic uint64_t timer_overrun[TIMER_OVERRUN_SLOTS];

    struct rlimit_ limits[RLIMIT_NLIMITS_];
    struct timer *cpu_timer; // enforces RLIMIT_CPU, locked by pids_lock
    // ITIMER_VIRTUAL and ITIMER_PROF, in microseconds of the process's CPU
    // time (user only, and user + system): when each fires next (0 = off) and
    // how often after that. Locked by pids_lock.
    struct timer *cpu_itimer;
    uint64_t cpu_itimer_next_us[2];
    uint64_t cpu_itimer_interval_us[2];
    rlim_t_ cpu_warned; // seconds that SIGXCPU was sent at
    int oom_score_adj; // only there to be read back, iOS decides itself

    // From https://twitter.com/tblodt/status/957706819236904960
    // > there are two distinct ways for a p̶r̶o̶c̶e̶s̶s̶ thread group to exit:
    // > 
    // > - each thread calls exit
    // > wait will return the exit code for the group leader
    // > 
    // > - any thread calls exit_group
    // > the SIGNAL_GROUP_EXIT flag will be set and wait will return the status passed to exit_group
    //
    // TODO locking
    bool doing_group_exit;
    dword_t group_exit_code;

    struct rusage_ children_rusage;
    struct timespec start_time; // CLOCK_REALTIME when the process was made, for /proc/<pid>/stat
    cond_t child_exit;

    dword_t personality;

    // Monotonically increasing syscall counter for deadlock detection.
    atomic_uint syscall_count;

    // for everything in this struct not locked by something else
    lock_t lock;
};

static inline bool task_is_leader(struct task *task) {
    return task->group->leader == task;
}

// [T-shellix-leaked-thread-poll] True once do_exit_group's safety valve has given
// up on this thread (it sets `exiting` and unlinks it from the group), or once
// task_destroy has zeroed the struct under it (group == NULL). Such a thread's
// group, sighand and files are gone or about to be freed, so a wait loop that
// wakes up must leave before touching any of them: return to the syscall
// dispatcher, whose post-syscall guard (calls.c) pthread_exits the thread.
// Only valid for `current`: no other thread may be leaked while it runs.
static inline bool task_orphaned(struct task *task) {
    return task->exiting || task->group == NULL;
}

struct pid {
    dword_t id;
    struct task *task;
    struct list session;
    struct list pgroup;
};

// synchronizes obtaining a pointer to a task and freeing that task
extern lock_t pids_lock;
// these functions must be called with pids_lock
struct pid *pid_get(dword_t pid);
struct task *pid_get_task(dword_t pid);
struct task *pid_get_task_zombie(dword_t id); // don't return null if the task exists as a zombie

#define MAX_PID (1 << 15) // oughta be enough

// [T-shellix-cpu-top] Successful fork/clone count (kernel/fork.c), for host diagnostics.
extern _Atomic uint64_t shellix_guest_forks;

// [T-shellix-freeze-watch] Lock-free progress counters for the host's freeze
// detector (kernel/freeze_watch.h): every completed syscall, and guest
// processes (thread groups) created and not yet reaped. Relaxed atomics only;
// readers must never need a kernel lock to see them.
extern _Atomic uint64_t shellix_guest_syscalls;
extern _Atomic int64_t shellix_live_guest_procs;

// [T-shellix-fork-rate] Global fork-rate governor: a token bucket that every
// non-thread clone() draws from. When it is empty, heavy forkers sleep until
// their token arrives (never denied, only delayed); light forkers (see
// task->fork_rate_ewma) go through. per_sec == 0 turns it off. The host sets
// the rate from thermal state; the CLI reads SHELLIX_FORK_RATE=per_sec[,burst].
void shellix_set_fork_rate_limit(unsigned per_sec, unsigned burst);
void shellix_fork_rate_stats(uint64_t *throttled, uint64_t *bypassed, uint64_t *sleep_ns);

// TODO document
// Starts the task's thread. Returns 0, or a negative guest errno (_EAGAIN when
// the host is out of thread resources) -- callers must not assume success.
__attribute__((warn_unused_result))
int task_start(struct task *task);
void task_run_current(void);

extern void (*exit_hook)(struct task *task, int code);

typedef int (*shellix_timer_tick_hook_t)(void);
void shellix_set_timer_tick_hook(shellix_timer_tick_hook_t hook);

// [fork-guard] Called in sys_clone before a new task is created.
// Return 0 to allow the fork, or a negative errno (e.g. _EAGAIN) to deny it;
// the value is returned to the guest verbatim and no task is created.
// Set with shellix_set_fork_guard(); pass NULL to remove. Thread-safe via atomic store.
// The callback runs on the forking thread and must not allocate or take kernel locks.
typedef int (*shellix_fork_guard_t)(void);
void shellix_set_fork_guard(shellix_fork_guard_t guard);

#define superuser() (current != NULL && current->euid == 0)

// Update the thread name to match the current task, in the format "comm-pid".
// Will ensure that the -pid part always fits, then will fit as much of comm as possible.
void update_thread_name(void);

#endif
