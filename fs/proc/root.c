#include <sys/stat.h>
#include <sys/resource.h>
#include <time.h>
#include <inttypes.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#if __APPLE__
#include <sys/sysctl.h>
#endif
#include "kernel/calls.h"
#include "kernel/mm.h"
#include "kernel/random.h"
#include "kernel/task.h"
#include "fs/dev.h"
#include "fs/proc.h"
#include "platform/platform.h"

static int proc_show_version(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uname uts;
    do_uname(&uts);
    proc_printf(buf, "%s version %s %s\n", uts.system, uts.release, uts.version);
    return 0;
}

static unsigned cpu_count(void) {
    const char *fake = getenv("SHELLIX_FAKE_NCPU");
    if (fake != NULL && atoi(fake) > 0)
        return atoi(fake);
    return sysconf(_SC_NPROCESSORS_ONLN);
}

// CPU time for /proc/stat and /proc/uptime, in ticks of 10 ms. iOS updates
// its own counters only about once a second, in jumps, so tools like top that
// compare two readings a second or two apart got numbers that were far off.
// Instead: each core has had 100 ticks a second since the device started, and
// the busy ones are the CPU time of Shellix (all its programs), measured the
// same way as each program's time in /proc/PID/stat. Like a virtual machine,
// what other apps do isn't shown. `per` gets each core's share, split by how
// busy iOS says each core has been.
static struct cpu_usage cpu_times(struct cpu_usage *per, unsigned cpus) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t core_ticks = (uint64_t) now.tv_sec * 100 + now.tv_nsec / 10000000;
    struct rusage self;
    getrusage(RUSAGE_SELF, &self);
    struct cpu_usage all = {
        .user_ticks = (uint64_t) self.ru_utime.tv_sec * 100 + self.ru_utime.tv_usec / 10000,
        .system_ticks = (uint64_t) self.ru_stime.tv_sec * 100 + self.ru_stime.tv_usec / 10000,
    };
    uint64_t total = core_ticks * cpus;
    uint64_t busy = all.user_ticks + all.system_ticks;
    all.idle_ticks = total > busy ? total - busy : 0;
    if (per == NULL)
        return all;

    struct cpu_usage host[64];
    int known = get_cpu_usage_per_cpu(host, 64);
    uint64_t host_busy_sum = 0;
    if (known == (int) cpus)
        for (unsigned i = 0; i < cpus; i++)
            host_busy_sum += host[i].user_ticks + host[i].system_ticks + host[i].nice_ticks;
    uint64_t user_left = all.user_ticks, system_left = all.system_ticks;
    for (unsigned i = 0; i < cpus; i++) {
        // a share of a long running total barely moves, so this stays smooth
        double share = 1.0 / cpus;
        if (host_busy_sum > 0)
            share = (double) (host[i].user_ticks + host[i].system_ticks + host[i].nice_ticks) / host_busy_sum;
        uint64_t user = i + 1 == cpus ? user_left : (uint64_t) (all.user_ticks * share);
        uint64_t system = i + 1 == cpus ? system_left : (uint64_t) (all.system_ticks * share);
        if (user > user_left) user = user_left;
        if (system > system_left) system = system_left;
        // a core can't be busier than it had time for
        if (user + system > core_ticks) {
            uint64_t over = user + system - core_ticks;
            uint64_t from_user = over < user ? over : user;
            user -= from_user;
            system -= over - from_user;
        }
        user_left -= user;
        system_left -= system;
        per[i] = (struct cpu_usage) {.user_ticks = user, .system_ticks = system,
            .idle_ticks = core_ticks - user - system};
    }
    return all;
}

static int proc_show_stat(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    // Programs count the cpuN lines to find out how many cores there are
    unsigned cpus = cpu_count();
    if (cpus > 64)
        cpus = 64;
    struct cpu_usage per_cpu[64];
    struct cpu_usage usage = cpu_times(per_cpu, cpus);
    proc_printf(buf, "cpu  %"PRIu64" %"PRIu64" %"PRIu64" %"PRIu64" 0 0 0 0 0 0\n", usage.user_ticks, usage.nice_ticks, usage.system_ticks, usage.idle_ticks);
    for (unsigned i = 0; i < cpus; i++)
        proc_printf(buf, "cpu%u %"PRIu64" %"PRIu64" %"PRIu64" %"PRIu64" 0 0 0 0 0 0\n", i,
                per_cpu[i].user_ticks, per_cpu[i].nice_ticks, per_cpu[i].system_ticks, per_cpu[i].idle_ticks);

    // calculate btime (boot time in seconds since epoch) by subtracting uptime from current time
    struct uptime_info uptime = get_uptime();
    struct timespec uptime_ts = {.tv_sec = uptime.uptime_ticks}; // it's really in seconds
    struct timespec boot_time = timespec_subtract(timespec_now(CLOCK_REALTIME), uptime_ts);
    proc_printf(buf, "btime %ld\n", boot_time.tv_sec);

    return 0;
}

static int proc_show_cpuinfo(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    unsigned cpus = cpu_count();
    for (unsigned i = 0; i < cpus; i++) {
        proc_printf(buf, "processor\t: %u\n", i);
        // ARM64 format
        proc_printf(buf, "BogoMIPS\t: 48.00\n");
        // Include crypto features that Shellix ARM64 emulates
        proc_printf(buf, "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics\n"); // as AT_HWCAP in kernel/exec.c
        proc_printf(buf, "CPU implementer\t: 0x00\n");
        proc_printf(buf, "CPU architecture: 8\n");
        proc_printf(buf, "CPU variant\t: 0x0\n");
        proc_printf(buf, "CPU part\t: 0x000\n");
        proc_printf(buf, "CPU revision\t: 0\n");
        proc_printf(buf, "\n");
    }
    return 0;
}

static void show_kb(struct proc_data *buf, const char *name, uint64_t value) {
    proc_printf(buf, "%s%8"PRIu64" kB\n", name, value / 1024);
}

static int proc_show_meminfo(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct mem_usage usage = get_mem_usage();
    uint64_t limit, available = usage.free + usage.inactive;
    // What matters on iOS isn't how much memory there is, but how much the app can use
    if (shellix_get_memory_status(&limit, &available)) {
        usage.total = limit;
        usage.free = available;
    }
    show_kb(buf, "MemTotal:       ", usage.total);
    show_kb(buf, "MemFree:        ", usage.free);
    show_kb(buf, "MemAvailable:   ", available);
    show_kb(buf, "MemShared:      ", 0);
    // a bunch of crap busybox top needs to see or else it gets stack garbage
    show_kb(buf, "Shmem:          ", 0);
    show_kb(buf, "Buffers:        ", 0);
    show_kb(buf, "Cached:         ", 0);
    show_kb(buf, "SwapTotal:      ", 0);
    show_kb(buf, "SwapFree:       ", 0);
    show_kb(buf, "Dirty:          ", 0);
    show_kb(buf, "Writeback:      ", 0);
    show_kb(buf, "AnonPages:      ", 0);
    show_kb(buf, "Mapped:         ", 0);
    show_kb(buf, "Slab:           ", 0);
    return 0;
}

static int proc_show_uptime(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uptime_info uptime_info = get_uptime();
    unsigned long uptime = uptime_info.uptime_ticks;
    // the second number is how long the cores were idle, added up over all of them
    unsigned cpus = cpu_count();
    uint64_t idle = cpu_times(NULL, cpus > 64 ? 64 : cpus).idle_ticks; // 100 a second
    proc_printf(buf, "%lu.00 %"PRIu64".%02"PRIu64"\n", uptime, idle / 100, idle % 100);
    return 0;
}

static int proc_show_loadavg(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uptime_info info = get_uptime();
    unsigned tasks = 0;
    pid_t_ last_pid = 0;
    lock(&pids_lock);
    for (pid_t_ pid = 1; pid <= MAX_PID; pid++) {
        if (pid_get_task(pid) != NULL) {
            tasks++;
            last_pid = pid;
        }
    }
    unlock(&pids_lock);
    uint64_t loads[] = {info.load_1m, info.load_5m, info.load_15m};
    for (int i = 0; i < 3; i++) // 16 bits after the point
        proc_printf(buf, "%u.%02u ", (unsigned) (loads[i] >> 16), (unsigned) ((loads[i] & 0xffff) * 100 >> 16));
    // At least the program that reads this is running
    proc_printf(buf, "1/%u %d\n", tasks, last_pid);
    return 0;
}

// No process can have more files open than this
static rlim_t_ rlimit_max_files(void) {
    rlim_t_ max = 0;
    lock(&pids_lock);
    struct task *init = pid_get_task(1);
    if (init != NULL && init->group != NULL)
        max = init->group->limits[RLIMIT_NOFILE_].max;
    unlock(&pids_lock);
    return max;
}

static int proc_readlink_self(struct proc_entry *UNUSED(entry), char *buf) {
    sprintf(buf, "%d/", current->tgid);
    return 0;
}

// /proc/ish was the old name of /proc/shellix, kept so that scripts and links
// made for older versions keep working
static int proc_readlink_ish(struct proc_entry *UNUSED(entry), char *buf) {
    strcpy(buf, "shellix");
    return 0;
}

static void proc_print_escaped(struct proc_data *buf, const char *str) {
    for (size_t i = 0; str[i]; i++) {
        switch (str[i]) {
            case '\t': case ' ': case '\\':
                proc_printf(buf, "\\%03o", str[i]);
                break;
            default:
                proc_printf(buf, "%c", str[i]);
        }
    }
}

#define proc_printf_comma(buf, at_start, format, ...) do { \
    proc_printf((buf), "%s" format, *(at_start) ? "" : ",", ##__VA_ARGS__); \
    *(at_start) = false; \
} while (0)

static void show_mount_flags(struct proc_data *buf, struct mount *mount) {
    bool at_start = true;
    proc_printf_comma(buf, &at_start, "%s", mount->flags & MS_READONLY_ ? "ro" : "rw");
    if (mount->flags & MS_NOSUID_)
        proc_printf_comma(buf, &at_start, "nosuid");
    if (mount->flags & MS_NODEV_)
        proc_printf_comma(buf, &at_start, "nodev");
    if (mount->flags & MS_NOEXEC_)
        proc_printf_comma(buf, &at_start, "noexec");
}

int proc_show_mounts(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct mount *mount;
    lock(&mounts_lock);
    list_for_each_entry(&mounts, mount, mounts) {
        const char *point = mount->point;
        if (point[0] == '\0')
            point = "/";

        proc_print_escaped(buf, mount->shown_source != NULL ? mount->shown_source : mount->source);
        proc_printf(buf, " ");
        proc_print_escaped(buf, point);
        proc_printf(buf, " %s ", mount->fs->name);
        show_mount_flags(buf, mount);
        if (strcmp(mount->info, "") != 0)
            proc_printf(buf, ",%s", mount->info);
        proc_printf(buf, " 0 0\n");
    }
    unlock(&mounts_lock);
    return 0;
}

int proc_show_mountinfo(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    lock(&mounts_lock);
    // The list goes from the longest mount point to the shortest one, so the root is number 1
    int id = list_size(&mounts);
    struct mount *mount;
    list_for_each_entry(&mounts, mount, mounts) {
        // The one this is mounted on
        int parent_id = id - 1;
        struct mount *parent = mount;
        while (parent_id > 0) {
            parent = list_entry(parent->mounts.next, struct mount, mounts);
            size_t n = strlen(parent->point);
            if (strncmp(mount->point, parent->point, n) == 0 && (mount->point[n] == '/' || mount->point[n] == '\0'))
                break;
            parent_id--;
        }

        struct mount *real = mount->bind_target != NULL ? mount->bind_target : mount;
        dev_t_ dev = real->dev;
        struct stat root_stat;
        if (dev == 0 && real->root_fd >= 0 && fstat(real->root_fd, &root_stat) == 0)
            dev = dev_fake_from_real(root_stat.st_dev);
        proc_printf(buf, "%d %d %d:%d ", id, parent_id, dev_major(dev), dev_minor(dev));
        proc_print_escaped(buf, mount->bind_root != NULL && mount->bind_root[0] != '\0' ? mount->bind_root : "/");
        proc_printf(buf, " ");
        proc_print_escaped(buf, mount->point[0] != '\0' ? mount->point : "/");
        proc_printf(buf, " ");
        show_mount_flags(buf, mount);
        proc_printf(buf, " - %s ", mount->fs->name);
        proc_print_escaped(buf, mount->shown_source != NULL ? mount->shown_source : mount->source);
        proc_printf(buf, " %s%s%s\n", mount->flags & MS_READONLY_ ? "ro" : "rw", mount->info[0] != '\0' ? "," : "", mount->info);
        id--;
    }
    unlock(&mounts_lock);
    return 0;
}

static int proc_show_filesystems(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    // None of them are for a disk
    for (unsigned i = 0; fs_by_index(i) != NULL; i++)
        proc_printf(buf, "nodev\t%s\n", fs_by_index(i)->name);
    return 0;
}

// /proc/sys: only for reading

#define SYS_TEXT(name, ...) \
    static int proc_sys_##name(struct proc_entry *UNUSED(entry), struct proc_data *buf) { \
        proc_printf(buf, __VA_ARGS__); \
        return 0; \
    }
#define SYS_UNAME(name) \
    static int proc_sys_##name(struct proc_entry *UNUSED(entry), struct proc_data *buf) { \
        struct uname uts; \
        do_uname(&uts); \
        proc_printf(buf, "%s\n", uts.name); \
        return 0; \
    }
SYS_UNAME(system)
SYS_UNAME(release)
SYS_UNAME(version)
SYS_UNAME(hostname)
SYS_UNAME(domain)
SYS_TEXT(pid_max, "%d\n", MAX_PID)
SYS_TEXT(ngroups_max, "%d\n", MAX_GROUPS)
SYS_TEXT(cap_last_cap, "40\n")
SYS_TEXT(overcommit_memory, "0\n")
SYS_TEXT(file_max, "%llu\n", (unsigned long long) rlimit_max_files())
SYS_TEXT(max_queued_events, "16384\n")
SYS_TEXT(max_user_instances, "128\n")
SYS_TEXT(max_user_watches, "65536\n")

static int proc_sys_somaxconn(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    int max = 128;
#if __APPLE__
    size_t size = sizeof(max);
    sysctlbyname("kern.ipc.somaxconn", &max, &size, NULL, 0);
#endif
    proc_printf(buf, "%d\n", max);
    return 0;
}

static void show_uuid(struct proc_data *buf, uint8_t *id) {
    id[6] = (id[6] & 0xf) | 0x40; // version 4, random
    id[8] = (id[8] & 0x3f) | 0x80;
    for (int i = 0; i < 16; i++)
        proc_printf(buf, "%s%02x", i == 4 || i == 6 || i == 8 || i == 10 ? "-" : "", id[i]);
    proc_printf(buf, "\n");
}
static int proc_sys_uuid(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    uint8_t id[16];
    get_random((char *) id, sizeof(id));
    show_uuid(buf, id);
    return 0;
}
static int proc_sys_boot_id(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    static uint8_t boot_id[16];
    static bool have_id = false;
    static lock_t boot_id_lock = LOCK_INITIALIZER;
    lock(&boot_id_lock);
    if (!have_id)
        get_random((char *) boot_id, sizeof(boot_id));
    have_id = true;
    show_uuid(buf, boot_id);
    unlock(&boot_id_lock);
    return 0;
}

static struct proc_children proc_sys_inotify_children = PROC_CHILDREN({
    {"max_queued_events", .show = proc_sys_max_queued_events},
    {"max_user_instances", .show = proc_sys_max_user_instances},
    {"max_user_watches", .show = proc_sys_max_user_watches},
});
static struct proc_children proc_sys_fs_children = PROC_CHILDREN({
    {"file-max", .show = proc_sys_file_max},
    {"inotify", S_IFDIR, .children = &proc_sys_inotify_children},
    {"nr_open", .show = proc_sys_file_max},
});
static struct proc_children proc_sys_random_children = PROC_CHILDREN({
    {"boot_id", .show = proc_sys_boot_id},
    {"uuid", .show = proc_sys_uuid},
});
static struct proc_children proc_sys_kernel_children = PROC_CHILDREN({
    {"cap_last_cap", .show = proc_sys_cap_last_cap},
    {"domainname", .show = proc_sys_domain},
    {"hostname", .show = proc_sys_hostname},
    {"ngroups_max", .show = proc_sys_ngroups_max},
    {"osrelease", .show = proc_sys_release},
    {"ostype", .show = proc_sys_system},
    {"pid_max", .show = proc_sys_pid_max},
    {"random", S_IFDIR, .children = &proc_sys_random_children},
    {"version", .show = proc_sys_version},
});
static struct proc_children proc_sys_net_core_children = PROC_CHILDREN({
    {"somaxconn", .show = proc_sys_somaxconn},
});
static struct proc_children proc_sys_net_children = PROC_CHILDREN({
    {"core", S_IFDIR, .children = &proc_sys_net_core_children},
});
static struct proc_children proc_sys_vm_children = PROC_CHILDREN({
    {"overcommit_memory", .show = proc_sys_overcommit_memory},
});
static struct proc_children proc_sys_children = PROC_CHILDREN({
    {"fs", S_IFDIR, .children = &proc_sys_fs_children},
    {"kernel", S_IFDIR, .children = &proc_sys_kernel_children},
    {"net", S_IFDIR, .children = &proc_sys_net_children},
    {"vm", S_IFDIR, .children = &proc_sys_vm_children},
});

// Forward declaration for /proc/net
extern struct proc_children proc_net_children;

// No disks, no swap: the headers tools expect, with nothing under them
static int proc_show_swaps(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
    return 0;
}
static int proc_show_partitions(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "major minor  #blocks  name\n\n");
    return 0;
}
static int proc_show_diskstats(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    (void) buf;
    return 0;
}
// What vmstat and free read. Page counters Shellix doesn't keep are 0.
static int proc_show_vmstat(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct mem_usage usage = get_mem_usage();
    uint64_t limit, available = usage.free + usage.inactive;
    if (shellix_get_memory_status(&limit, &available))
        usage.free = available;
    proc_printf(buf, "nr_free_pages %"PRIu64"\n", usage.free / 4096);
    proc_printf(buf, "nr_inactive_anon 0\nnr_active_anon 0\nnr_inactive_file 0\nnr_active_file 0\n");
    proc_printf(buf, "nr_dirty 0\nnr_writeback 0\n");
    proc_printf(buf, "pgpgin 0\npgpgout 0\npswpin 0\npswpout 0\npgfault 0\npgmajfault 0\n");
    return 0;
}

// in alphabetical order
struct proc_dir_entry proc_root_entries[] = {
    {"cpuinfo", .show = proc_show_cpuinfo},
    {"diskstats", .show = proc_show_diskstats},
    {"filesystems", .show = proc_show_filesystems},
    {"ish", S_IFLNK, .readlink = proc_readlink_ish},
    {"loadavg", .show = proc_show_loadavg},
    {"meminfo", .show = proc_show_meminfo},
    {"mounts", .show = proc_show_mounts},
    {"net", S_IFDIR, .children = &proc_net_children},
    {"partitions", .show = proc_show_partitions},
    {"self", S_IFLNK, .readlink = proc_readlink_self},
    {"shellix", S_IFDIR, .children = &proc_shellix_children},
    {"stat", .show = proc_show_stat},
    {"swaps", .show = proc_show_swaps},
    {"sys", S_IFDIR, .children = &proc_sys_children},
    {"uptime", .show = proc_show_uptime},
    {"version", .show = proc_show_version},
    {"vmstat", .show = proc_show_vmstat},
};
#define PROC_ROOT_LEN sizeof(proc_root_entries)/sizeof(proc_root_entries[0])

static bool proc_root_readdir(struct proc_entry *UNUSED(entry), unsigned long *index, struct proc_entry *next_entry) {
    if (*index < PROC_ROOT_LEN) {
        *next_entry = (struct proc_entry) {&proc_root_entries[*index], *index, NULL, NULL, 0, 0};
        (*index)++;
        return true;
    }

    pid_t_ pid = *index - PROC_ROOT_LEN;
    if (pid <= MAX_PID) {
        lock(&pids_lock);
        // Like Linux, only processes: their other threads are in /proc/PID/task,
        // and can still be opened as /proc/TID (see proc_root_lookup)
        struct task *task;
        do {
            pid++;
        } while (pid <= MAX_PID && ((task = pid_get_task(pid)) == NULL || task->pid != task->tgid));
        unlock(&pids_lock);
        if (pid > MAX_PID)
            return false;
        *next_entry = (struct proc_entry) {&proc_pid, .pid = pid};
        *index = pid + PROC_ROOT_LEN;
        return true;
    }

    return false;
}

static bool proc_root_lookup(struct proc_entry *UNUSED(entry), const char *name, struct proc_entry *next_entry) {
    if (name[0] < '1' || name[0] > '9')
        return false;
    char *end;
    long pid = strtol(name, &end, 10);
    if (*end != '\0' || pid > MAX_PID)
        return false;
    lock(&pids_lock);
    bool exists = pid_get_task(pid) != NULL;
    unlock(&pids_lock);
    if (!exists)
        return false;
    *next_entry = (struct proc_entry) {&proc_pid, .pid = pid};
    return true;
}

struct proc_dir_entry proc_root = {NULL, S_IFDIR, .readdir = proc_root_readdir, .lookup = proc_root_lookup};
