#include <string.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "kernel/memory.h"
#include "util/verbosetrace.h"
#include "kernel/mm.h"
#include "kernel/resource.h"

#if ANON_MMAP_LIMIT_PAGES > 0
_Atomic long anon_page_count;

// [T-shellix-anon-cap-dynamic] Effective limit, host-tunable at boot. Defaults to
// the compile-time ceiling so builds that never call the setter keep the old
// fixed-cap behaviour.
_Atomic long anon_page_limit = ANON_MMAP_LIMIT_PAGES;

static void anon_count_check(long count);

void shellix_set_anon_page_limit(long pages) {
    if (pages <= 0)
        return; // host couldn't measure (e.g. unlimited) — keep the default
    if (pages > ANON_MMAP_LIMIT_PAGES)
        pages = ANON_MMAP_LIMIT_PAGES;
    atomic_store(&anon_page_limit, pages);
}

// [T-shellix-footprint-brake] Live memory status. stamp==0 means the host never
// fed us — legacy ledger mode. See the design note in mm.h.
static _Atomic int shellix_mem_state_v = SHELLIX_MEM_OK;
static _Atomic uint64_t shellix_mem_limit_v;
static _Atomic uint64_t shellix_mem_avail_v;
static _Atomic uint64_t shellix_mem_stamp_ms;
static _Atomic uint64_t shellix_mem_brake_since_ms; // when the brake came on
static _Atomic uint64_t shellix_mem_refused_ms;     // the last refused allocation

// Feed staleness window. A sampler that stops updating for this long is
// treated as dead and the brake engages — the governor must fail closed.
#define SHELLIX_MEM_STALE_MS 2000

static uint64_t shellix_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

bool shellix_footprint_mode(void) {
    return atomic_load(&shellix_mem_stamp_ms) != 0;
}

void shellix_set_memory_status(uint64_t limit_bytes, uint64_t avail_bytes, bool pressure_critical) {
    if (limit_bytes == 0)
        return; // host couldn't measure — don't flip modes on garbage
    int prev = atomic_load(&shellix_mem_state_v);
    int next;
    if (pressure_critical) {
        // The OS itself says memory is critical — believe it over our math.
        next = SHELLIX_MEM_BRAKE;
    } else if (avail_bytes * 10 < limit_bytes) {
        next = SHELLIX_MEM_BRAKE;                       // < 10% headroom
    } else if (prev == SHELLIX_MEM_BRAKE && avail_bytes * 100 < limit_bytes * 15) {
        next = SHELLIX_MEM_BRAKE;                       // hysteresis: exit above 15%
    } else {
        next = SHELLIX_MEM_OK;
    }
    atomic_store(&shellix_mem_limit_v, limit_bytes);
    atomic_store(&shellix_mem_avail_v, avail_bytes);
    atomic_store(&shellix_mem_state_v, next);
    if (next == SHELLIX_MEM_BRAKE && prev != SHELLIX_MEM_BRAKE)
        atomic_store(&shellix_mem_brake_since_ms, shellix_monotonic_ms());
    atomic_store(&shellix_mem_stamp_ms, shellix_monotonic_ms());
    if (next != prev)
        printk("mem: brake %s — footprint %lu MB / limit %lu MB (avail %lu MB)%s\n",
               next == SHELLIX_MEM_BRAKE ? "ENGAGED" : "released",
               (unsigned long)((limit_bytes - avail_bytes) >> 20),
               (unsigned long)(limit_bytes >> 20),
               (unsigned long)(avail_bytes >> 20),
               pressure_critical ? " [OS pressure critical]" : "");
}

bool shellix_get_memory_status(uint64_t *limit_bytes, uint64_t *avail_bytes) {
    if (!shellix_footprint_mode())
        return false;
    *limit_bytes = atomic_load(&shellix_mem_limit_v);
    *avail_bytes = atomic_load(&shellix_mem_avail_v);
    return true;
}

struct mm *proc_pid_mm(pid_t_ pid);
void proc_count_mm(struct mm *mm, unsigned long *total, unsigned long *resident, unsigned long *shared);

void shellix_oom_check(void) {
    if (!shellix_footprint_mode() || atomic_load(&shellix_mem_state_v) != SHELLIX_MEM_BRAKE)
        return;
    uint64_t now = shellix_monotonic_ms();
    // only when memory is really being refused, not just because the brake is on
    if (now - atomic_load(&shellix_mem_refused_ms) > 1000 || now - atomic_load(&shellix_mem_brake_since_ms) < 1000)
        return;
    // one at a time: give the last one's memory time to come back
    static uint64_t last_kill_ms;
    if (last_kill_ms != 0 && now - last_kill_ms < 3000)
        return;
    uint64_t limit = atomic_load(&shellix_mem_limit_v);
    uint64_t used = limit - atomic_load(&shellix_mem_avail_v);
    long limit_pages = (long) (limit / PAGE_SIZE);

    // Linux's score: memory used, plus oom_score_adj thousandths of all memory
    // memory is counted without pids_lock (see proc_pid_mm), then the
    // victim is looked up again under it
    pid_t_ victim_pid = 0;
    long victim_score = 0;
    unsigned long victim_resident = 0;
    for (pid_t_ pid = 2; pid <= MAX_PID; pid++) { // never init
        lock(&pids_lock);
        struct task *task = pid_get_task(pid);
        bool candidate = task != NULL && task->pid == task->tgid && !task->exiting && !task->zombie &&
                task->group->oom_score_adj > -1000;
        int adj = candidate ? task->group->oom_score_adj : 0;
        unlock(&pids_lock);
        if (!candidate)
            continue;
        struct mm *mm = proc_pid_mm(pid);
        if (mm == NULL)
            continue;
        unsigned long total, resident, shared;
        proc_count_mm(mm, &total, &resident, &shared);
        mm_release(mm);
        long score = (long) resident + (long) adj * limit_pages / 1000;
        if (score > victim_score) {
            victim_pid = pid;
            victim_score = score;
            victim_resident = resident;
        }
    }
    lock(&pids_lock);
    struct task *victim = victim_pid != 0 ? pid_get_task(victim_pid) : NULL;
    if (victim != NULL && (victim->exiting || victim->zombie))
        victim = NULL;
    // Only a program that clearly is the problem: holding at least a quarter
    // of what the app uses. Else (many middle-sized ones, or iOS's own use)
    // refusing new memory is all that's done, as before.
    if (victim != NULL && (uint64_t) victim_resident * PAGE_SIZE * 4 >= used) {
        last_kill_ms = now;
        printk("Out of memory: Killed process %d (%s), using %lu MB; the app was at %lu of %lu MB\n",
                victim->pid, victim->comm, (unsigned long) ((uint64_t) victim_resident * PAGE_SIZE >> 20),
                (unsigned long) (used >> 20), (unsigned long) (limit >> 20));
        send_signal(victim, SIGKILL_, (struct siginfo_) {.code = SI_KERNEL_});
    }
    unlock(&pids_lock);
}

bool shellix_mem_commit_ok(uint64_t bytes) {
    uint64_t stamp = atomic_load(&shellix_mem_stamp_ms);
    if (stamp == 0)
        return true;   // legacy mode: the ledger check in anon_pages_reserve decides
    uint64_t limit = atomic_load(&shellix_mem_limit_v);
    // Sanity gate: one request larger than the entire allowance can never be
    // dirtied safely — give it a clean upfront ENOMEM (malloc returns NULL)
    // instead of admitting it and killing the process mid-memset later.
    if (limit != 0 && bytes > limit)
        return false;
    if (shellix_monotonic_ms() - stamp > SHELLIX_MEM_STALE_MS)
        return false;  // dead sampler fails closed
    return atomic_load(&shellix_mem_state_v) == SHELLIX_MEM_OK;
}

// Check-and-add under the runtime limit. CAS loop rather than fetch_add so a
// refusal adds nothing — the old blind fetch_add sites both leaked count on
// the failure path and (worse) let paths that "only account" sail past the
// limit entirely, which is how the 2026-08-25 jsonnet compile grew a 2GB+
// footprint with the cap nominally in place.
//
// [T-shellix-footprint-brake] Two admission regimes share this single choke
// point. In footprint mode the decision comes from shellix_mem_commit_ok()
// (live jetsam headroom) and the counter is accounting only — a plain add,
// no limit comparison, because the whole point of the redesign is that
// COMMITMENT is not what kills the app, dirty footprint is. Legacy mode
// (host never installed a feed: tests, Linux CLI) keeps the ledger check
// bit-for-bit as before.
bool anon_pages_reserve(long pages) {
    if (shellix_footprint_mode()) {
        if (!shellix_mem_commit_ok((uint64_t)pages * PAGE_SIZE)) {
            atomic_store(&shellix_mem_refused_ms, shellix_monotonic_ms());
            return false;
        }
        atomic_fetch_add(&anon_page_count, pages);
        anon_pages_precharged(pages);
        return true;
    }
    long limit = atomic_load(&anon_page_limit);
    long count = atomic_load(&anon_page_count);
    anon_count_check(count);
    do {
        if (count + pages > limit)
            return false;
    } while (!atomic_compare_exchange_weak(&anon_page_count, &count, count + pages));
    // Tell pt_map_nothing this much is already accounted for, so the pages it
    // is about to map are not charged a second time.
    anon_pages_precharged(pages);
    return true;
}

void anon_pages_unreserve(long pages) {
    atomic_fetch_sub(&anon_page_count, pages);
}

// [T-shellix-anon-count-negative] Handoff between "reserved by a caller enforcing
// the cap" and "charged because pages were actually mapped".
//
// pt_map_nothing charges every page it maps. Callers that reserve FIRST (to
// refuse the allocation before doing any work) would otherwise be counted
// twice, so they park the reservation here and pt_map_nothing consumes it.
// Thread-local because the reserve and the map always happen on the same
// thread, back to back, under mem->lock — a global would let two concurrent
// mappers steal each other's credit.
static __thread long anon_precharged_pages;

void anon_pages_precharged(long pages) {
    anon_precharged_pages = pages;
}

long anon_pages_precharge_peek(void) {
    return anon_precharged_pages;
}

void anon_pages_charge_mapped(long pages) {
    long credit = anon_precharged_pages;
    anon_precharged_pages = 0;
    if (credit >= pages)
        return;              // fully covered by the caller's reservation
    atomic_fetch_add(&anon_page_count, pages - credit);
}

// Fail loudly when the invariant breaks instead of silently granting memory.
// Called from the cap check, which is the point where a negative count would
// start handing out free headroom.
static void anon_count_check(long count) {
    if (count >= 0)
        return;
    static _Atomic bool reported;
    bool expected = false;
    if (atomic_compare_exchange_strong(&reported, &expected, true)) {
        printk("mmap: BUG anon_page_count went NEGATIVE (%ld pages) — "
               "charge/uncharge asymmetry; the cap is now granting free "
               "headroom. Clamping to 0.\n", count);
        assert(count >= 0);
    }
    // Release builds (NDEBUG) keep running: clamp so the cap still holds a
    // line rather than authorising unbounded memory.
    long expected_count = count;
    atomic_compare_exchange_strong(&anon_page_count, &expected_count, 0);
}

// [T-shellix-anon-cap-above-jetsam] Announce the moment the cap actually bites.
//
// Without this the guest just sees ENOMEM and the app log says nothing, so a
// runaway allocation is indistinguishable from a bug in the user's script —
// which is exactly how the 2026-08-24 report was first misread. Rate-limited
// because a process hitting the ceiling typically retries in a tight loop.
static void anon_limit_report(const char *where, long requested_pages) {
    // [T-shellix-footprint-brake] In footprint mode the refusal has nothing to do
    // with the ledger, so the "cap/ceiling" line below would be misinformation
    // — report the actual reason (brake / stale feed / oversized ask), rate
    // limited by time since the counter no longer tracks the trigger.
    if (shellix_footprint_mode()) {
        static _Atomic uint64_t last_ms;
        uint64_t now = shellix_monotonic_ms();
        uint64_t prev_ms = atomic_load(&last_ms);
        if (now - prev_ms < 2000)
            return;
        atomic_store(&last_ms, now);
        uint64_t limit = atomic_load(&shellix_mem_limit_v);
        uint64_t avail = atomic_load(&shellix_mem_avail_v);
        bool stale = now - atomic_load(&shellix_mem_stamp_ms) > SHELLIX_MEM_STALE_MS;
        printk("mmap: memory brake refused %s — requested %ld pages, app footprint "
               "%lu MB / limit %lu MB (avail %lu MB)%s. Failing the guest allocation "
               "to keep the app below the jetsam line.\n",
               where, requested_pages,
               (unsigned long)((limit - avail) >> 20), (unsigned long)(limit >> 20),
               (unsigned long)(avail >> 20),
               stale ? " [sampler stale — failing closed]" : "");
        return;
    }
    static _Atomic long last_report_pages;
    long count = atomic_load(&anon_page_count);
    long prev = atomic_load(&last_report_pages);
    // One line per 16MB of movement in the high-water mark, so a retry storm
    // does not itself become the thing that floods the log.
    if (count > prev - 4096 && count < prev + 4096)
        return;
    atomic_store(&last_report_pages, count);
    long limit = atomic_load(&anon_page_limit);
    // [T-shellix-anon-cap-page-units] Report HOST megabytes: each counted guest
    // page occupies a full host page, so `pages / 256` (pages x 4KB) understates
    // the real footprint by 4x on a 16KB-page device and made the previous log
    // line agree with a cap that was itself wrong.
    long kb_per_page = (long)getpagesize() / 1024;
    printk("mmap: anonymous page cap reached in %s — in use %ld pages (%ld MB host), "
           "requested %ld pages (%ld MB host), cap %ld pages (%ld MB host, "
           "ceiling %ld MB host). Failing the guest allocation instead of "
           "letting the host app be killed by jetsam.\n",
           where, count, count * kb_per_page / 1024,
           requested_pages, requested_pages * kb_per_page / 1024,
           limit, limit * kb_per_page / 1024,
           (long)ANON_MMAP_LIMIT_PAGES * kb_per_page / 1024);
}
#endif

// [T-shellix-mm-diag] Source of `struct mm` identities. Starts at 1 so that 0 is
// never a live seq — a log line with seq=0 means the object was already
// released (mm_release_from zeroes it) or never initialised.
static _Atomic uint64_t g_mm_seq = 1;

struct mm *mm_new() {
    struct mm *mm = malloc(sizeof(struct mm));
    if (mm == NULL)
        return NULL;
    mm->seq = atomic_fetch_add(&g_mm_seq, 1);
    mem_init(&mm->mem);
    mm->start_brk = mm->brk = 0; // should get overwritten by exec
    mm->exefile = NULL;
    mm->refcount = 1;
    return mm;
}

struct mm *mm_copy(struct mm *mm) {
    struct mm *new_mm = malloc(sizeof(struct mm));
    if (new_mm == NULL)
        return NULL;
    *new_mm = *mm;
    // Fix wrlock_init failing because it thinks it's reinitializing the same lock
    memset(&new_mm->mem.lock, 0, sizeof(new_mm->mem.lock));
    new_mm->refcount = 1;
    // [T-shellix-mm-diag] A COW clone is its own object: it must NOT inherit the
    // parent's seq, or a fork would make two live mms share one identity and
    // the "same seq twice" rule would fire on every fork+exit pair.
    new_mm->seq = atomic_fetch_add(&g_mm_seq, 1);
    mem_init(&new_mm->mem);
    fd_retain(new_mm->exefile);
    write_wrlock(&mm->mem.lock);
    pt_copy_on_write(&mm->mem, &new_mm->mem, 0, MEM_PAGES);
    write_wrunlock(&mm->mem.lock);
    return new_mm;
}

void mm_retain(struct mm *mm) {
    mm->refcount++;
}

// [T-shellix-mm-diag] Same as mm_release, but names the release path so the
// log can tell do_exit / exec / cleanup_handler apart when two of them race
// on one mm (the mem_destroy brk #1 investigation, analysis §10).
void mm_release_from(struct mm *mm, const char *caller) {
    // [T-shellix-mm-diag] Unconditional entry line, BEFORE the decrement, so a
    // second release on an already-freed object is visible without waiting
    // for a crash: it shows up as the same seq twice, the second with
    // refcount_before=0 (or a wrapped UINT_MAX after the unsigned decrement).
    uint64_t seq = mm->seq;
    unsigned before = atomic_load(&mm->refcount);
    // [T-ios-log-verbose-tier] 3 lines per process exit is too much for the
    // logger under a fork storm (LoggingManager dropped chunks and shellix_vprintk
    // showed up as a mutex waiter); the rare SAFETY-VALVE/DEFERRED-RELEASE
    // lines stay unconditional.
    if (shellix_verbose_trace_enabled)
    printk("[Shellix][MM-RELEASE-ENTER] pid=%d mm=%p seq=%llu refcount_before=%u, caller=%s\n",
           current ? current->pid : -1, (void *) mm,
           (unsigned long long) seq, before, caller);
    unsigned left = --mm->refcount;
    if (left == 0) {
        if (shellix_verbose_trace_enabled)
        printk("[Shellix][MM-RELEASE] pid=%d mm=%p seq=%llu refcount→0, caller=%s\n",
               current ? current->pid : -1, (void *) mm,
               (unsigned long long) seq, caller);
        if (mm->exefile != NULL)
            fd_close(mm->exefile);
        mem_destroy(&mm->mem);
        // Poison the identity before handing the memory back to malloc: if
        // anything releases this object again, its seq reads 0 rather than a
        // plausible live value.
        mm->seq = 0;
        free(mm);
    }
}

void mm_release(struct mm *mm) {
    mm_release_from(mm, "unknown");
}

// fd is only used if flags doesn't have MMAP_ANONYMOUS. Must be called with the mem write-locked.
addr_t mmap_fd(struct fd *fd, addr_t addr, uint64_t len, dword_t prot, dword_t flags, qword_t offset) {
    int err;
    pages_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    if (!pages) return _EINVAL;
    extern bool shellix_exec_trace(void);
    if (shellix_exec_trace() && len >= 0x200000ULL) {
        fprintf(stderr, "MMAP: pid=%d addr=0x%llx len=0x%llx prot=0x%x flags=0x%x\n",
                current->pid,
                (unsigned long long)addr,
                (unsigned long long)len,
                prot, flags);
    }
    page_t page;
    // MAP_FIXED_NOREPLACE: exactly this address, but never over a mapping
    // that's already there (EEXIST). It was taken as a hint, so the mapping
    // silently went somewhere else.
    if (flags & MMAP_FIXED_NOREPLACE) {
        if (addr == 0 || PGOFFSET(addr) != 0)
            return _EINVAL;
        if (!pt_is_hole(current->mem, PAGE(addr), pages))
            return _EEXIST;
        flags |= MMAP_FIXED;
    }
    if (addr != 0) {
        if (PGOFFSET(addr) != 0)
            return _EINVAL;
        page = PAGE(addr);
        // Reject hints that would overlap the stack region in low 4GB
        // or exceed the 48-bit user address limit.
        // Hints within low 4GB (up to the stack) are unchanged — V8
        // Wasm guard regions use those. Hints above 4GB are now
        // honoured (Go's arena hints at 0x4000000000, 0x14000000000…
        // need to be placed where asked so the runtime's scavengeIndex
        // metadata is consistent with the actual arena layout).
        bool low_hint = (page < 0x100000);  // < 4GB
        if (low_hint) {
            if (page + pages > STACK_TOP_PAGE) {
                if (flags & MMAP_FIXED)
                    return _ENOMEM;
                addr = 0;
                page = 0;
            }
        } else {
            if (page + pages > USER_ADDR_MAX_PAGE) {
                if (flags & MMAP_FIXED)
                    return _ENOMEM;
                addr = 0;
                page = 0;
            }
        }
        if (addr != 0 && !(flags & MMAP_FIXED) && !pt_is_hole(current->mem, page, pages))
            addr = 0;
    }
    if (addr == 0) {
        // V8 reserves its heap cage with:
        //     mmap(NULL, chunk_size, PROT_NONE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)
        //     (typical chunk_size: 128MB, reserved before mprotect'ing
        //      sub-regions RW as it allocates).
        // Node 22 is built without pointer compression, so V8 stores
        // full 64-bit tagged pointers into heap slots. If the cage
        // lives in low 4GB (0xc0000000..0xd0000000), a slot that
        // accidentally holds a small integer 0x00c36a73 looks like a
        // valid heap pointer and V8 derefs it into unmapped memory.
        // Placing the cage above 4GB makes such stray values obviously
        // non-canonical so V8's own `ptr & kHeapObjectTagMask` checks
        // catch them before deref.
        //
        // Match criteria (conservative, only V8-cage shape):
        //  * PROT_NONE reservation
        //  * private + anonymous
        //  * ≥ 128MB (0x8000 pages). V8 reserves 128MB+ chunks; Go
        //    arenas default to 64MB and need to stay in low 4GB
        //    because the Go runtime's arenaIndex / scavengeIndex
        //    metadata is laid out with that assumption.
        bool is_v8_cage_reservation =
            prot == 0 &&
            (flags & (MMAP_PRIVATE | MMAP_ANONYMOUS))
                == (MMAP_PRIVATE | MMAP_ANONYMOUS) &&
            !(flags & MMAP_SHARED) &&
            pages >= 0x8000;  // 128MB
        if (is_v8_cage_reservation)
            page = pt_find_hole_for_reservation(current->mem, pages);
        else
            page = pt_find_hole(current->mem, pages);
        if (page == BAD_PAGE)
            return _ENOMEM;
    }

    if (flags & MMAP_SHARED)
        prot |= P_SHARED;

    if (flags & MMAP_ANONYMOUS) {
        // PROT_NONE mappings (guard regions) don't consume real memory,
        // so don't count them against the anonymous page limit.
        bool is_prot_none = !(prot & P_READ) && !(prot & P_WRITE) && !(prot & P_EXEC);
        if ((flags & MMAP_NORESERVE) && pages > 0x10000) {
            pages_t align_pages = pages;
            if (align_pages > 0x40000) align_pages = 0x40000;
            page_t aligned = (page / align_pages) * align_pages;
            if (aligned >= MMAP_HOLE_END && pt_is_hole(current->mem, aligned, pages))
                page = aligned;
            if ((err = pt_map_lazy(current->mem, page, pages, prot)) < 0)
                return err;
            return page << PAGE_BITS;
        }
        // Large PROT_NONE reservations (V8 heap cage chunks) use lazy
        // mapping even without MAP_NORESERVE. V8 reserves 128MB
        // chunks with PROT_NONE then mprotect's sub-regions RW as it
        // allocates. Allocating all 128MB of host memory up front
        // would waste ~640MB per node process; track the region as a
        // mem_reservation instead and demand-map each page on first
        // mprotect/touch. The INT_GPF write-fault demand-map path
        // uses mem_find_reservation to detect cage pages.
        if (is_prot_none && pages >= 0x8000) {
            if ((err = pt_map_lazy(current->mem, page, pages, prot)) < 0)
                return err;
            return page << PAGE_BITS;
        }
#if ANON_MMAP_LIMIT_PAGES > 0
        if (!is_prot_none && !anon_pages_reserve((long)pages)) {
            anon_limit_report("mmap", (long)pages);
            return _ENOMEM;
        }
#endif
        if ((err = pt_map_nothing(current->mem, page, pages, prot)) < 0) {
#if ANON_MMAP_LIMIT_PAGES > 0
            if (!is_prot_none)
                anon_pages_unreserve((long)pages);
#endif
            return err;
        }
    } else {
        if (fd->ops->mmap == NULL)
            return _ENODEV;
        if ((err = fd->ops->mmap(fd, current->mem, page, pages, offset, prot, flags)) < 0)
            return err;
        mem_pt(current->mem, page)->data->fd = fd_retain(fd);
        mem_pt(current->mem, page)->data->file_offset = offset;
    }
    return page << PAGE_BITS;
}

// RLIMIT_AS (ulimit -v): the most memory a process may have mapped. Lets
// someone keep one program from using up the memory the whole app shares.
static bool over_as_limit(struct mem *mem, uint64_t more_bytes) {
    rlim_t_ limit = current->group->limits[RLIMIT_AS_].cur;
    if (limit == RLIM_INFINITY_)
        return false;
    return (uint64_t) mem->page_count * PAGE_SIZE + more_bytes > limit;
}

static addr_t do_mmap(addr_t addr, uint64_t len, dword_t prot, dword_t flags, fd_t fd_no, qword_t offset) {
    if (over_as_limit(current->mem, len))
        return _ENOMEM;
    struct fd *fd = NULL;
    if (!(flags & MMAP_ANONYMOUS)) {
        fd = f_get(fd_no);
        if (fd == NULL)
            return _EBADF;
    }
    return mmap_fd(fd, addr, len, prot, flags, offset);
}

static addr_t mmap_common(addr_t addr, dword_t len, dword_t prot, dword_t flags, fd_t fd_no, dword_t offset) {
    STRACE("mmap(0x%x, 0x%x, 0x%x, 0x%x, %d, %d)", addr, len, prot, flags, fd_no, offset);
    if (len == 0)
        return _EINVAL;
    if (prot & ~P_RWX)
        return _EINVAL;
    if ((flags & MMAP_PRIVATE) && (flags & MMAP_SHARED))
        return _EINVAL;

    write_wrlock(&current->mem->lock);
    addr_t res = do_mmap(addr, len, prot, flags, fd_no, offset);
    write_wrunlock(&current->mem->lock);
    return res;
}

addr_t sys_mmap2(addr_t addr, dword_t len, dword_t prot, dword_t flags, fd_t fd_no, dword_t offset) {
    return mmap_common(addr, len, prot, flags, fd_no, offset << PAGE_BITS);
}

// ARM64 mmap syscall: offset is passed directly (not shifted like mmap2)
// and takes 6 direct arguments (not a pointer to a struct like x86 mmap)
addr_t sys_mmap64(addr_t addr, addr_t len, dword_t prot, dword_t flags, fd_t fd_no, qword_t offset) {
    STRACE("mmap64(0x%llx, 0x%llx, 0x%x, 0x%x, %d, 0x%llx)", (unsigned long long)addr, (unsigned long long)len, prot, flags, fd_no, (unsigned long long)offset);
    if (len == 0)
        return _EINVAL;
    if (prot & ~P_RWX)
        return _EINVAL;
    if ((flags & MMAP_PRIVATE) && (flags & MMAP_SHARED))
        return _EINVAL;

    write_wrlock(&current->mem->lock);
    addr_t res = do_mmap(addr, len, prot, flags, fd_no, offset);
    write_wrunlock(&current->mem->lock);
    return res;
}

struct mmap_arg_struct {
    dword_t addr, len, prot, flags, fd, offset;
};

addr_t sys_mmap(addr_t args_addr) {
    struct mmap_arg_struct args;
    if (user_get(args_addr, args))
        return _EFAULT;
    return mmap_common(args.addr, args.len, args.prot, args.flags, args.fd, args.offset);
}

// Diagnostic (SHELLIX_VMA_TRACE=1): log munmap/madvise/mprotect that touch a
// file-backed mapping. Used to track how guest runtimes reclaim file-backed
// regions (e.g. bun MADV_DONTNEED'ing its embedded bytecode cache).
static int vma_trace_hits_file(addr_t addr, addr_t len) {
    extern char *getenv(const char *);
    if (!getenv("SHELLIX_VMA_TRACE")) return 0;
    addr_t end = addr + len;
    int found = 0;
    read_wrlock(&current->mem->lock);
    for (addr_t p = addr; p < end && !found; p += PAGE_SIZE) {
        struct pt_entry *pt = mem_pt(current->mem, PAGE(p));
        if (pt != NULL && !(pt->flags & P_ANONYMOUS) &&
                pt->data != NULL && pt->data->fd != NULL)
            found = 1;
    }
    read_wrunlock(&current->mem->lock);
    return found;
}

int_t sys_munmap(addr_t addr, addr_t len) {
    STRACE("munmap(0x%llx, 0x%llx)", (unsigned long long)addr, (unsigned long long)len);
    if (vma_trace_hits_file(addr, len))
        fprintf(stderr, "[vma] munmap(0x%llx, 0x%llx) [file-backed] pid=%d\n",
                (unsigned long long)addr, (unsigned long long)len, current->pid);
    if (getenv("SHELLIX_PROT_TRACE")) {
        addr_t end = addr + len;
        if (end > 0xed000000ULL && addr < 0xf0000000ULL) {
            fprintf(stderr, "[PROT_TRACE] munmap(0x%llx, 0x%llx)\n",
                    (unsigned long long)addr, (unsigned long long)len);
        }
    }
    pages_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    if (len == 0)
        return _EINVAL;
    write_wrlock(&current->mem->lock);
    int err = pt_unmap_always(current->mem, PAGE(addr), pages);
    write_wrunlock(&current->mem->lock);
    if (err < 0)
        return _EINVAL;
    return 0;
}

#define MREMAP_MAYMOVE_ 1
#define MREMAP_FIXED_ 2
#define MREMAP_DONTUNMAP_ 4

// Copies a moved mapping. A page that can't be read was never touched (a lazy
// one), so it stays zero in the new place.
static void mremap_copy(addr_t from, addr_t to, addr_t len) {
    size_t chunk = 256 * 1024;
    char *buf = malloc(chunk);
    if (buf == NULL)
        chunk = PAGE_SIZE, buf = malloc(chunk);
    for (addr_t done = 0; done < len; done += chunk) {
        size_t n = len - done < chunk ? len - done : chunk;
        if (user_read(from + done, buf, n) == 0) {
            user_write(to + done, buf, n);
            continue;
        }
        for (size_t page = 0; page < n; page += PAGE_SIZE) {
            size_t m = n - page < PAGE_SIZE ? n - page : PAGE_SIZE;
            if (user_read(from + done + page, buf, m) == 0)
                user_write(to + done + page, buf, m);
        }
    }
    free(buf);
}

// MREMAP_FIXED (move to new_addr, replacing what's there) and
// MREMAP_DONTUNMAP (move, and leave the old range mapped but empty). The
// pages themselves move, as in Linux's move_vma, so a file or shared mapping
// stays shared and nothing is copied.
static addr_t mremap_move(addr_t addr, pages_t old_pages, pages_t new_pages, dword_t flags, addr_t new_addr) {
    struct mem *mem = current->mem;
    page_t from = PAGE(addr);
    if ((flags & MREMAP_FIXED_) && PGOFFSET(new_addr) != 0)
        return _EINVAL;
    page_t to = PAGE(new_addr);
    if ((flags & MREMAP_FIXED_) && (to >= MEM_PAGES || new_pages > MEM_PAGES - to))
        return _EINVAL;
    // like Linux, the old and new ranges can't overlap
    if ((flags & MREMAP_FIXED_) && to < from + old_pages && from < to + new_pages)
        return _EINVAL;

    write_wrlock(&mem->lock);
    // all of the old range has to be mapped
    unsigned pt_flags = 0;
    bool private_anon = true;
    for (page_t page = from; page < from + old_pages; page++) {
        struct pt_entry *entry = mem_pt(mem, page);
        struct mem_reservation *r = entry ? NULL : mem_find_reservation(mem, page);
        if (entry == NULL && r == NULL) {
            write_wrunlock(&mem->lock);
            return _EFAULT;
        }
        unsigned f = entry ? entry->flags : r->flags;
        if (page == from)
            pt_flags = f;
        if (!(f & P_ANONYMOUS) || (f & P_SHARED))
            private_anon = false;
    }
    // Linux before 5.13 took DONTUNMAP only for private anonymous memory:
    // the old range is refilled with zero pages, which is only right there
    if ((flags & MREMAP_DONTUNMAP_) && !private_anon) {
        write_wrunlock(&mem->lock);
        return _EINVAL;
    }
    // only private anonymous memory grows (see sys_mremap)
    if (new_pages > old_pages && !private_anon) {
        write_wrunlock(&mem->lock);
        return _ENOMEM;
    }
    if (!(flags & MREMAP_FIXED_)) {
        to = pt_find_hole(mem, new_pages);
        if (to == BAD_PAGE) {
            write_wrunlock(&mem->lock);
            return _ENOMEM;
        }
    }

    unsigned new_flags = pt_flags & ~(P_COW | P_CODE | P_ANONYMOUS);
    pages_t moved = new_pages < old_pages ? new_pages : old_pages;
    if (new_pages < old_pages)
        pt_unmap_always(mem, from + new_pages, old_pages - new_pages);
    if (flags & MREMAP_FIXED_)
        pt_unmap_always(mem, to, new_pages);
    int err = pt_move(mem, from, to, moved);
    if (err >= 0 && new_pages > old_pages)
        err = pt_map_nothing(mem, to + old_pages, new_pages - old_pages, new_flags);
    if (err >= 0 && (flags & MREMAP_DONTUNMAP_))
        err = pt_map_nothing(mem, from, old_pages, new_flags);
    write_wrunlock(&mem->lock);
    if (err < 0)
        return err;
    return (addr_t) to << PAGE_BITS;
}

addr_t sys_mremap(addr_t addr, addr_t old_len, addr_t new_len, dword_t flags, addr_t fixed_addr) {
    STRACE("mremap(%#llx, %#llx, %#llx, %d, %#llx)", (unsigned long long) addr,
            (unsigned long long) old_len, (unsigned long long) new_len, flags,
            (unsigned long long) fixed_addr);
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    if (flags & ~(MREMAP_MAYMOVE_ | MREMAP_FIXED_ | MREMAP_DONTUNMAP_))
        return _EINVAL;
    if ((flags & (MREMAP_FIXED_ | MREMAP_DONTUNMAP_)) && !(flags & MREMAP_MAYMOVE_))
        return _EINVAL;
    // DONTUNMAP keeps the size, as in Linux
    if ((flags & MREMAP_DONTUNMAP_) && PAGE_ROUND_UP(old_len) != PAGE_ROUND_UP(new_len))
        return _EINVAL;
    if ((flags & (MREMAP_FIXED_ | MREMAP_DONTUNMAP_)) && new_len != 0 && old_len != 0)
        return mremap_move(addr, PAGE_ROUND_UP(old_len), PAGE_ROUND_UP(new_len), flags, fixed_addr);
    if (new_len == 0 || old_len == 0)
        return _EINVAL;
    pages_t old_pages = PAGE_ROUND_UP(old_len);
    pages_t new_pages = PAGE_ROUND_UP(new_len);

    write_wrlock(&current->mem->lock);
    // shrinking always works
    if (new_pages <= old_pages) {
        int err = 0;
        if (new_pages < old_pages)
            err = pt_unmap(current->mem, PAGE(addr) + new_pages, old_pages - new_pages);
        write_wrunlock(&current->mem->lock);
        return err < 0 ? _EFAULT : addr;
    }

    // all of it has to be one mapping
    struct pt_entry *entry = mem_pt(current->mem, PAGE(addr));
    if (entry == NULL) {
        write_wrunlock(&current->mem->lock);
        return _EFAULT;
    }
    unsigned pt_flags = entry->flags;
    for (page_t page = PAGE(addr); page < PAGE(addr) + old_pages; page++) {
        entry = mem_pt(current->mem, page);
        if (entry == NULL || entry->flags != pt_flags) {
            write_wrunlock(&current->mem->lock);
            return _EFAULT;
        }
    }
    // Only private anonymous memory grows. Others fail like a full address
    // space, so the program falls back to a new mapping and a copy.
    if (!(pt_flags & P_ANONYMOUS) || (pt_flags & P_SHARED)) {
        write_wrunlock(&current->mem->lock);
        return _ENOMEM;
    }

    page_t extra_start = PAGE(addr) + old_pages;
    pages_t extra_pages = new_pages - old_pages;
    if (pt_is_hole(current->mem, extra_start, extra_pages)) {
        int err = pt_map_nothing(current->mem, extra_start, extra_pages, pt_flags);
        write_wrunlock(&current->mem->lock);
        return err < 0 ? err : addr;
    }
    write_wrunlock(&current->mem->lock);
    if (!(flags & MREMAP_MAYMOVE_))
        return _ENOMEM;

    // Move it: a new mapping, the data copied over, and the old one gone
    int prot = pt_flags & P_RWX;
    addr_t new_addr = sys_mmap64(0, (addr_t) new_pages << PAGE_BITS, prot | P_WRITE,
            MMAP_PRIVATE | MMAP_ANONYMOUS, -1, 0);
    if ((int64_t) new_addr < 0 && (int64_t) new_addr >= -4095)
        return new_addr;
    mremap_copy(addr, new_addr, (addr_t) old_pages << PAGE_BITS);
    if (!(prot & P_WRITE))
        sys_mprotect(new_addr, (addr_t) new_pages << PAGE_BITS, prot);
    sys_munmap(addr, (addr_t) old_pages << PAGE_BITS);
    return new_addr;
}

int_t sys_mprotect(addr_t addr, addr_t len, int_t prot) {
    STRACE("mprotect(0x%llx, 0x%llx, 0x%x)", (unsigned long long)addr, (unsigned long long)len, prot);
    if (getenv("SHELLIX_PROT_TRACE")) {
        // Trace mprotect that touches the node binary range (V8 codespace candidate).
        addr_t end = addr + len;
        if (end > 0xed000000ULL && addr < 0xf0000000ULL) {
            fprintf(stderr, "[PROT_TRACE] mprotect(0x%llx, 0x%llx, prot=0x%x)\n",
                    (unsigned long long)addr, (unsigned long long)len, prot);
        }
    }
    if (vma_trace_hits_file(addr, len))
        fprintf(stderr, "[vma] mprotect(0x%llx, 0x%llx, prot=0x%x) [file-backed] pid=%d\n",
                (unsigned long long)addr, (unsigned long long)len, prot, current->pid);
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    if (prot & ~P_RWX)
        return _EINVAL;
    pages_t pages = PAGE_ROUND_UP(len);
    write_wrlock(&current->mem->lock);
    int err = pt_set_flags(current->mem, PAGE(addr), pages, prot);
    write_wrunlock(&current->mem->lock);
    return err;
}

// Programs often do this to memory they've barely used. Writing zeros to it would make the
// host allocate all of it, so ask the host to only clear what's there.
static void zero_host_memory(char *ptr, size_t size) {
#ifdef MADV_ZERO
    if (size >= 4 * real_page_size) {
        size_t before = -(uintptr_t) ptr & (real_page_size - 1);
        size_t middle = (size - before) & ~(real_page_size - 1);
        if (madvise(ptr + before, middle, MADV_ZERO) == 0) {
            memset(ptr, 0, before);
            memset(ptr + before + middle, 0, size - before - middle);
            return;
        }
    }
#endif
    if (size != 0)
        memset(ptr, 0, size);
}

dword_t sys_madvise(addr_t addr, dword_t len, dword_t advice) {
    STRACE("madvise(0x%llx, 0x%x, %d)", (unsigned long long)addr, len, advice);
    if (advice == 4 && vma_trace_hits_file(addr, len))
        fprintf(stderr, "[vma] madvise(0x%llx, 0x%x, DONTNEED) [file-backed] pid=%d\n",
                (unsigned long long)addr, len, current->pid);
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    // Linux returns ENOMEM if any page in the range is not part of a mapping.
    // This is load-bearing, not pedantry: musl's pthread_getattr_np probes the
    // main-thread stack extent one page at a time with madvise(MADV_NORMAL)
    // and relies on ENOMEM at the first unmapped page. Always returning
    // success made it report the stack as RLIMIT_STACK-sized (128MB); bun then
    // moves SP to that "bottom" and zeroes the whole range, faulting at the
    // rlimit boundary (deterministic startup SIGSEGV at stack_top - 128MB).
    // Lazy reservations count as mapped — natively they'd be PROT_NONE VMAs.
    {
        read_wrlock(&current->mem->lock);
        for (page_t page = PAGE(addr); page < PAGE(addr) + PAGE_ROUND_UP(len); page++) {
            if (mem_pt(current->mem, page) == NULL &&
                    mem_find_reservation(current->mem, page) == NULL) {
                read_wrunlock(&current->mem->lock);
                return _ENOMEM;
            }
        }
        read_wrunlock(&current->mem->lock);
    }
    // MADV_FREE (8) is purely advisory: the kernel MAY reclaim the pages under
    // memory pressure, but until then reads still return the old contents.
    // Eagerly zeroing them is both wrong (a subsequent read that races the
    // reclaim must see either old-or-zero, never a torn mix) and dangerous
    // under threads — another thread aliasing the page via a live TLB entry
    // would observe it turn to zero mid-computation. JSC's scavenger uses
    // MADV_FREE heavily; treat it as a no-op (safe: we just keep the memory).
    if (advice == 8 /* MADV_FREE */)
        return 0;

    // Diagnostic: SHELLIX_NO_DONTNEED=1 treats MADV_DONTNEED as a no-op (like
    // MADV_FREE) to test whether the in-place zeroing loses concurrent writes.
    {
        static int no_dontneed = -1;
        if (no_dontneed == -1) {
            const char *e = getenv("SHELLIX_NO_DONTNEED");
            no_dontneed = (e && e[0] == '1') ? 1 : 0;
        }
        if (no_dontneed && advice == 4)
            return 0;
    }
    if (advice == 4 /* MADV_DONTNEED */) {
        // MADV_DONTNEED semantics differ by mapping type:
        //   - ANONYMOUS private: the next access must see zero-fill. We zero
        //     the backing in place.
        //   - FILE-BACKED private (MAP_PRIVATE over a file): DONTNEED discards
        //     the private (CoW) copy so the NEXT access re-reads the ORIGINAL
        //     FILE CONTENTS — NOT zero. bun does exactly this to reclaim the
        //     physical pages of its embedded bytecode cache (.bun section, a
        //     164MB MAP_PRIVATE file mapping) after decoding, expecting the
        //     bytes to transparently page back in. Zeroing them here corrupted
        //     the cache mid-decode → UnlinkedCodeBlock numCalleeLocals read as
        //     0 → llint prologue stack-frame underflow → SIGSEGV (the
        //     a Bun program crash). For a private file mapping whose pages we
        //     haven't diverged from the file (the common read-only case), the
        //     file contents are already present in the backing, so restoring
        //     original file content is a no-op — safest is to leave them.
        // MADV_DONTNEED is issued on HUGE mappings (bun MADV_DONTNEEDs its
        // ~248MB embedded .bun bytecode cache on exit = ~60k pages), so the
        // per-page cost dominates. Two rules keep it cheap, both established by
        // history and re-confirmed here:
        //   1. Walk under a READ lock, not a write lock. Only the rare page that
        //      actually needs zeroing takes a brief write lock. A per-page write
        //      lock over 60k pages contends hard with the JIT reader threads and,
        //      on-device, shows up as a multi-second exit stall.
        //   2. Skip pages that don't need work:
        //      - not in the page table (lazy/unmaterialized) — a demand-faulted
        //        page is already zero (fix 5ab5c2d7).
        //      - file-backed private — MUST NOT be zeroed (zeroing bun's cache
        //        is the original ad9cdf74 crash); preserving it already yields
        //        the correct (clean) contents. We deliberately do NOT pread each
        //        page to emulate the dirty-page revert: that reintroduced a
        //        ~60k-synchronous-read exit hang (a Bun program printed its version
        //        then never returned, main thread parked in sys_madvise→pread).
        //   3. Clear memory that's contiguous on the host all at once, see
        //      zero_host_memory. Let go of the lock now and then.
        struct mem *mem = current->mem;
        page_t end = PAGE(addr) + PAGE_ROUND_UP(len);
        bool any = false;
        for (page_t page = PAGE(addr); page < end; ) {
            page_t chunk_end = end - page > 1024 ? page + 1024 : end;
            char *run = NULL;
            size_t run_size = 0;
            read_wrlock(&mem->lock);
            for (; page < chunk_end; page++) {
                struct pt_entry *pt = mem_pt(mem, page);
                // Shared memory keeps its contents
                if (pt == NULL || pt->flags & P_SHARED ||
                        (!(pt->flags & P_ANONYMOUS) && pt->data != NULL && pt->data->fd != NULL))
                    continue;
                if (!P_WRITABLE(pt->flags) || pt->flags & P_CODE) {
                    // mem_ptr can let go of the lock, so finish the run first
                    zero_host_memory(run, run_size);
                    run_size = 0;
                }
                char *ptr = mem_ptr(mem, (addr_t) page << PAGE_BITS, MEM_WRITE);
                if (ptr == NULL)
                    continue;
                any = true;
                if (run_size == 0 || ptr != run + run_size) {
                    zero_host_memory(run, run_size);
                    run = ptr;
                    run_size = 0;
                }
                run_size += PAGE_SIZE;
            }
            zero_host_memory(run, run_size);
            read_wrunlock(&mem->lock);
        }
        if (any)
            mem_changed_pub(current->mem);
    }
    return 0;
}

dword_t sys_mbind(addr_t UNUSED(addr), dword_t UNUSED(len), int_t UNUSED(mode),
        addr_t UNUSED(nodemask), dword_t UNUSED(maxnode), uint_t UNUSED(flags)) {
    return 0;
}

// remap_file_pages(2). Linux 5.10 does this by mapping the file again over
// part of a shared mapping of it, and so does this.
#define MAP_NONBLOCK_ 0x10000
int_t sys_remap_file_pages(addr_t start, addr_t size, int_t prot, addr_t pgoff, int_t flags) {
    STRACE("remap_file_pages(%#llx, %#llx, %d, %#llx, %#x)", (unsigned long long) start, (unsigned long long) size, prot, (unsigned long long) pgoff, flags);
    start = BYTES_ROUND_DOWN(start);
    size = BYTES_ROUND_DOWN(size);
    if (prot != 0 || flags & ~MAP_NONBLOCK_)
        return _EINVAL;
    if (start + size <= start)
        return _EINVAL;
    pages_t pages = size >> PAGE_BITS;
    if (pgoff + pages < pgoff || pgoff >= (1ull << (63 - PAGE_BITS)))
        return _EINVAL;

    write_wrlock(&current->mem->lock);
    // Every page must be in a shared mapping of the same file
    struct pt_entry *first = mem_pt(current->mem, PAGE(start));
    struct fd *fd = first != NULL ? first->data->fd : NULL;
    int err = 0;
    if (fd == NULL || !(first->flags & P_SHARED))
        err = _EINVAL;
    for (page_t page = PAGE(start) + 1; err == 0 && page < PAGE(start) + pages; page++) {
        struct pt_entry *entry = mem_pt(current->mem, page);
        if (entry == NULL || entry->data->fd != fd || !(entry->flags & P_SHARED))
            err = _EINVAL;
    }
    if (err == 0) {
        dword_t page_prot = first->flags & P_RWX;
        // The old pages may hold the last reference to the file
        fd_retain(fd);
        addr_t res = mmap_fd(fd, start, size, page_prot, MMAP_SHARED | MMAP_FIXED, pgoff << PAGE_BITS);
        fd_close(fd);
        if (IS_ERR(res))
            err = (int_t) res;
    }
    write_wrunlock(&current->mem->lock);
    return err;
}

int_t sys_mlock(addr_t UNUSED(addr), dword_t UNUSED(len)) {
    return 0;
}

int_t sys_msync(addr_t UNUSED(addr), dword_t UNUSED(len), int_t UNUSED(flags)) {
    return 0;
}

// membarrier(2). JSC's concurrent JIT and WTF's parking-lot use this to make
// their sequentially-consistent-fence-free fast paths safe: they omit the
// per-thread barrier on the common path and issue a process-wide barrier via
// membarrier on the slow path (RegisterState publish, GC handshake). Without
// it (our old ENOSYS stub) JSC has no fallback that works, and a compiler
// thread can publish a half-decoded UnlinkedCodeBlock that the main thread
// then reads as zeros — the Bun numCalleeLocals=0 crash.
//
// In Shellix every guest thread is a native host thread over shared native
// memory, so a real host barrier here plus the ordering already present on
// the OTHER threads' next memory op gives the required guarantee. The
// EXPEDITED variants are synchronous: the caller must observe all other
// threads' prior accesses. We approximate this by a strong host fence; on the
// ARM64 hosts Shellix runs on this is a full DMB ISH / MFENCE, which — paired
// with the fact that reader threads re-load through the TLB with acquire
// semantics — is sufficient. QUERY reports the commands we support.
#define MEMBARRIER_CMD_QUERY                     0
#define MEMBARRIER_CMD_GLOBAL                    (1 << 0)
#define MEMBARRIER_CMD_GLOBAL_EXPEDITED          (1 << 1)
#define MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED (1 << 2)
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED         (1 << 3)
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED (1 << 4)
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE (1 << 5)
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE (1 << 6)

int_t sys_membarrier(int_t cmd, uint_t flags, int_t UNUSED(cpu_id)) {
    STRACE("membarrier(%d, 0x%x)", cmd, flags);
    if (getenv("SHELLIX_MEMBARRIER_TRACE"))
        fprintf(stderr, "[membarrier] pid=%d cmd=%d flags=0x%x\n",
                current->pid, cmd, flags);
    // The only defined flag is MEMBARRIER_CMD_FLAG_CPU (1), valid solely with
    // the CPU-targeted variants we don't implement. For every command we do
    // handle, a non-zero flags argument is invalid — match Linux and reject it.
    if (flags != 0)
        return _EINVAL;
    switch (cmd) {
        case MEMBARRIER_CMD_QUERY:
            // Advertise the private/global expedited commands + registration.
            return MEMBARRIER_CMD_GLOBAL
                 | MEMBARRIER_CMD_GLOBAL_EXPEDITED
                 | MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED
                 | MEMBARRIER_CMD_PRIVATE_EXPEDITED
                 | MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED
                 | MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE
                 | MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE;

        // Registration commands: nothing to set up (any thread may issue the
        // expedited barrier). Native Linux requires prior registration, so
        // JSC always calls these first; return success.
        case MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED:
        case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED:
        case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE:
            return 0;

        // Barrier commands: issue a real process-wide-strength host fence.
        case MEMBARRIER_CMD_GLOBAL:
        case MEMBARRIER_CMD_GLOBAL_EXPEDITED:
        case MEMBARRIER_CMD_PRIVATE_EXPEDITED:
        case MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE:
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            __sync_synchronize();
            return 0;

        default:
            return _EINVAL;
    }
}

addr_t sys_brk(addr_t new_brk) {
    STRACE("brk(0x%x)", new_brk);
    struct mm *mm = current->mm;
    write_wrlock(&mm->mem.lock);
    if (new_brk < mm->start_brk)
        goto out;
    addr_t old_brk = mm->brk;

    if (new_brk > old_brk) {
        // expand heap: map region from old_brk to new_brk
        // round up because of the definition of brk: "the first location after the end of the uninitialized data segment." (brk(2))
        // if the brk is 0x2000, page 0x2000 shouldn't be mapped, but it should be if the brk is 0x2001.
        page_t start = PAGE_ROUND_UP(old_brk);
        pages_t size = PAGE_ROUND_UP(new_brk) - PAGE_ROUND_UP(old_brk);
        if (over_as_limit(&mm->mem, (uint64_t) size * PAGE_SIZE))
            goto out;
        if (!pt_is_hole(&mm->mem, start, size))
            goto out;
#if ANON_MMAP_LIMIT_PAGES > 0
        if (!anon_pages_reserve((long)size)) {
            anon_limit_report("brk", (long)size);
            goto out;
        }
#endif
        int err = pt_map_nothing(&mm->mem, start, size, P_WRITE);
        if (err < 0) {
#if ANON_MMAP_LIMIT_PAGES > 0
            anon_pages_unreserve((long)size);
#endif
            goto out;
        }
    } else if (new_brk < old_brk) {
        // shrink heap: unmap pages that are entirely above new_brk
        // PAGE_ROUND_UP(new_brk) is the first page we can safely unmap
        // (the page containing new_brk may still have live data below new_brk)
        page_t first_unmap = PAGE_ROUND_UP(new_brk);
        page_t last_unmap = PAGE_ROUND_UP(old_brk);
        if (first_unmap < last_unmap)
            pt_unmap_always(&mm->mem, first_unmap, last_unmap - first_unmap);
    }

    mm->brk = new_brk;
out:;
    addr_t brk = mm->brk;
    write_wrunlock(&mm->mem.lock);
    return brk;
}
