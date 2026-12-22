#include <sys/mman.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include "kernel/memory.h"
#include "kernel/calls.h"
#include "kernel/mm.h"
#include "fs/proc.h"
#include "fs/fd.h"
#include "fs/real.h"
#include "fs/tty.h"
#include "kernel/fs.h"
#include "kernel/vdso.h"
#include "util/sync.h"
#include "util/timer.h"
#include "platform/platform.h"

static void proc_pid_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "%d", entry->pid);
}

static struct task *proc_get_task(struct proc_entry *entry) {
    lock(&pids_lock);
    struct task *task = pid_get_task(entry->pid);
    // Also reject tasks that are mid-exit: sighand/group may already be freed.
    if (task != NULL && (task->exiting || task->sighand == NULL || task->group == NULL))
        task = NULL;
    if (task == NULL)
        unlock(&pids_lock);
    return task;
}
static void proc_put_task(struct task *UNUSED(task)) {
    unlock(&pids_lock);
}


static void entry_pages(struct proc_entry *entry, unsigned long *total, unsigned long *resident, unsigned long *shared);

// Clock ticks (USER_HZ, 100 a second), what /proc uses for times
static unsigned long timeval_ticks(struct timeval_ t) {
    return (unsigned long) t.sec * 100 + t.usec / 10000;
}

// R, S, T or Z, as in /proc/<pid>/stat. Must hold pids_lock.
static char task_state(struct task *task) {
    if (task->zombie)
        return 'Z';
    if (task->ptrace.stopped)
        return 't';
    if (task->group->stopped)
        return 'T';
    return tgroup_is_running(task->group) ? 'R' : 'S';
}

// `thread`: /proc/PID/task/TID/stat, with the CPU time of that thread only.
// Everywhere else the times are the whole process's, like on Linux.
static int stat_show(struct proc_entry *entry, struct proc_data *buf, bool thread) {
    unsigned long total_pages, resident_pages, shared_pages;
    entry_pages(entry, &total_pages, &resident_pages, &shared_pages);
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    // these take the locks they need, so before the ones below
    char state = task_state(task);
    struct rusage_ rusage = thread ? rusage_get_task(task) : rusage_get_tgroup(task->group);
    lock(&task->general_lock);
    lock(&task->group->lock);
    lock(&task->sighand->lock);
    struct rusage_ children = thread ? (struct rusage_) {} : task->group->children_rusage;

    proc_printf(buf, "%d ", task->pid);
    proc_printf(buf, "(%.16s) ", task->comm);
    proc_printf(buf, "%c ", state);
    proc_printf(buf, "%d ", task->parent ? task->parent->pid : 0);
    proc_printf(buf, "%d ", task->group->pgid);
    proc_printf(buf, "%d ", task->group->sid);
    struct tty *tty = task->group->tty;
    proc_printf(buf, "%d ", tty ? dev_make(tty->driver->major, tty->num) : 0);
    proc_printf(buf, "%d ", tty ? tty->fg_group : 0);
    proc_printf(buf, "%u ", 0); // flags

    // page faults (no data available)
    proc_printf(buf, "%lu ", 0l); // minor faults
    proc_printf(buf, "%lu ", 0l); // children minor faults
    proc_printf(buf, "%lu ", 0l); // major faults
    proc_printf(buf, "%lu ", 0l); // children major faults

    proc_printf(buf, "%lu ", timeval_ticks(rusage.utime)); // user time
    proc_printf(buf, "%lu ", timeval_ticks(rusage.stime)); // system time
    proc_printf(buf, "%ld ", (long) timeval_ticks(children.utime)); // children user time
    proc_printf(buf, "%ld ", (long) timeval_ticks(children.stime)); // children system time

    proc_printf(buf, "%ld ", 20l + task->nice); // priority
    proc_printf(buf, "%ld ", (long) task->nice);
    proc_printf(buf, "%ld ", list_size(&task->group->threads));
    proc_printf(buf, "%ld ", 0l); // itimer value (deprecated, always 0)
    // ticks after boot when the process started, on the same clock as /proc/uptime
    struct uptime_info uptime = get_uptime();
    struct timespec now = timespec_now(CLOCK_REALTIME);
    long long boot_sec = (long long) now.tv_sec - (long long) uptime.uptime_ticks;
    long long start_ticks = ((long long) task->group->start_time.tv_sec - boot_sec) * 100 +
        task->group->start_time.tv_nsec / 10000000;
    proc_printf(buf, "%lld ", start_ticks < 0 ? 0ll : start_ticks);

    proc_printf(buf, "%lu ", total_pages * PAGE_SIZE); // vsize, in bytes
    proc_printf(buf, "%ld ", (long) resident_pages); // rss, in pages
    proc_printf(buf, "%lu ", (unsigned long) RLIM_INFINITY_); // rss limit

    // fields that are only meaningful to a debugger
    proc_printf(buf, "%lu ", 0l); // startcode
    proc_printf(buf, "%lu ", 0l); // endcode
    proc_printf(buf, "%lu ", task->mm ? task->mm->stack_start : 0);
    proc_printf(buf, "%lu ", 0l); // kstkesp
    proc_printf(buf, "%lu ", 0l); // kstkeip

    proc_printf(buf, "%lu ", (unsigned long) task->pending & 0xffffffff);
    proc_printf(buf, "%lu ", (unsigned long) task->blocked & 0xffffffff);
    uint32_t ignored = 0;
    uint32_t caught = 0;
    for (int i = 0; i < 32; i++) {
        if (task->sighand->action[i].handler == SIG_IGN_)
            ignored |= 1l << i;
        else if (task->sighand->action[i].handler != SIG_DFL_)
            caught |= 1l << i;
    }
    proc_printf(buf, "%lu ", (unsigned long) ignored);
    proc_printf(buf, "%lu ", (unsigned long) caught);

    proc_printf(buf, "%lu ", 0l); // wchan (not tracked)
    proc_printf(buf, "%lu ", 0l); // nswap
    proc_printf(buf, "%lu ", 0l); // cnswap
    proc_printf(buf, "%d ", task->exit_signal);
    proc_printf(buf, "%d", 0); // processor
    // that's enough for now
    proc_printf(buf, "\n");

    unlock(&task->sighand->lock);
    unlock(&task->group->lock);
    unlock(&task->general_lock);
    proc_put_task(task);
    return 0;
}
static int proc_pid_stat_show(struct proc_entry *entry, struct proc_data *buf) {
    return stat_show(entry, buf, false);
}
static int proc_tid_stat_show(struct proc_entry *entry, struct proc_data *buf) {
    return stat_show(entry, buf, true);
}

// A run of guest pages that sit next to each other in the app's memory, whose
// residency is asked of the host in one go.
struct rss_run {
    char *start; // host address of the first page, NULL if none
    unsigned long pages;
    bool shared;
};
#define RSS_RUN_MAX 1024 // guest pages

// Adds how many pages of the run are really in memory. Guest memory is the
// app's own memory, so mincore tells which pages were ever touched: reserved
// but unused memory, which is most of what big programs map, isn't counted.
static void rss_run_flush(struct rss_run *run, unsigned long *resident, unsigned long *shared) {
    if (run->start == NULL)
        return;
    static long host_page;
    if (host_page == 0)
        host_page = sysconf(_SC_PAGESIZE);
    uintptr_t first = (uintptr_t) run->start & ~(uintptr_t) (host_page - 1);
    uintptr_t end = (uintptr_t) run->start + run->pages * PAGE_SIZE;
    size_t host_pages = (end - first + host_page - 1) / host_page;
    char vec[RSS_RUN_MAX * PAGE_SIZE / 4096 + 2];
    unsigned long in = 0;
    if (host_pages <= sizeof(vec) && mincore((void *) first, end - first, (void *) vec) == 0) {
        for (unsigned long i = 0; i < run->pages; i++) {
            uintptr_t addr = (uintptr_t) run->start + i * PAGE_SIZE;
            if (vec[(addr - first) / host_page] & 1)
                in++;
        }
    } else {
        in = run->pages; // can't tell, so count it all like before
    }
    *resident += in;
    if (run->shared)
        *shared += in;
    run->start = NULL;
    run->pages = 0;
}

// Count mapped pages by walking the page table. Must hold general_lock, which is
// what keeps task->mem alive (do_exit unpublishes the mm under it).
#define RSS_CACHE_NS 1000000000ull

static uint64_t rss_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static void count_mem_pages(struct mem *mem, unsigned long *total, unsigned long *resident, unsigned long *shared) {
    *total = *resident = *shared = 0;
    if (mem == NULL)
        return;
    uint64_t now = rss_now_ns();
    lock(&mem->rss_lock);
    if (mem->rss_time_ns != 0 && now - mem->rss_time_ns < RSS_CACHE_NS && mem->rss_page_count == mem->page_count) {
        *total = mem->rss_total;
        *resident = mem->rss_resident;
        *shared = mem->rss_shared;
        unlock(&mem->rss_lock);
        return;
    }
    unlock(&mem->rss_lock);
    read_wrlock(&mem->lock);
    pages_t page_count = mem->page_count;
    struct rss_run run = {NULL, 0, false};
    page_t page = 0;
    while (page < MEM_PAGES) {
        struct pt_entry *pt = mem_pt(mem, page);
        if (pt != NULL) {
            (*total)++;
            if (pt->data != NULL && pt->data->data != NULL) {
                char *host = (char *) pt->data->data + pt->offset;
                bool is_shared = (pt->flags & P_SHARED) != 0;
                if (run.start == NULL || host != run.start + run.pages * PAGE_SIZE ||
                        is_shared != run.shared || run.pages >= RSS_RUN_MAX) {
                    rss_run_flush(&run, resident, shared);
                    run.start = host;
                    run.shared = is_shared;
                }
                run.pages++;
            }
        }
        mem_next_page(mem, &page);
    }
    rss_run_flush(&run, resident, shared);
    read_wrunlock(&mem->lock);
    lock(&mem->rss_lock);
    mem->rss_time_ns = now;
    mem->rss_page_count = page_count;
    mem->rss_total = *total;
    mem->rss_resident = *resident;
    mem->rss_shared = *shared;
    unlock(&mem->rss_lock);
}

// A process's memory, with a reference so its pages can be counted without
// pids_lock: counting a big program (mincore over its whole address space)
// takes tens of milliseconds on the iPhone, and every getppid, fork and
// signal waited that long for pids_lock (once a second while the crash log
// sampled memory, and on every /proc/PID read by ps and top). NULL if none.
struct mm *proc_pid_mm(pid_t_ pid) {
    lock(&pids_lock);
    struct task *task = pid_get_task(pid);
    struct mm *mm = NULL;
    if (task != NULL && !task->exiting && task->group != NULL) {
        lock(&task->general_lock);
        mm = task->mm;
        if (mm != NULL)
            mm_retain(mm);
        unlock(&task->general_lock);
    }
    unlock(&pids_lock);
    return mm;
}

void proc_count_mm(struct mm *mm, unsigned long *total, unsigned long *resident, unsigned long *shared) {
    count_mem_pages(&mm->mem, total, resident, shared);
}

// Counts the pages of a /proc entry's process before pids_lock is taken
static void entry_pages(struct proc_entry *entry, unsigned long *total, unsigned long *resident, unsigned long *shared) {
    *total = *resident = *shared = 0;
    struct mm *mm = proc_pid_mm(entry->pid);
    if (mm == NULL)
        return;
    proc_count_mm(mm, total, resident, shared);
    mm_release(mm);
}

static int proc_pid_statm_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;

    // Reporting all-zeros here breaks runtimes (e.g. Bun/JSC) that derive
    // pool/lock sizes from the reported VM size and reject a value of 0
    // ("Invalid value for lock: 0").
    unsigned long total;    // total program size (VmSize, in pages)
    unsigned long resident; // resident set size (VmRSS, in pages)
    unsigned long shared;   // resident shared pages
    proc_put_task(task);
    entry_pages(entry, &total, &resident, &shared);

    proc_printf(buf, "%lu ", total);    // total program size
    proc_printf(buf, "%lu ", resident); // resident set size
    proc_printf(buf, "%lu ", shared);   // resident shared pages
    proc_printf(buf, "%lu ", 0);        // text
    proc_printf(buf, "%lu ", 0);        // lib (always 0 since linux 2.6)
    proc_printf(buf, "%lu ", resident); // data + stack
    proc_printf(buf, "%lu ", 0);        // dirty (always 0 since linux 2.6)
    proc_printf(buf, "\n");

    return 0;
}

// What a sleeping thread waits in, by kernel function name. Linux shows "0"
// when it won't say, and so does Shellix, which has no such names to give.
static int proc_pid_wchan_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    proc_printf(buf, "0");
    proc_put_task(task);
    return 0;
}

static int proc_pid_auxv_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    int err = 0;
    lock(&task->general_lock);
    if (task->mm == NULL)
        goto out_free_task;

    size_t size = task->mm->auxv_end - task->mm->auxv_start;
    char *data = malloc(size);
    if (data == NULL) {
        err = _ENOMEM;
        goto out_free_task;
    }
    if (user_read_task(task, task->mm->auxv_start, data, size) == 0)
        proc_buf_append(buf, data, size);
    free(data);

out_free_task:
    unlock(&task->general_lock);
    proc_put_task(task);
    return err;
}

static int proc_pid_show_memory(struct proc_entry *entry, struct proc_data *buf, bool env) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    int err = 0;
    lock(&task->general_lock);
    if (task->mm == NULL)
        goto out_free_task;

    addr_t start = env ? task->mm->env_start : task->mm->argv_start;
    size_t size = (env ? task->mm->env_end : task->mm->argv_end) - start;
    char *data = malloc(size);
    if (data == NULL) {
        err = _ENOMEM;
        goto out_free_task;
    }
    if (user_read_task(task, start, data, size) == 0)
        proc_buf_append(buf, data, size);
    free(data);

out_free_task:
    unlock(&task->general_lock);
    proc_put_task(task);
    return err;
}
static int proc_pid_cmdline_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_pid_show_memory(entry, buf, false);
}
static int proc_pid_environ_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_pid_show_memory(entry, buf, true);
}

static int proc_pid_status_show(struct proc_entry *entry, struct proc_data *buf) {
    unsigned long total, resident, shared;
    entry_pages(entry, &total, &resident, &shared);
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);
    lock(&task->group->lock);
    lock(&task->sighand->lock);

    proc_printf(buf, "Name:\t%.16s\n", task->comm);
    if (task->fs != NULL)
        proc_printf(buf, "Umask:\t%04o\n", task->fs->umask);
    switch (task_state(task)) { // same as in stat
        case 'Z': proc_printf(buf, "State:\tZ (zombie)\n"); break;
        case 't': proc_printf(buf, "State:\tt (tracing stop)\n"); break;
        case 'T': proc_printf(buf, "State:\tT (stopped)\n"); break;
        case 'S': proc_printf(buf, "State:\tS (sleeping)\n"); break;
        default: proc_printf(buf, "State:\tR (running)\n"); break;
    }
    proc_printf(buf, "Tgid:\t%d\nNgid:\t0\nPid:\t%d\n", task->tgid, task->pid);
    proc_printf(buf, "PPid:\t%d\n", task->parent ? task->parent->tgid : 0);
    proc_printf(buf, "TracerPid:\t%d\n", task->ptrace.tracer ? task->ptrace.tracer->tgid : 0);
    proc_printf(buf, "Uid:\t%d\t%d\t%d\t%d\n", task->uid, task->euid, task->suid, task->euid);
    proc_printf(buf, "Gid:\t%d\t%d\t%d\t%d\n", task->gid, task->egid, task->sgid, task->egid);
    proc_printf(buf, "FDSize:\t%u\n", task->files != NULL ? task->files->size : 0);
    proc_printf(buf, "Groups:\t");
    for (unsigned i = 0; i < task->ngroups; i++)
        proc_printf(buf, "%d ", task->groups[i]);
    proc_printf(buf, "\n");
    if (task->mm != NULL) {
        unsigned long kb = (1 << PAGE_BITS) / 1024;
        proc_printf(buf, "VmSize:\t%8lu kB\n", total * kb);
        proc_printf(buf, "VmRSS:\t%8lu kB\n", resident * kb);
        proc_printf(buf, "RssAnon:\t%8lu kB\n", (resident - shared) * kb);
        proc_printf(buf, "RssShmem:\t%8lu kB\n", shared * kb);
        proc_printf(buf, "VmSwap:\t%8lu kB\n", 0l);
    }
    proc_printf(buf, "Threads:\t%lu\n", (unsigned long) list_size(&task->group->threads));
    uint64_t ignored = 0, caught = 0;
    // action[] is indexed by signal number, and bit 0 is signal 1
    for (int i = 1; i < NUM_SIGS && i <= 64; i++) {
        if (task->sighand->action[i].handler == SIG_IGN_)
            ignored |= sig_mask(i);
        else if (task->sighand->action[i].handler != SIG_DFL_)
            caught |= sig_mask(i);
    }
    // bit 0 is signal 1 in both kinds of sets
    proc_printf(buf, "SigPnd:\t%016llx\nShdPnd:\t%016llx\n", (unsigned long long) task->pending, 0ull);
    proc_printf(buf, "SigBlk:\t%016llx\n", (unsigned long long) task->blocked);
    proc_printf(buf, "SigIgn:\t%016llx\nSigCgt:\t%016llx\n", (unsigned long long) ignored, (unsigned long long) caught);
    // root can do everything, others nothing
    unsigned long long all = (1ull << 41) - 1, caps = task->euid == 0 ? all : 0;
    proc_printf(buf, "CapInh:\t%016llx\nCapPrm:\t%016llx\nCapEff:\t%016llx\nCapBnd:\t%016llx\nCapAmb:\t%016llx\n",
            0ull, caps, caps, all, 0ull);
    proc_printf(buf, "NoNewPrivs:\t%d\nSeccomp:\t%d\n", task->no_new_privs, task->seccomp != NULL ? 2 : 0);

    unlock(&task->sighand->lock);
    unlock(&task->group->lock);
    unlock(&task->general_lock);
    proc_put_task(task);
    return 0;
}

static int proc_pid_limits_show(struct proc_entry *entry, struct proc_data *buf) {
    static const struct {
        const char *name, *units;
        int limit;
    } limits[] = {
        {"Max cpu time", "seconds", RLIMIT_CPU_},
        {"Max file size", "bytes", RLIMIT_FSIZE_},
        {"Max data size", "bytes", RLIMIT_DATA_},
        {"Max stack size", "bytes", RLIMIT_STACK_},
        {"Max core file size", "bytes", RLIMIT_CORE_},
        {"Max resident set", "bytes", RLIMIT_RSS_},
        {"Max processes", "processes", RLIMIT_NPROC_},
        {"Max open files", "files", RLIMIT_NOFILE_},
        {"Max locked memory", "bytes", RLIMIT_MEMLOCK_},
        {"Max address space", "bytes", RLIMIT_AS_},
        {"Max file locks", "locks", RLIMIT_LOCKS_},
        {"Max pending signals", "signals", RLIMIT_SIGPENDING_},
        {"Max msgqueue size", "bytes", RLIMIT_MSGQUEUE_},
        {"Max nice priority", "", RLIMIT_NICE_},
        {"Max realtime priority", "", RLIMIT_RTPRIO_},
        {"Max realtime timeout", "us", RLIMIT_RTTIME_},
    };
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    struct rlimit_ values[RLIMIT_NLIMITS_];
    lock(&task->group->lock);
    memcpy(values, task->group->limits, sizeof(values));
    unlock(&task->group->lock);
    proc_put_task(task);

    proc_printf(buf, "%-25s %-20s %-20s %-10s\n", "Limit", "Soft Limit", "Hard Limit", "Units");
    for (unsigned i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
        proc_printf(buf, "%-25s ", limits[i].name);
        rlim_t_ pair[] = {values[limits[i].limit].cur, values[limits[i].limit].max};
        for (int j = 0; j < 2; j++) {
            if (pair[j] == RLIM_INFINITY_)
                proc_printf(buf, "%-20s ", "unlimited");
            else
                proc_printf(buf, "%-20llu ", (unsigned long long) pair[j]);
        }
        proc_printf(buf, "%-10s\n", limits[i].units);
    }
    return 0;
}

static int proc_pid_comm_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);
    proc_printf(buf, "%.16s\n", task->comm);
    unlock(&task->general_lock);
    proc_put_task(task);
    return 0;
}
static ssize_t proc_pid_comm_pwrite(struct proc_entry *entry, struct proc_data *data, off_t UNUSED(offset)) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    ssize_t res = _EINVAL;
    if (task->tgid == current->tgid) {
        char comm[sizeof(task->comm)] = "";
        size_t size = data->size < sizeof(comm) ? data->size : sizeof(comm) - 1;
        memcpy(comm, data->data, size);
        comm[strcspn(comm, "\n")] = '\0';
        lock(&task->general_lock);
        memcpy(task->comm, comm, sizeof(comm));
        unlock(&task->general_lock);
        res = data->size;
    }
    proc_put_task(task);
    return res;
}

static int proc_pid_oom_score_adj_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    proc_printf(buf, "%d\n", task->group->oom_score_adj);
    proc_put_task(task);
    return 0;
}
// Like Linux: the share of memory used, in thousandths, plus oom_score_adj.
// The one with the highest is what the out-of-memory killer picks.
static int proc_pid_oom_score_show(struct proc_entry *entry, struct proc_data *buf) {
    unsigned long total, resident, shared;
    entry_pages(entry, &total, &resident, &shared);
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    int adj = task->group->oom_score_adj;
    proc_put_task(task);
    uint64_t limit, available;
    if (!shellix_get_memory_status(&limit, &available))
        limit = get_mem_usage().total;
    long limit_pages = (long) (limit / PAGE_SIZE);
    long score = limit_pages > 0 ? (long) resident * 1000 / limit_pages : 0;
    score += adj;
    if (adj <= -1000 || score < 0)
        score = 0;
    if (score > 2000)
        score = 2000;
    proc_printf(buf, "%ld\n", score);
    return 0;
}

static ssize_t proc_pid_oom_score_adj_pwrite(struct proc_entry *entry, struct proc_data *data, off_t UNUSED(offset)) {
    char text[16] = "";
    if (data->size >= sizeof(text))
        return _EINVAL;
    memcpy(text, data->data, data->size);
    char *end;
    long value = strtol(text, &end, 10);
    if (end == text || (*end != '\0' && *end != '\n') || value < -1000 || value > 1000)
        return _EINVAL;
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    task->group->oom_score_adj = value;
    proc_put_task(task);
    return data->size;
}

static int proc_pid_cgroup_show(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "0::/\n");
    return 0;
}

static int proc_pid_mem_show(struct proc_entry *entry, struct proc_data *buf) {
    // mem_show does not need to do any data set-up. The /proc/mem read/write 
    // operations do not rely on this set-up as they call user_read/write 
    // operations directly.

    (void)entry;
    (void)buf;
    return 0;
}

void proc_maps_dump(struct task *task, struct proc_data *buf) {
    struct mem *mem = task->mem;
    if (mem == NULL)
        return;

    read_wrlock(&mem->lock);
    page_t page = 0;
    while (page < MEM_PAGES) {
        // find a region
        while (page < MEM_PAGES && mem_pt(mem, page) == NULL) {
            mem_next_page(mem, &page);
        }
        if (page >= MEM_PAGES)
            break;
        page_t start = page;
        struct pt_entry *start_pt = mem_pt(mem, start);
        struct data *data = start_pt->data;

        // find the end of said region
        while (page < MEM_PAGES) {
            struct pt_entry *pt = mem_pt(mem, page);
            if (pt == NULL)
                break;
            if ((pt->flags & (P_RWX | P_SHARED)) != (start_pt->flags & (P_RWX | P_SHARED)))
                break;
            // region continues if data is the same or both are anonymous
            if (!(pt->data == data || (pt->flags & P_ANONYMOUS && start_pt->flags & P_ANONYMOUS)))
                break;
            mem_next_page(mem, &page);
        }
        page_t end = page;

        // output info
        char path[MAX_PATH] = "";
        addr_t start_addr = (addr_t) start << PAGE_BITS;
        if (start_pt->flags & P_GROWSDOWN) {
            strcpy(path, "[stack]");
        } else if (task->mm != NULL && task->mm->brk > task->mm->start_brk &&
                start_addr >= task->mm->start_brk && start_addr < task->mm->brk) {
            strcpy(path, "[heap]");
        } else if (data->name != NULL) {
            strcpy(path, data->name);
        } else if (data->fd != NULL) {
            generic_getpath(start_pt->data->fd, path);
        }
        proc_printf(buf, "%012llx-%012llx %c%c%c%c %08lx 00:00 %-10d %s\n",
                (unsigned long long)(start << PAGE_BITS),
                (unsigned long long)(end << PAGE_BITS),
                // memory that can be written can be read too
                start_pt->flags & (P_READ | P_WRITE) ? 'r' : '-',
                start_pt->flags & P_WRITE ? 'w' : '-',
                start_pt->flags & P_EXEC ? 'x' : '-',
                start_pt->flags & P_SHARED ? 's' : 'p',
                (unsigned long) data->file_offset, // offset
                0, // inode
                path);
    }
    read_wrunlock(&mem->lock);
}

static int proc_pid_maps_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);   // [T-shellix-exit-mm-general-lock]
    proc_maps_dump(task, buf);
    unlock(&task->general_lock);
    proc_put_task(task);
    return 0;
}

static ssize_t proc_pid_mem_pread(struct proc_entry *entry, struct proc_data *buf, off_t offset) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);   // [T-shellix-exit-mm-general-lock]
    int result = user_read_task(task, (addr_t)offset, buf->data, buf->size);
    unlock(&task->general_lock);
    proc_put_task(task);
    return result ? -1 : buf->size;
}

static ssize_t proc_pid_mem_pwrite(struct proc_entry *entry, struct proc_data *buf, off_t offset) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);   // [T-shellix-exit-mm-general-lock]
    int result = user_write_task_ptrace(task, (addr_t)offset, buf->data, buf->size);
    unlock(&task->general_lock);
    proc_put_task(task);
    return result ? -1 : buf->size;
}


static struct proc_dir_entry proc_pid_fd;
static struct proc_dir_entry proc_pid_fdinfo;

static bool proc_pid_fds_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry, struct proc_dir_entry *meta) {
    struct task *task = proc_get_task(entry);
    // Task exited while its /proc/<pid>/fd dir was being iterated (e.g.
    // `find /proc` racing short-lived children). This function returns bool —
    // the old `return _ESRCH` here (-3) read as TRUE, so proc_readdir consumed
    // a next_entry that was never filled in (meta == NULL) and crashed in
    // proc_entry_getname (EXC_BAD_ACCESS at 0x10). No task = no more entries.
    if (task == NULL)
        return false;
    // Retain the fdtable, then drop pids_lock BEFORE taking files->lock, to
    // avoid the pids_lock -> files->lock ordering (proc_get_task holds
    // pids_lock). Other paths take files->lock and then pids_lock (e.g. via
    // proc_entry_stat); holding both here in the opposite order deadlocked
    // a Bun program startup when 20+ bun workers scan /proc/self/fd at once.
    struct fdtable *files = task->files;
    files->refcount++;
    proc_put_task(task); // releases pids_lock
    lock(&files->lock);
    while (*index < files->size && files->files[*index] == NULL)
        (*index)++;
    fd_t f = (*index)++;
    bool any_left = (unsigned) f < files->size;
    unlock(&files->lock);
    fdtable_release(files);
    *next_entry = (struct proc_entry) {meta, .pid = entry->pid, .fd = f};
    return any_left;
}
static bool proc_pid_fd_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    return proc_pid_fds_readdir(entry, index, next_entry, &proc_pid_fd);
}
static bool proc_pid_fdinfo_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    return proc_pid_fds_readdir(entry, index, next_entry, &proc_pid_fdinfo);
}

static void proc_pid_fd_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "%d", entry->fd);
}

// Returns the fd with a reference, or an error. If cloexec isn't NULL, it
// gets whether the fd is closed on exec.
static struct fd *proc_pid_get_fd(struct proc_entry *entry, bool *cloexec) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return ERR_PTR(_ESRCH);
    // Retain the fd under files->lock, then drop BOTH files->lock and
    // pids_lock (held by proc_get_task) before calling generic_getpath.
    // getpath can take other subsystem locks (mounts, real fs), and holding
    // pids_lock across it created a lock-ordering hazard against paths that
    // take those locks first and then pids_lock — an intermittent deadlock
    // during a Bun program startup when 20+ bun worker threads all scan
    // /proc/self/fd concurrently. Also: fd may be NULL if another thread
    // closed the descriptor (return ENOENT, not a host crash).
    lock(&task->files->lock);
    struct fd *fd = fdtable_get(task->files, entry->fd);
    if (fd != NULL) {
        fd = fd_retain(fd);
        if (cloexec != NULL)
            *cloexec = bit_test(entry->fd, task->files->cloexec);
    }
    unlock(&task->files->lock);
    proc_put_task(task); // releases pids_lock
    return fd != NULL ? fd : ERR_PTR(_ENOENT);
}

static int proc_pid_fd_readlink(struct proc_entry *entry, char *buf) {
    struct fd *fd = proc_pid_get_fd(entry, NULL);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    int err = generic_getpath(fd, buf);
    fd_close(fd);
    return err;
}

static int proc_pid_fdinfo_show(struct proc_entry *entry, struct proc_data *buf) {
    bool cloexec = false;
    struct fd *fd = proc_pid_get_fd(entry, &cloexec);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    // Don't use ops->lseek or fd->lock, this could be the fd that's being read
    off_t pos = fd->offset;
    if (S_ISREG(fd->type) && fd->ops->getflags == realfs_getflags)
        pos = lseek(fd->real_fd, 0, SEEK_CUR);
    // Like Linux: every open on a 64-bit system has O_LARGEFILE, and the
    // close-on-exec flag lives in the fd table, not in the open file
    int flags = fd_getflags(fd);
    if (flags < 0)
        flags = fd->flags;
    flags = (flags & ~O_CLOEXEC_) | O_LARGEFILE_;
    if (cloexec)
        flags |= O_CLOEXEC_;
    proc_printf(buf, "pos:\t%lld\nflags:\t0%o\n", (long long) (pos < 0 ? 0 : pos), flags);
    fd_close(fd);
    return 0;
}

static int proc_pid_exe_readlink(struct proc_entry *entry, char *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);
    int err;
    if (task->mm == NULL || task->mm->exefile == NULL)
        err = _ENOENT;
    else
        err = generic_getpath(task->mm->exefile, buf);
    unlock(&task->general_lock);
    proc_put_task(task);
    return err;
}

static void proc_pid_task_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "%d", entry->pid);
}

static struct proc_dir_entry proc_pid_task;

// Every thread of the process, in order of thread id. *index is the next id to look from.
static bool proc_pid_task_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return false;
    pid_t_ next = 0;
    lock(&task->group->lock);
    struct task *thread;
    list_for_each_entry(&task->group->threads, thread, group_links) {
        if ((unsigned long) thread->pid >= *index && (next == 0 || thread->pid < next))
            next = thread->pid;
    }
    unlock(&task->group->lock);
    proc_put_task(task);
    if (next == 0)
        return false;
    *next_entry = (struct proc_entry) {&proc_pid_task, .pid = next};
    *index = (unsigned long) next + 1;
    return true;
}

static int proc_pid_cwd_readlink(struct proc_entry *entry, char *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->fs->lock);
    int err = generic_getpath(task->fs->pwd, buf);
    unlock(&task->fs->lock);
    proc_put_task(task);
    return err;
}

static int proc_pid_root_readlink(struct proc_entry *entry, char *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->fs->lock);
    int err = generic_getpath(task->fs->root, buf);
    unlock(&task->fs->lock);
    proc_put_task(task);
    return err;
}

// The optional ones (io, smaps, ...) aren't there, because there's nothing true to put in them.
// The same files are in /proc/PID/task/TID, except task, and with that thread's stat.
#define PROC_PID_FILES(stat_show_fn, ...) \
    {"auxv", .show = proc_pid_auxv_show}, \
    {"cgroup", .show = proc_pid_cgroup_show}, \
    {"cmdline", .show = proc_pid_cmdline_show}, \
    {"comm", S_IFREG | 0644, .show = proc_pid_comm_show, .pwrite = proc_pid_comm_pwrite}, \
    {"cwd", S_IFLNK, .readlink = proc_pid_cwd_readlink}, \
    {"environ", S_IFREG | 0400, .show = proc_pid_environ_show}, \
    {"exe", S_IFLNK, .readlink = proc_pid_exe_readlink}, \
    {"limits", .show = proc_pid_limits_show}, \
    {"maps", .show = proc_pid_maps_show}, \
    {"mem", .pread = proc_pid_mem_pread, .pwrite = proc_pid_mem_pwrite, .show = proc_pid_mem_show}, \
    {"mountinfo", .show = proc_show_mountinfo}, \
    {"mounts", .show = proc_show_mounts}, \
    {"oom_score", .show = proc_pid_oom_score_show}, \
    {"oom_score_adj", S_IFREG | 0644, .show = proc_pid_oom_score_adj_show, .pwrite = proc_pid_oom_score_adj_pwrite}, \
    {"root", S_IFLNK, .readlink = proc_pid_root_readlink}, \
    {"stat", .show = stat_show_fn}, \
    {"statm", .show = proc_pid_statm_show}, \
    {"status", .show = proc_pid_status_show}, \
    __VA_ARGS__ \
    {"wchan", .show = proc_pid_wchan_show},

struct proc_children proc_pid_children = PROC_CHILDREN({
    // fd and fdinfo only here: their entries can only have one parent
    PROC_PID_FILES(proc_pid_stat_show,
        {"fd", S_IFDIR, .readdir = proc_pid_fd_readdir},
        {"fdinfo", S_IFDIR, .readdir = proc_pid_fdinfo_readdir},
        {"task", S_IFDIR, .readdir = proc_pid_task_readdir},)
});
static struct proc_children proc_tid_children = PROC_CHILDREN({
    PROC_PID_FILES(proc_tid_stat_show)
});

struct proc_dir_entry proc_pid = {NULL, S_IFDIR,
    .children = &proc_pid_children, .getname = proc_pid_getname};

static struct proc_dir_entry proc_pid_fd = {NULL, S_IFLNK,
    .getname = proc_pid_fd_getname, .readlink = proc_pid_fd_readlink};

static struct proc_dir_entry proc_pid_fdinfo = {NULL, S_IFREG | 0400,
    .getname = proc_pid_fd_getname, .show = proc_pid_fdinfo_show};

static struct proc_dir_entry proc_pid_task = {NULL, S_IFDIR,
    .children = &proc_tid_children, .getname = proc_pid_task_getname};
