#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include "fs/proc.h"

// A small /sys, with the files programs read to learn about the machine:
// how many processors there are (OpenBLAS and numpy, glibc's get_nprocs,
// some JVMs) and whether transparent huge pages are on (jemalloc, Redis).
// Nothing in it can be changed.


static unsigned sys_cpu_count(void) {
    const char *fake = getenv("SHELLIX_FAKE_NCPU");
    if (fake != NULL && atoi(fake) > 0)
        return atoi(fake);
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (unsigned) n : 1;
}

static int sys_cpu_range(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    unsigned n = sys_cpu_count();
    if (n == 1)
        proc_printf(buf, "0\n");
    else
        proc_printf(buf, "0-%u\n", n - 1);
    return 0;
}

static int sys_cpu_kernel_max(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "%u\n", sys_cpu_count() - 1);
    return 0;
}

static int sys_cpu_offline(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "\n");
    return 0;
}

// iOS decides how memory is backed, so there are no huge pages to ask for
static int sys_thp_enabled(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "always madvise [never]\n");
    return 0;
}

static int sys_thp_defrag(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "always defer defer+madvise madvise [never]\n");
    return 0;
}

static struct proc_children sys_cpu_children = PROC_CHILDREN({
    {"kernel_max", .show = sys_cpu_kernel_max},
    {"offline", .show = sys_cpu_offline},
    {"online", .show = sys_cpu_range},
    {"possible", .show = sys_cpu_range},
    {"present", .show = sys_cpu_range},
});
static struct proc_children sys_devices_system_children = PROC_CHILDREN({
    {"cpu", S_IFDIR, .children = &sys_cpu_children},
});
static struct proc_children sys_devices_children = PROC_CHILDREN({
    {"system", S_IFDIR, .children = &sys_devices_system_children},
});
static struct proc_children sys_thp_children = PROC_CHILDREN({
    {"defrag", .show = sys_thp_defrag},
    {"enabled", .show = sys_thp_enabled},
});
static struct proc_children sys_kernel_mm_children = PROC_CHILDREN({
    {"transparent_hugepage", S_IFDIR, .children = &sys_thp_children},
});
static struct proc_children sys_kernel_children = PROC_CHILDREN({
    {"mm", S_IFDIR, .children = &sys_kernel_mm_children},
});
static struct proc_children sys_root_children = PROC_CHILDREN({
    {"devices", S_IFDIR, .children = &sys_devices_children},
    {"kernel", S_IFDIR, .children = &sys_kernel_children},
});

struct proc_dir_entry sys_root = {NULL, S_IFDIR, .children = &sys_root_children};
