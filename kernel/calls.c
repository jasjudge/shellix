#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>
#include <stdatomic.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/seccomp.h"
#include "emu/interrupt.h"
#include "util/signpost.h"
#include "kernel/memory.h"
#include "kernel/mm.h"
#include "kernel/signal.h"
#include "kernel/task.h"
#include "fs/stat.h"
#include "fs/fd.h"
#include "fs/dev.h"
#include "fs/real.h"

dword_t syscall_stub(void) {
    return _ENOSYS;
}
// While identical, this version of the stub doesn't log below. Use this for
// syscalls that are optional (i.e. fallback on something else) but called
// frequently.
dword_t syscall_silent_stub(void) {
    return _ENOSYS;
}
dword_t syscall_success_stub(void) {
    return 0;
}

// Syscall table is defined in arch-specific files (kernel/arch/*/calls.c)
extern syscall_t syscall_table[];
extern size_t syscall_table_size;

void dump_stack(int lines);
void dump_maps(void);

// Fast path syscall handlers (forward declarations)
static inline int fast_fstat64(struct cpu_state *cpu);
static inline int fast_read(struct cpu_state *cpu);
static inline int fast_write(struct cpu_state *cpu);

// Diagnostic: JIT crash info from signal handler
__thread volatile uint64_t jit_last_host_fault = 0;
__thread volatile uint64_t jit_last_x7 = 0;
__thread volatile uint64_t jit_last_x10 = 0;
__thread volatile int jit_crash_count = 0;

static _Atomic(shellix_timer_tick_hook_t) g_timer_tick_hook = NULL;

void shellix_set_timer_tick_hook(shellix_timer_tick_hook_t hook) {
    atomic_store_explicit(&g_timer_tick_hook, hook, memory_order_release);
}

// [T-shellix-precise-fault-pc] Deliver / resume a data fault at the faulting
// instruction instead of the start of its block.
static void gpf_use_precise_pc(struct cpu_state *cpu) {
    if (cpu->segfault_precise_pc != 0 && cpu->pc == cpu->segfault_block_pc)
        cpu->pc = cpu->segfault_precise_pc;
    cpu->segfault_precise_pc = 0;
}

void handle_interrupt(int interrupt) {
    struct cpu_state *cpu = &current->cpu;
    if (interrupt == INT_SYSCALL) {
        SHELLIX_SIGNPOST_SCOPE_BEGIN(syscall, "syscall", _sc_spid);
        // ARM64: syscall number in x8, args in x0-x5, return in x0
        unsigned syscall_num = cpu->regs[8];
        // A tracer that asked for system call stops sees the call before and
        // after it runs. At the first stop it can change the call, or skip it
        // with -1 (x0 then stays as the tracer left it).
        bool ptrace_syscall = current->ptrace.traced && current->ptrace.syscall_stops;
        bool ptrace_skip = false;
        if (ptrace_syscall) {
            syscall_num = ptrace_syscall_enter(syscall_num);
            ptrace_skip = (int) syscall_num == -1;
        }
        // Snapshot for SA_RESTART: x0 (first arg) is about to be clobbered by
        // the return value; save it and the number so an interrupted syscall
        // can be re-executed if a SA_RESTART signal is delivered.
        current->syscall_restart_num = syscall_num;
        current->syscall_restart_arg0 = cpu->regs[0];
        // The svc gadget already advanced cpu.pc to the instruction after the
        // svc. Record it so the SA_RESTART rewind can verify PC is still exactly
        // here (i.e. we really are delivering a signal for THIS interrupted
        // syscall) before doing pc -= 4.
        current->syscall_restart_pc = cpu->pc;
        current->syscall_restartable = false;
        current->syscall_interrupted = false;
        if (syscall_num != 128) // restart_syscall
            current->restart_sleep = current->restart_futex = false;

        // === FAST PATH: Hot syscalls ===
        int fast_result = -1;  // -1 means fast path not taken
        bool fast_path_taken = false;
        bool blocked = ptrace_skip || (current->seccomp != NULL && !seccomp_check());

        // Fast path 1: fstat64 (syscall 80) - most common during Python import
        if (blocked) {
            // seccomp_check already did something else
        } else if (syscall_num == 80) {
            fast_result = fast_fstat64(cpu);
            if (fast_result != -1)
                fast_path_taken = true;
        }
        // Fast path 2: read (syscall 63) - small buffer reads
        else if (syscall_num == 63) {
            fast_result = fast_read(cpu);
            if (fast_result != -1)
                fast_path_taken = true;
        }
        // Fast path 3: write (syscall 64) - small buffer writes
        else if (syscall_num == 64) {
            fast_result = fast_write(cpu);
            if (fast_result != -1)
                fast_path_taken = true;
        }

        if (blocked) {
            // and it set x0
        } else if (fast_path_taken) {
            // Fast path succeeded, return immediately
            // Fast paths return int (small values), safe to use directly
            STRACE("%d call %-3d (fast) = 0x%x\n", current->pid, syscall_num, fast_result);
            int32_t signed_result = (int32_t)fast_result;
            if (signed_result == _EINTR)
                current->syscall_interrupted = current->syscall_restartable = true; // read or write
            if (signed_result >= -4095 && signed_result < 0) {
                cpu->regs[0] = (uint64_t)(int64_t)signed_result;
            } else {
                cpu->regs[0] = (uint64_t)(uint32_t)fast_result;
            }
        } else {
            // === SLOW PATH: Full syscall ===
            if (syscall_num >= syscall_table_size || syscall_table[syscall_num] == NULL) {
                // strace skips a call by changing it to 0xffff
                if (syscall_num == cpu->regs[8])
                    printk("%d(%s) missing syscall %d\n", current->pid, current->comm, syscall_num);
                cpu->regs[0] = (uint64_t)(int64_t)(int32_t)_ENOSYS;
            } else {
                if (syscall_table[syscall_num] == (syscall_t) syscall_stub) {
                    printk("%d(%s) stub syscall %d\n", current->pid, current->comm, syscall_num);
                }
                STRACE("%d call %-3d ", current->pid, syscall_num);
                // env-gated full syscall trace for golden-diff vs native strace.
                // SHELLIX_SYSTRACE=1 logs every slow-path syscall with timestamp,
                // pid, number, the 6 args, and the return value.
                static int systrace = -1;
                if (systrace == -1) { const char *e = getenv("SHELLIX_SYSTRACE"); systrace = (e && e[0]=='1') ? 1 : 0; }
                uint64_t _a0=cpu->regs[0],_a1=cpu->regs[1],_a2=cpu->regs[2],
                         _a3=cpu->regs[3],_a4=cpu->regs[4],_a5=cpu->regs[5];
                struct timespec _t0; if(systrace) clock_gettime(CLOCK_MONOTONIC, &_t0);
                int64_t result = syscall_table[syscall_num](
                    cpu->regs[0], cpu->regs[1], cpu->regs[2],
                    cpu->regs[3], cpu->regs[4], cpu->regs[5]);
                STRACE(" = 0x%llx\n", (unsigned long long)result);
                // Single atomic fprintf so multi-thread output does not
                // interleave the args line with another thread's return value.
                if (systrace)
                    fprintf(stderr, "[sc] %ld.%06ld pid=%d n=%d(%llx,%llx,%llx,%llx,%llx,%llx) = 0x%llx\n",
                            (long)_t0.tv_sec, _t0.tv_nsec/1000, current->pid, syscall_num,
                            (unsigned long long)_a0,(unsigned long long)_a1,(unsigned long long)_a2,
                            (unsigned long long)_a3,(unsigned long long)_a4,(unsigned long long)_a5,
                            (unsigned long long)result);
                // SA_RESTART: mark this syscall restartable if it was
                // interrupted (EINTR). receive_signals will rewind PC if the
                // delivered signal's handler has SA_RESTART. Restricted to
                // syscalls that re-execute correctly by simply re-running with
                // the same args (futex, poll/epoll, read/write, recv/send,
                // accept, connect, wait). Timer syscalls (nanosleep,
                // clock_nanosleep, ppoll/pselect with timeout) must NOT use
                // naive PC-rewind restart: it would restart the FULL duration
                // rather than the remaining time, so a `timeout N` wrapper's
                // sleep would never end. Those keep returning EINTR (userspace
                // handles their own restart with an adjusted timeout).
                if ((int32_t)(uint32_t)result == -EINTR) {
                    current->syscall_interrupted = true;
                    switch (syscall_num) {
                        // Linux never restarts these, not even after a stop and
                        // continue (signal(7)): they always return EINTR
                        case 22:  // epoll_pwait
                        case 441: // epoll_pwait2
                        case 137: // rt_sigtimedwait
                        case 192: // semtimedop
                        case 193: // semop
                            current->syscall_interrupted = false;
                            current->syscall_restartable = false;
                            break;
                        case 98:  // futex
                            // With a timeout, Linux restarts it only when no handler
                            // runs (restart_syscall, see sys_futex); with a handler
                            // it's EINTR, and musl works out the time left itself
                            current->syscall_restartable = cpu->regs[3] == 0;
                            break;
                        case 63:  // read
                        case 64:  // write
                        case 65:  // readv
                        case 66:  // writev
                        // the others that Linux restarts for SA_RESTART (ERESTARTSYS)
                        case 67:  // pread64
                        case 68:  // pwrite64
                        case 69:  // preadv
                        case 70:  // pwritev
                        case 25:  // fcntl (F_SETLKW)
                        case 32:  // flock
                        case 56:  // openat (a fifo)
                        case 95:  // waitid
                        case 260: // wait4
                        case 202: // accept
                        case 242: // accept4
                        case 206: // sendto
                        case 207: // recvfrom
                        case 211: // sendmsg
                        case 212: // recvmsg
                            current->syscall_restartable = true;
                            break;
                        default:
                            current->syscall_restartable = false;
                    }
                }
                // rt_sigreturn restores the full CPU state from the
                // signal frame. Do NOT touch regs[0] — it was already restored
                // by restore_sigcontext. Any post-processing could corrupt the
                // restored x0 value (e.g., errno sign-extension).
                if (syscall_num == 139 /* rt_sigreturn */) {
                    // x0 already set by restore_sigcontext, skip writeback
                } else {
                    // ARM64 Linux ABI: return value in x0. Errors are negative
                    // (-1 to -4095). Success values are 0 or positive (up to 48-bit
                    // addresses from mmap/brk).
                    // Most syscalls return dword_t (uint32_t). On ARM64 ABI, returning
                    // uint32_t sets w0 only; upper x0 is zero. Error codes like -EFAULT
                    // become 0x00000000FFFFFFF2 instead of 0xFFFFFFFFFFFFFFF2.
                    // Detect this: if low 32 bits are a valid errno (0xFFFFF001-0xFFFFFFFF)
                    // but upper 32 bits are 0, sign-extend the 32-bit value.
                    uint32_t low32 = (uint32_t)result;
                    if ((result >> 32) == 0 && (int32_t)low32 >= -4095 && (int32_t)low32 < 0) {
                        // 32-bit errno from dword_t-returning syscall — sign-extend
                        cpu->regs[0] = (uint64_t)(int64_t)(int32_t)low32;
                    } else {
                        cpu->regs[0] = (uint64_t)result;
                    }
                }
            }
        }
        if (ptrace_syscall)
            ptrace_syscall_exit();
        // [T-shellix-group-null-post-syscall-crash] The syscall we just ran may have
        // left this thread orphaned: a blocking syscall (futex/poll/wait) can
        // return right as another thread's do_exit_group() safety valve
        // force-releases us — it sets our `exiting` flag — and, once the group
        // leader is reaped, task_destroy() does memset(task, 0, ...) which
        // zeroes our (thread-local) `current` struct, so both `current->group`
        // and `current->exiting` read back as 0/NULL. The post-syscall
        // bookkeeping below dereferences current->group unconditionally; with a
        // zeroed group that computes &((tgroup*)0)->syscall_count == 0x4fc and
        // the atomic_fetch_add faults (the reported EXC_BAD_ACCESS at 0x4fc on a
        // backgrounded guest thread). task_run_current()'s top-of-loop guard
        // already handles this, but only on the NEXT iteration — we must not
        // touch group before we get back there.
        //
        // Bail the SAME way task_run_current() does for a destroyed/leaked task:
        // pthread_exit() straight out, letting task_run_current()'s
        // pthread_cleanup handler (task_run_tlb_cleanup) run — it honors
        // mm_release_deferred and frees the tlb. Do NOT call do_exit() here:
        //   * for the zeroed-struct case (group==NULL, exiting==0) do_exit()
        //     would fall through its `if (current->exiting)` fast-path and then
        //     dereference current->group->doing_group_exit — the same NULL crash
        //     one line over;
        //   * for the force-released case (exiting==1) do_exit() sets
        //     current=NULL before pthread_exit(), which makes task_run_tlb_cleanup
        //     skip the deferred mm_release and leak the guest address space.
        // Reading group_exit_code for a status is pointless anyway — do_exit()
        // ignores its argument once `exiting` is set — and unsafe, since the
        // group may already be freed.
        if (current->exiting || current->group == NULL) {
            pthread_exit(NULL);
        }
        // Update deadlock detection state.
        atomic_fetch_add(&current->group->syscall_count, 1);
        // [T-shellix-freeze-watch] Process-wide, readable without pids_lock.
        atomic_fetch_add_explicit(&shellix_guest_syscalls, 1, memory_order_relaxed);
        // Check for pending group exit. When do_exit_group sends SIGKILL to
        // all threads, a thread stuck in a retrying syscall (e.g., musl's
        // futex_wait loops on EINTR) would never return to the JIT dispatch
        // loop where receive_signals() handles SIGKILL. Catch it here.
        if (current->group->doing_group_exit)
            do_exit(current->group->group_exit_code);
        SHELLIX_SIGNPOST_SCOPE_END(syscall, "syscall", _sc_spid);
    } else if (interrupt == INT_GPF) {
        if (shellix_exec_trace())
            fprintf(stderr, "INT_GPF pid=%d pc=0x%llx fault=0x%llx write=%d\n",
                    current->pid,
                    (unsigned long long)cpu->pc,
                    (unsigned long long)cpu->segfault_addr,
                    cpu->segfault_was_write);
        // Instruction-fetch fault: if the guest PC itself points to
        // unmapped memory, the JIT could not even read an instruction
        // to compile. This leaves segfault_addr stale from an earlier
        // data fault. Rewrite segfault_addr to the unmapped PC so the
        // SIGSEGV delivered downstream is meaningful.
        {
            read_wrlock(&current->mem->lock);
            void *pc_ptr = mem_ptr(current->mem, cpu->pc, MEM_READ);
            read_wrunlock(&current->mem->lock);
            if (pc_ptr == NULL && cpu->pc != 0) {
                cpu->segfault_addr = cpu->pc;
                cpu->segfault_was_write = 0;
            }
        }
        read_wrlock(&current->mem->lock);
        void *ptr = mem_ptr(current->mem, cpu->segfault_addr, cpu->segfault_was_write ? MEM_WRITE : MEM_READ);
        read_wrunlock(&current->mem->lock);
        if (ptr == NULL) {
            struct siginfo_ info = {
                .code = mem_segv_reason(current->mem, cpu->segfault_addr),
                .fault.addr = cpu->segfault_addr,
            };
            if (getenv("SHELLIX_EXEC_TRACE")) {
                dump_stack(8);
                dump_maps();
            }
            gpf_use_precise_pc(cpu);
            deliver_signal(current, SIGSEGV_, info);
        }
        gpf_use_precise_pc(cpu);
    } else if (interrupt == INT_UNDEFINED) {
        {
            uint32_t ill_insn = 0;
            for (int i = 0; i < 4; i++) {
                uint8_t b;
                if (user_get(cpu->pc + i, b))
                    break;
                ill_insn |= (uint32_t)b << (i * 8);
            }
            printk("%d illegal instruction at 0x%llx: insn=0x%08x\n", current->pid, (unsigned long long)cpu->pc, ill_insn);
        }
        printk("\n");
        dump_stack(8);
        struct siginfo_ info = {
            .code = SI_KERNEL_,
            .fault.addr = cpu->pc,
        };
        deliver_signal(current, SIGILL_, info);
    } else if (interrupt == INT_BREAKPOINT) {
        // A program that ignores or blocks this can't get past the instruction, so kill it
        if (current->sighand != NULL) {
            lock(&current->sighand->lock);
            struct sigaction_ *action = &current->sighand->action[SIGTRAP_];
            if (sigset_has(current->blocked, SIGTRAP_) || action->handler == SIG_IGN_) {
                sigset_del(&current->blocked, SIGTRAP_);
                action->handler = SIG_DFL_;
            }
            unlock(&current->sighand->lock);
        }
        lock(&pids_lock);
        send_signal(current, SIGTRAP_, (struct siginfo_) {
            .sig = SIGTRAP_,
            .code = SI_KERNEL_,
        });
        unlock(&pids_lock);
    } else if (interrupt == INT_DEBUG) {
        lock(&pids_lock);
        send_signal(current, SIGTRAP_, (struct siginfo_) {
            .sig = SIGTRAP_,
            .code = TRAP_TRACE_,
        });
        unlock(&pids_lock);
    } else if (interrupt == INT_TIMER) {
        shellix_timer_tick_hook_t hook =
            atomic_load_explicit(&g_timer_tick_hook, memory_order_acquire);
        if (hook) hook();
    } else {
        printk("EXIT[unhandled-int]: pid=%d interrupt=%d\n", current->pid, interrupt);
        sys_exit(interrupt);
    }

    receive_signals();
    wait_while_stopped();
}

void dump_maps(void) {
    extern void proc_maps_dump(struct task *task, struct proc_data *buf);
    struct proc_data buf = {};
    proc_maps_dump(current, &buf);
    // go a line at a time because it can be fucking enormous
    char *orig_data = buf.data;
    while (buf.size > 0) {
        size_t chunk_size = buf.size;
        if (chunk_size > 1024)
            chunk_size = 1024;
        printk("%.*s", chunk_size, buf.data);
        buf.data += chunk_size;
        buf.size -= chunk_size;
    }
    free(orig_data);
}

void dump_mem(addr_t start, uint_t len) {
    const int width = 8;
    for (addr_t addr = start; addr < start + len; addr += sizeof(dword_t)) {
        unsigned from_left = (addr - start) / sizeof(dword_t) % width;
        if (from_left == 0)
            printk("%012llx: ", (unsigned long long)addr);
        dword_t word;
        if (user_get(addr, word))
            break;
        printk("%08x ", word);
        if (from_left == width - 1)
            printk("\n");
    }
}

void dump_stack(int lines) {
    printk("stack at %llx, base at %llx, ip at %llx\n",
           (unsigned long long)current->cpu.sp,
           (unsigned long long)current->cpu.regs[29],  // x29 is frame pointer
           (unsigned long long)current->cpu.pc);
    dump_mem(current->cpu.sp, lines * sizeof(uint64_t) * 8);
}

// === Fast Path Implementations ===

// Fast path for fstat64 (syscall 80)
// Bypasses generic_statat path normalization when fd is already validated realfs
static inline int fast_fstat64(struct cpu_state *cpu) {
    fd_t fd_no = (fd_t)cpu->regs[0];
    addr_t statbuf_addr = (addr_t)cpu->regs[1];

    // Quick validation: fd must be valid
    struct fd *fd = f_get(fd_no);
    if (fd == NULL)
        return -1;  // Fall back to slow path

    // Fast path condition: fd is realfs (not adhoc, not procfs, etc.)
    if (fd->ops != &realfs_fdops || is_adhoc_fd(fd))
        return -1;  // Fall back to slow path

    // Direct host fstat call (bypass generic layers)
    struct stat real_stat;
    if (fstat(fd->real_fd, &real_stat) < 0)
        return errno_map();

    // Convert to guest statbuf
    struct statbuf fake_stat = {};
    fake_stat.dev = dev_fake_from_real(real_stat.st_dev);
    mount_fix_dev(fd->mount, &fake_stat);
    fake_stat.inode = real_stat.st_ino;
    fake_stat.mode = real_stat.st_mode;
    fake_stat.nlink = real_stat.st_nlink;
    fake_stat.uid = real_stat.st_uid;
    fake_stat.gid = real_stat.st_gid;
    fake_stat.rdev = dev_fake_from_real(real_stat.st_rdev);
    fake_stat.size = real_stat.st_size;
    fake_stat.blksize = real_stat.st_blksize;
    fake_stat.blocks = real_stat.st_blocks;
    fake_stat.atime = real_stat.st_atime;
    fake_stat.mtime = real_stat.st_mtime;
    fake_stat.ctime = real_stat.st_ctime;
#if __APPLE__
    fake_stat.atime_nsec = real_stat.st_atimespec.tv_nsec;
    fake_stat.mtime_nsec = real_stat.st_mtimespec.tv_nsec;
    fake_stat.ctime_nsec = real_stat.st_ctimespec.tv_nsec;
#elif __linux__
    fake_stat.atime_nsec = real_stat.st_atim.tv_nsec;
    fake_stat.mtime_nsec = real_stat.st_mtim.tv_nsec;
    fake_stat.ctime_nsec = real_stat.st_ctim.tv_nsec;
#endif

    // Convert to ARM64 stat structure
    struct stat_arm64 arm64stat = {};
    arm64stat.dev = fake_stat.dev;
    arm64stat.ino = fake_stat.inode;
    arm64stat.mode = fake_stat.mode;
    arm64stat.nlink = fake_stat.nlink;
    arm64stat.uid = fake_stat.uid;
    arm64stat.gid = fake_stat.gid;
    arm64stat.rdev = fake_stat.rdev;
    arm64stat.__pad1 = 0;
    arm64stat.size = fake_stat.size;
    arm64stat.blksize = fake_stat.blksize;
    arm64stat.__pad2 = 0;
    arm64stat.blocks = fake_stat.blocks;
    arm64stat.atime_ = fake_stat.atime;
    arm64stat.atime_nsec = fake_stat.atime_nsec;
    arm64stat.mtime_ = fake_stat.mtime;
    arm64stat.mtime_nsec = fake_stat.mtime_nsec;
    arm64stat.ctime_ = fake_stat.ctime;
    arm64stat.ctime_nsec = fake_stat.ctime_nsec;
    arm64stat.__unused4 = 0;
    arm64stat.__unused5 = 0;

    // Copy to user space
    if (user_put(statbuf_addr, arm64stat))
        return _EFAULT;

    return 0;  // Success
}

// Fast path for read (syscall 63) - small buffers only
static inline int fast_read(struct cpu_state *cpu) {
    fd_t fd_no = (fd_t)cpu->regs[0];
    addr_t buf_addr = (addr_t)cpu->regs[1];
    dword_t size = (dword_t)cpu->regs[2];

    // Fast path condition: small buffer (≤ 4KB) and realfs fd
    if (size > 4096)
        return -1;

    struct fd *fd = f_get(fd_no);
    if (fd == NULL || fd->ops != &realfs_fdops)
        return -1;

    // Direct host read (with EINTR retry)
    char buf[4096];
    ssize_t res;
    do {
        res = read(fd->real_fd, buf, size);
    } while (res < 0 && errno == EINTR && !signal_pending());

    if (res < 0)
        return errno_map();

    // Copy to guest memory
    if (res > 0 && user_write(buf_addr, buf, res))
        return _EFAULT;

    return res;
}

// Fast path for write (syscall 64) - small buffers only
static inline int fast_write(struct cpu_state *cpu) {
    fd_t fd_no = (fd_t)cpu->regs[0];
    addr_t buf_addr = (addr_t)cpu->regs[1];
    dword_t size = (dword_t)cpu->regs[2];

    // Fast path condition: small buffer (≤ 4KB) and realfs fd
    if (size > 4096)
        return -1;

    struct fd *fd = f_get(fd_no);
    if (fd == NULL || fd->ops != &realfs_fdops)
        return -1;

    // Copy from guest memory
    char buf[4096];
    if (user_read(buf_addr, buf, size))
        return _EFAULT;

    // Direct host write (with EINTR retry)
    ssize_t res;
    do {
        res = write(fd->real_fd, buf, size);
    } while (res < 0 && errno == EINTR && !signal_pending());

    if (res < 0)
        return errno_map();

    return res;
}

