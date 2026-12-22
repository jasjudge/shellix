#ifndef RESOURCE_H
#define RESOURCE_H
#include "kernel/time.h"

typedef qword_t rlim_t_;
typedef dword_t rlim32_t_;
#define RLIM_INFINITY_ ((rlim_t_) -1)

struct rlimit_ {
    rlim_t_ cur;
    rlim_t_ max;
};

struct rlimit32_ {
    rlim32_t_ cur;
    rlim32_t_ max;
};

#define RLIMIT_CPU_ 0
#define RLIMIT_FSIZE_ 1
#define RLIMIT_DATA_ 2
#define RLIMIT_STACK_ 3
#define RLIMIT_CORE_ 4
#define RLIMIT_RSS_ 5
#define RLIMIT_NPROC_ 6
#define RLIMIT_NOFILE_ 7
#define RLIMIT_MEMLOCK_ 8
#define RLIMIT_AS_ 9
#define RLIMIT_LOCKS_ 10
#define RLIMIT_SIGPENDING_ 11
#define RLIMIT_MSGQUEUE_ 12
#define RLIMIT_NICE_ 13
#define RLIMIT_RTPRIO_ 14
#define RLIMIT_RTTIME_ 15
#define RLIMIT_NLIMITS_ 16

dword_t sys_getrlimit32(dword_t resource, addr_t rlim_addr);
dword_t sys_setrlimit32(dword_t resource, addr_t rlim_addr);
dword_t sys_getrlimit64(dword_t resource, addr_t rlim_addr);
dword_t sys_setrlimit64(dword_t resource, addr_t rlim_addr);
dword_t sys_prlimit64(pid_t_ pid, dword_t resource, addr_t new_limit_addr, addr_t old_limit_addr);
dword_t sys_old_getrlimit32(dword_t resource, addr_t rlim_addr);

rlim_t_ rlimit(int resource);

struct tgroup;
// Starts watching the CPU time if there's a limit for it
void cpu_limit_start(struct tgroup *group);
void cpu_limit_stop(struct tgroup *group); // with pids_lock
// ITIMER_VIRTUAL and ITIMER_PROF. Without pids_lock or group->lock.
struct timer_spec;
int cpu_itimer_set(struct tgroup *group, int which, struct timer_spec spec, struct timer_spec *old_spec);
struct timer_spec cpu_itimer_get(struct tgroup *group, int which);
// Checks RLIMIT_FSIZE. Returns how much of size can be written at this position, or an error after sending SIGXFSZ.
ssize_t fsize_limit(off_t_ offset, size_t size);

struct rusage_ {
    struct timeval_ utime;
    struct timeval_ stime;
    qword_t maxrss;
    qword_t ixrss;
    qword_t idrss;
    qword_t isrss;
    qword_t minflt;
    qword_t majflt;
    qword_t nswap;
    qword_t inblock;
    qword_t oublock;
    qword_t msgsnd;
    qword_t msgrcv;
    qword_t nsignals;
    qword_t nvcsw;
    qword_t nivcsw;
};
_Static_assert(sizeof(struct rusage_) == 144, "struct rusage");

struct rusage_ rusage_get_current(void);
void rusage_add(struct rusage_ *dst, struct rusage_ *src);
// Remembers how much memory the process used, before it's freed
void rusage_note_memory(void);
// Of all threads of this process
struct rusage_ rusage_get_group(void);
// Of all threads of another process. Must hold pids_lock, and not group->lock.
struct rusage_ rusage_get_tgroup(struct tgroup *group);
// CPU time of one thread. Must hold pids_lock.
struct rusage_ rusage_get_task(struct task *task);
// Whether any thread of the process is on a CPU or waiting for one, rather
// than sleeping. Must hold pids_lock.
bool tgroup_is_running(struct tgroup *group);
#define RUSAGE_SELF_ 0
#define RUSAGE_THREAD_ 1
#define RUSAGE_CHILDREN_ -1
dword_t sys_getrusage(dword_t who, addr_t rusage_addr);

int_t sys_sched_getaffinity(pid_t_ pid, dword_t cpusetsize, addr_t cpuset_addr);
int_t sys_sched_setaffinity(pid_t_ pid, dword_t cpusetsize, addr_t cpuset_addr);
int_t sys_getpriority(int_t which, pid_t_ who);
int_t sys_setpriority(int_t which, pid_t_ who, int_t prio);

int_t sys_sched_getparam(pid_t_ pid, addr_t param_addr);
int_t sys_sched_getscheduler(pid_t_ UNUSED(pid));
int_t sys_sched_setscheduler(pid_t_ UNUSED(pid), int_t policy, addr_t param_addr);
int_t sys_sched_get_priority_max(int_t policy);
int_t sys_sched_get_priority_min(int_t policy);

int_t sys_ioprio_set(int_t UNUSED(which), int_t UNUSED(who), int_t UNUSED(ioprio));
int_t sys_ioprio_get(int_t UNUSED(which), int_t UNUSED(who), int_t UNUSED(ioprio));

#endif
