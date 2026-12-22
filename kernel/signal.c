#include "debug.h"
#include <string.h>
#include <signal.h>
#include <stdio.h>
#include "kernel/calls.h"
#include "kernel/signal.h"
#include "kernel/flightlog.h"
#include "kernel/task.h"
#include "kernel/vdso.h"
#include "emu/interrupt.h"

#if is_gcc(9)
#pragma GCC diagnostic ignored "-Waddress-of-packed-member"
#endif


static void sigmask_set(sigset_t_ set);
static void altstack_to_user(struct stack_t_ *user_stack);
static bool is_on_altstack(addr_t sp);

static int signal_is_blockable(int sig) {
    return sig != SIGKILL_ && sig != SIGSTOP_;
}

#define UNBLOCKABLE_MASK (sig_mask(SIGKILL_) | sig_mask(SIGSTOP_))

#define SIGNAL_IGNORE 0
#define SIGNAL_KILL 1
#define SIGNAL_CALL_HANDLER 2
#define SIGNAL_STOP 3

static int signal_action(struct sighand *sighand, int sig) {
    if (signal_is_blockable(sig)) {
        struct sigaction_ *action = &sighand->action[sig];
        if (action->handler == SIG_IGN_)
            return SIGNAL_IGNORE;
        if (action->handler != SIG_DFL_)
            return SIGNAL_CALL_HANDLER;
    }

    switch (sig) {
        case SIGURG_: case SIGCONT_: case SIGCHLD_:
        case SIGIO_: case SIGWINCH_:
            return SIGNAL_IGNORE;

        case SIGSTOP_: case SIGTSTP_: case SIGTTIN_: case SIGTTOU_:
            return SIGNAL_STOP;

        default:
            return SIGNAL_KILL;
    }
}

// Real-time signals (>= SIGRTMIN) queue: each delivery is a distinct instance
// and must not be coalesced. Standard signals coalesce (one pending bit).
// JSC's thread resume path uses RT signals (RTMIN/RT_1/RT_2); dropping a
// duplicate as "already pending" loses a resume and wedges the GC handshake.
#define SIGRTMIN_ 32
static void deliver_signal_unlocked(struct task *task, int sig, struct siginfo_ info) {
    if (sig < SIGRTMIN_ && sigset_has(task->pending, sig))
        return;

    sigset_add(&task->pending, sig);
    struct sigqueue *sigqueue = malloc(sizeof(struct sigqueue));
    sigqueue->info = info;
    sigqueue->info.sig = sig;
    list_add_tail(&task->queue, &sigqueue->queue);

    if (sigset_has(task->blocked & ~task->waiting, sig) && signal_is_blockable(sig))
        return;

    if (task != current) {
        pthread_kill(task->thread, SIGUSR1);

        // wake up any pthread condition waiters
        // actual madness, I hope to god it's correct
        // must release the sighand lock while going insane, to avoid a deadlock
        unlock(&task->sighand->lock);
        // Wake up the target thread's condvar wait.
        // We don't acquire waiting_lock (the associated mutex) because:
        // 1. It may be held by the target thread inside pthread_cond_wait,
        //    and spinning on it blocks the condvar from returning.
        // 2. pthread_cond_broadcast() is safe without the mutex — worst case
        //    is a spurious wakeup, which wait_for() handles via re-checking.
        lock(&task->waiting_cond_lock);
        if (task->waiting_cond != NULL)
            notify(task->waiting_cond);
        unlock(&task->waiting_cond_lock);
        lock(&task->sighand->lock);
    }
}

void deliver_signal(struct task *task, int sig, struct siginfo_ info) {
    if (task->sighand == NULL)
        return;
    lock(&task->sighand->lock);
    deliver_signal_unlocked(task, sig, info);
    unlock(&task->sighand->lock);
    cpu_poke(&task->cpu);
    signalfd_notify(task, sig);
}

void send_signal(struct task *task, int sig, struct siginfo_ info) {
    // signal zero is for testing whether a process exists
    if (sig == 0)
        return;
    if (task->zombie || task->exiting)
        return;
    if ((sig == SIGTRAP_ || sig == SIGABRT_ || sig == SIGILL_ || sig == SIGSEGV_ || sig == SIGBUS_)
        && shellix_exec_trace())
        fprintf(stderr, "SIGNAL_TRACE: sig=%d pc=0x%llx pid=%d sp=0x%llx lr=0x%llx fault=0x%llx\n",
                sig, (unsigned long long)task->cpu.pc, task->pid,
                (unsigned long long)task->cpu.sp,
                (unsigned long long)task->cpu.regs[30],
                (unsigned long long)task->cpu.segfault_addr);

    struct sighand *sighand = task->sighand;
    if (sighand == NULL)
        return;
    lock(&sighand->lock);
    // If it's blocked, what happens to it is decided when it's unblocked, or it's received
    // some other way
    // A tracer sees ignored signals too
    bool deliver = signal_action(sighand, sig) != SIGNAL_IGNORE || sigset_has(task->blocked, sig) ||
        task->ptrace.traced;
    if (deliver) {
        deliver_signal_unlocked(task, sig, info);
        // Poke the target CPU so it exits the JIT loop at the next gadget
        // boundary instead of waiting for INT_TIMER (up to 1024 cycles).
        // This reduces signal delivery latency from ~1024 to ~1 gadget.
        cpu_poke(&task->cpu);
    }
    unlock(&sighand->lock);
    if (deliver)
        signalfd_notify(task, sig);

    // Wake a traced task waiting for its tracer
    if (sig == SIGKILL_ && task->ptrace.traced)
        notify(&task->ptrace.cond);

    if (sig == SIGCONT_ || sig == SIGKILL_) {
        lock(&task->group->lock);
        if (sig == SIGCONT_ && task->group->stopped)
            task->group->continued = task->group->tell_continued = true;
        task->group->stopped = false;
        notify(&task->group->stopped_cond);
        unlock(&task->group->lock);
    }
}

bool try_self_signal(int sig) {
    assert(sig == SIGTTIN_ || sig == SIGTTOU_);

    struct sighand *sighand = current->sighand;
    lock(&sighand->lock);
    bool can_send = signal_action(sighand, sig) != SIGNAL_IGNORE &&
        !sigset_has(current->blocked, sig);
    if (can_send)
        deliver_signal_unlocked(current, sig, SIGINFO_NIL);
    unlock(&sighand->lock);
    return can_send;
}

int send_group_signal(dword_t pgid, int sig, struct siginfo_ info) {
    lock(&pids_lock);
    struct pid *pid = pid_get(pgid);
    if (pid == NULL) {
        unlock(&pids_lock);
        return _ESRCH;
    }
    struct tgroup *tgroup;
    list_for_each_entry(&pid->pgroup, tgroup, pgroup) {
        send_signal(tgroup->leader, sig, info);
    }
    unlock(&pids_lock);
    return 0;
}

static addr_t sigreturn_trampoline(const char *name) {
    addr_t sigreturn_addr = vdso_symbol(name);
    if (sigreturn_addr == 0) {
        die("sigreturn not found in vdso, this should never happen");
    }
    return current->mm->vdso + sigreturn_addr;
}

int sigset_size_valid(dword_t size) {
    return size >= sizeof(sigset_t_) && (size % sizeof(sigset_t_) == 0);
}

int user_get_sigset(addr_t addr, dword_t size, sigset_t_ *out) {
    if (!sigset_size_valid(size))
        return _EINVAL;
    uint64_t word = 0;
    if (user_read(addr, &word, sizeof(word)))
        return _EFAULT;
    *out = (sigset_t_) word;
    return 0;
}

int user_put_sigset(addr_t addr, dword_t size, sigset_t_ set) {
    if (!sigset_size_valid(size))
        return _EINVAL;
    uint64_t word = (uint64_t) set;
    if (user_write(addr, &word, sizeof(word)))
        return _EFAULT;
    dword_t remaining = size - sizeof(word);
    addr_t pos = addr + sizeof(word);
    static const byte_t zeros[16] = {0};
    while (remaining > 0) {
        dword_t chunk = remaining > sizeof(zeros) ? sizeof(zeros) : remaining;
        if (user_write(pos, zeros, chunk))
            return _EFAULT;
        pos += chunk;
        remaining -= chunk;
    }
    return 0;
}

struct sigaction_arm64_kernel {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask[1];
};

static int user_get_sigaction_arm64(addr_t addr, dword_t sigset_size, struct sigaction_ *out) {
    uint64_t handler = 0;
    uint64_t flags = 0;
    uint64_t restorer = 0;
    if (user_read(addr + offsetof(struct sigaction_arm64_kernel, handler), &handler, sizeof(handler)))
        return _EFAULT;
    if (user_read(addr + offsetof(struct sigaction_arm64_kernel, flags), &flags, sizeof(flags)))
        return _EFAULT;
    if (user_read(addr + offsetof(struct sigaction_arm64_kernel, restorer), &restorer, sizeof(restorer)))
        return _EFAULT;
    sigset_t_ mask = 0;
    int err = user_get_sigset(addr + offsetof(struct sigaction_arm64_kernel, mask), sigset_size, &mask);
    if (err)
        return err;
    *out = (struct sigaction_) {
        .handler = (addr_t) handler,
        .flags = (dword_t) flags,
        .restorer = (addr_t) restorer,
        .mask = mask,
    };
    return 0;
}

static int user_put_sigaction_arm64(addr_t addr, dword_t sigset_size, const struct sigaction_ *in) {
    uint64_t handler = (uint64_t) in->handler;
    uint64_t flags = (uint64_t) in->flags;
    uint64_t restorer = (uint64_t) in->restorer;
    if (user_write(addr + offsetof(struct sigaction_arm64_kernel, handler), &handler, sizeof(handler)))
        return _EFAULT;
    if (user_write(addr + offsetof(struct sigaction_arm64_kernel, flags), &flags, sizeof(flags)))
        return _EFAULT;
    if (user_write(addr + offsetof(struct sigaction_arm64_kernel, restorer), &restorer, sizeof(restorer)))
        return _EFAULT;
    return user_put_sigset(addr + offsetof(struct sigaction_arm64_kernel, mask), sigset_size, in->mask);
}

// ARM64 signal handling - matches Linux kernel sigcontext layout

static void setup_sigcontext(struct sigcontext_ *sc, struct cpu_state *cpu) {
    // Store full ARM64 state needed for sigreturn
    // NOTE: Do NOT call arm64_sync_nzcv() here!
    // The JIT maintains cpu->nzcv directly (via mrs/str in store_flags).
    // The individual byte flags (nf/zf/cf/vf) are stale and must not
    // overwrite the correct nzcv value. See also: MEMORY.md NZCV lesson.

    // Clear the entire structure first
    memset(sc, 0, sizeof(*sc));

    sc->fault_address = cpu->segfault_addr;
    memcpy(sc->regs, cpu->regs, sizeof(cpu->regs));
    sc->sp = cpu->sp;
    sc->pc = cpu->pc;
    sc->pstate = cpu->nzcv;

    // Set up FPSIMD context in the extension area
    struct fpsimd_context_ *fpsimd = (struct fpsimd_context_ *)sc->__reserved;
    fpsimd->magic = FPSIMD_MAGIC;
    fpsimd->size = sizeof(struct fpsimd_context_);
    fpsimd->fpsr = cpu->fpsr;
    fpsimd->fpcr = cpu->fpcr;
    // Copy vector registers
    for (int i = 0; i < 32; i++) {
        fpsimd->vregs[i] = cpu->fp[i].q;
    }

    // Terminate the extension list with null entry
    uint32_t *term = (uint32_t *)(sc->__reserved + sizeof(struct fpsimd_context_));
    term[0] = 0;  // magic = 0 terminates
    term[1] = 0;  // size = 0
}

static void setup_rt_sigframe(struct siginfo_ *info, struct rt_sigframe_ *frame) {
    frame->restorer = sigreturn_trampoline("__kernel_rt_sigreturn");
    frame->sig = info->sig;
    frame->info = *info;
    frame->uc.flags = 0;
    frame->uc.link = 0;
    altstack_to_user(&frame->uc.stack);
    setup_sigcontext(&frame->uc.mcontext, &current->cpu);
    frame->uc.sigmask = current->blocked;
}

static void receive_signal(struct sighand *sighand, struct siginfo_ *info) {
    int sig = info->sig;
    STRACE("%d receiving signal %d\n", current->pid, sig);

    int action_type = signal_action(sighand, sig);
    // A signal that init had blocked when it was sent, see kill_task
    if (current->parent == NULL && info->code <= 0 && (action_type == SIGNAL_KILL || action_type == SIGNAL_STOP))
        return;
    switch (action_type) {
        case SIGNAL_IGNORE:
            return;

        case SIGNAL_STOP:
            lock(&current->group->lock);
            current->group->stopped = true;
            current->group->continued = current->group->tell_continued = false;
            current->group->group_exit_code = sig << 8 | 0x7f;
            unlock(&current->group->lock);
            return;

        case SIGNAL_KILL:
            unlock(&sighand->lock); // do_exit must be called without this lock
            if (sig == SIGSEGV_ || sig == SIGBUS_ || sig == SIGILL_ || sig == SIGFPE_ ||
                    sig == SIGABRT_ || sig == SIGSYS_ || sig == SIGTRAP_)
                flightlog("process %d (%.16s) crashed: signal %d, pc %#llx, address %#llx",
                        current->tgid, current->comm, sig, (unsigned long long) current->cpu.pc,
                        (unsigned long long) info->fault.addr);
            else if (sig == SIGKILL_)
                flightlog("process %d (%.16s) killed (SIGKILL from %d)", current->tgid, current->comm, info->kill.pid);
            do_exit_group(sig);
    }

    struct sigaction_ *action = &sighand->action[info->sig];
    // ARM64 only has rt_sigreturn, so the frame always has the siginfo

    // SA_RESTART: if this handler asked for automatic restart and the syscall
    // we're interrupting returned EINTR, rewind PC to the `svc #0` instruction
    // (4 bytes back) and restore the original first argument (x0), which the
    // return value clobbered. The signal frame we save next captures this
    // rewound PC, so when the handler returns via rt_sigreturn the syscall
    // re-executes instead of surfacing EINTR. Load-bearing for JSC's SIGPWR
    // GC-safepoint handshake, which registers SA_RESTART and otherwise
    // livelocks re-signalling a thread whose futex keeps returning EINTR.
    // syscall_restartable is a sticky flag: it stays set if an earlier EINTR
    // futex/epoll/read/write delivered a signal whose handler lacked SA_RESTART
    // (no rewind happened). Guarding the rewind on the flag alone is unsafe —
    // a later non-syscall interrupt (INT_TIMER every ~1024 blocks, INT_GPF on
    // demand-map/CoW) runs receive_signals() too, and if a NEW SA_RESTART signal
    // is pending it would rewind PC into the middle of ordinary code. Require
    // cpu.pc to still equal the interrupted syscall's return PC (svc_addr+4), so
    // the rewind can only fire when we truly are just past that svc.
    if ((action->flags & SA_RESTART_) && current->syscall_restartable &&
            current->cpu.pc == current->syscall_restart_pc) {
        current->cpu.pc -= 4;
        current->cpu.regs[0] = current->syscall_restart_arg0;
        current->syscall_restartable = false;
    }

    // setup the frame
    struct rt_sigframe_ frame = {};
    setup_rt_sigframe(info, &frame);
    size_t frame_size = sizeof(frame);

    // set up registers for signal handler
    // ARM64 spec: exceptions clear the exclusive monitor
    current->cpu.excl_addr = UINT64_MAX;
    current->cpu.regs[0] = info->sig;
    current->cpu.pc = sighand->action[info->sig].handler;
    addr_t sp = current->cpu.sp;  // Use addr_t (64-bit) for ARM64
    // Only switch to the alternate signal stack when the handler was
    // registered with SA_ONSTACK. Shellix previously switched whenever an altstack
    // existed at all, ignoring the flag — that put EVERY handler on the
    // altstack. JSC's GC installs an altstack (for SIGSEGV) but registers its
    // SIGPWR thread-suspend handler WITHOUT SA_ONSTACK: that handler compares
    // the interrupted sp against the thread's own stack bounds to decide
    // whether to actually suspend (sem_post + sigsuspend) or bail. Running it
    // on the altstack made sp fall outside those bounds, so the handler took
    // the bail path and never parked — the GC suspender then re-signalled
    // forever (the a Bun program startup deadlock).
    if ((action->flags & SA_ONSTACK_) && current->altstack &&
            !is_on_altstack(sp)) {
        sp = current->altstack + current->altstack_size;
    }
    sp -= frame_size;
    // ARM64 requires the stack to be 16-byte aligned.
    sp &= ~0xf;
    current->cpu.sp = sp;

    // Update the mask. By default the signal will be blocked while in the
    // handler, but sigaction is allowed to customize this.
    if (!(action->flags & SA_NODEFER_))
        sigset_add(&current->blocked, info->sig);
    current->blocked |= action->mask;

    // these have to be filled in after the location of the frame is known
    frame.pinfo = sp + offsetof(struct rt_sigframe_, info);
    frame.puc = sp + offsetof(struct rt_sigframe_, uc);
    // ARM64 ABI: x0=signum, x1=siginfo*, x2=ucontext*
    current->cpu.regs[1] = frame.pinfo;
    current->cpu.regs[2] = frame.puc;

    // install frame
    if (user_write(sp, &frame, frame_size)) {
        printk("failed to install frame for %d at %#x\n", info->sig, sp);
        deliver_signal(current, SIGSEGV_, SIGINFO_NIL);
    }

    // Set LR to the signal return trampoline.
    current->cpu.regs[30] = frame.restorer;

    if (action->flags & SA_RESETHAND_)
        *action = (struct sigaction_) {.handler = SIG_DFL_};
    current->signal_handler_ran = true;
}

// Called with the sighand lock held. Returns the signal to deliver: the one
// the tracer passed when resuming, or 0 for none.
static int signal_delivery_stop(int sig, struct siginfo_ *info) {
    unlock(&current->sighand->lock);
    int resume_sig = ptrace_stop(sig, PTRACE_STOP_SIGNAL, info);
    if (resume_sig < 0)
        do_exit_group(SIGKILL_);
    lock(&current->sighand->lock);
    return resume_sig;
}

bool signal_pending(void) {
    if (current == NULL || current->sighand == NULL)
        return false;
    lock(&current->sighand->lock);
    bool pending = !!(current->pending & ~current->blocked);
    unlock(&current->sighand->lock);
    return pending;
}

// Tells the parent that this process was stopped or continued
static void tell_parent(void) {
    lock(&pids_lock);
    // the first process has no parent to tell
    struct task *parent = current->parent;
    if (parent != NULL) {
        notify(&parent->group->child_exit);
        bool wanted = false;
        if (parent->sighand != NULL) {
            lock(&parent->sighand->lock);
            wanted = !(parent->sighand->action[SIGCHLD_].flags & SA_NOCLDSTOP_);
            unlock(&parent->sighand->lock);
        }
        if (wanted) {
            // CLD_STOPPED with the signal that stopped it, or CLD_CONTINUED
            lock(&current->group->lock);
            bool stopped = current->group->stopped;
            int stop_sig = (current->group->group_exit_code >> 8) & 0xff;
            unlock(&current->group->lock);
            struct siginfo_ info = {
                .code = stopped ? CLD_STOPPED_ : CLD_CONTINUED_,
                .child.pid = current->group->leader->pid,
                .child.uid = current->uid,
                .child.status = stopped ? stop_sig : SIGCONT_,
            };
            send_signal(parent, current->group->leader->exit_signal, info);
        }
    }
    unlock(&pids_lock);
}

// Signals that a fault raises in the program itself go first, as in Linux
// (SYNCHRONOUS_MASK in kernel/signal.c).
#define SYNCHRONOUS_SIGNALS ((1ull << (SIGSEGV_ - 1)) | (1ull << (SIGBUS_ - 1)) | \
        (1ull << (SIGILL_ - 1)) | (1ull << (SIGTRAP_ - 1)) | (1ull << (SIGFPE_ - 1)) | \
        (1ull << (SIGSYS_ - 1)))

static bool signal_is_queued(struct task *task, int sig) {
    struct sigqueue *sigqueue;
    list_for_each_entry(&task->queue, sigqueue, queue)
        if (sigqueue->info.sig == sig)
            return true;
    return false;
}

// The queued signal to deliver next, or NULL: a synchronous signal first,
// then the lowest-numbered one, and for several instances of a real-time
// signal the oldest (the queue is in arrival order). Must be called with
// the task's sighand->lock.
static struct sigqueue *next_queued_signal(struct task *task, sigset_t_ blocked) {
    struct sigqueue *sigqueue, *best = NULL;
    bool best_sync = false;
    list_for_each_entry(&task->queue, sigqueue, queue) {
        int sig = sigqueue->info.sig;
        if (sigset_has(blocked, sig))
            continue;
        bool sync = sig < 64 && (SYNCHRONOUS_SIGNALS & (1ull << (sig - 1)));
        if (best == NULL || (sync && !best_sync) ||
                (sync == best_sync && sig < best->info.sig)) {
            best = sigqueue;
            best_sync = sync;
        }
    }
    return best;
}

void receive_signals(void) {
    lock(&current->group->lock);
    bool was_stopped = current->group->stopped;
    unlock(&current->group->lock);

    struct sighand *sighand = current->sighand;
    if (sighand == NULL)
        return;
    lock(&sighand->lock);
    current->signal_handler_ran = false;

    // A saved mask means that the last system call was a call like sigsuspend
    // that changes the mask during the call. Only ignore a signal right now if
    // it was both blocked during the call and should still be blocked after
    // the call.
    sigset_t_ blocked = current->blocked;
    if (current->has_saved_mask) {
        blocked &= current->saved_mask;
        current->has_saved_mask = false;
        current->blocked = current->saved_mask;
    }

    // Like Linux's get_signal: take one signal at a time, in next_signal's
    // order, and stop once a handler's frame is set up. The next pending
    // signal is delivered after that handler returns (rt_sigreturn is a
    // system call), with the handler's mask in effect. Setting up every
    // frame in one pass ran the handlers in reverse order and ignored
    // sa_mask between them.
    struct sigqueue *sigqueue;
    while ((sigqueue = next_queued_signal(current, blocked)) != NULL) {
        int sig = sigqueue->info.sig;
        list_remove(&sigqueue->queue);
        if (!signal_is_queued(current, sig))
            sigset_del(&current->pending, sig);
        posix_timer_note_received(current, &sigqueue->info);

        if (current->ptrace.traced && sig != SIGKILL_) {
            // This notifies the parent, goes to sleep, and waits for the
            // parent to tell it to continue.
            // Any signals received while waiting are left on the queue, except
            // for SIGKILL_, which causes an immediate exit.
            int new_sig = signal_delivery_stop(sig, &sigqueue->info);
            if (new_sig > 0 && new_sig < NUM_SIGS) {
                struct siginfo_ info = sigqueue->info;
                if (new_sig != sig)
                    info = (struct siginfo_) {.code = SI_USER_};
                info.sig = new_sig;
                receive_signal(sighand, &info);
            }
        } else {
            receive_signal(sighand, &sigqueue->info);
        }
        free(sigqueue);
        if (current->signal_handler_ran)
            break;
    }

    unlock(&sighand->lock);

    // A system call that was interrupted by signals that didn't call a handler,
    // like SIGSTOP and then SIGCONT, continues: the program isn't supposed to
    // notice (Linux's ERESTARTSYS). An interrupted sleep continues for the time
    // it had left, through restart_syscall.
    if (current->syscall_interrupted && !current->signal_handler_ran &&
            current->cpu.pc == current->syscall_restart_pc &&
            current->group != NULL && !current->group->doing_group_exit) {
        current->cpu.pc -= 4;
        if (current->restart_sleep || current->restart_futex)
            current->cpu.regs[8] = 128; // restart_syscall
        else
            current->cpu.regs[0] = current->syscall_restart_arg0;
    }
    current->syscall_interrupted = false;
    current->syscall_restartable = false;

    // this got moved out of the switch case in receive_signal to fix locking problems
    if (!was_stopped) {
        lock(&current->group->lock);
        bool now_stopped = current->group->stopped;
        unlock(&current->group->lock);
        if (now_stopped)
            tell_parent();
    }
}

void wait_while_stopped(void) {
    struct tgroup *group = current->group;
    lock(&group->lock);
    while (group->stopped)
        wait_for_ignore_signals(&group->stopped_cond, &group->lock, NULL);
    bool tell = group->tell_continued;
    group->tell_continued = false;
    unlock(&group->lock);
    if (tell)
        tell_parent();
}

static void restore_sigcontext(struct sigcontext_ *context, struct cpu_state *cpu) {
    memcpy(cpu->regs, context->regs, sizeof(cpu->regs));
    cpu->sp = context->sp;
    cpu->pc = context->pc;
    arm64_set_nzcv(cpu, (uint32_t)context->pstate);

    // Restore FPSIMD context from extension area
    struct fpsimd_context_ *fpsimd = (struct fpsimd_context_ *)context->__reserved;
    if (fpsimd->magic == FPSIMD_MAGIC) {
        cpu->fpsr = fpsimd->fpsr;
        cpu->fpcr = fpsimd->fpcr;
        for (int i = 0; i < 32; i++) {
            cpu->fp[i].q = fpsimd->vregs[i];
        }
    }
}

int64_t sys_rt_sigreturn() {
    struct cpu_state *cpu = &current->cpu;
    struct rt_sigframe_ frame;
    addr_t sp = cpu->sp;  // Use addr_t (64-bit) for ARM64
    // ARM64 keeps SP pointing at the start of the frame.
    addr_t frame_addr = sp;
    if (user_get(frame_addr, frame)) {
        deliver_signal(current, SIGSEGV_, SIGINFO_NIL);
        return _EFAULT;
    }
    restore_sigcontext(&frame.uc.mcontext, cpu);

    lock(&current->sighand->lock);
    // FIXME this duplicates logic from sys_sigaltstack
    if (!is_on_altstack(sp) &&
            frame.uc.stack.size >= MINSIGSTKSZ_) {
        current->altstack = frame.uc.stack.stack;
        current->altstack_size = frame.uc.stack.size;
    }
    sigmask_set(frame.uc.sigmask);
    unlock(&current->sighand->lock);
    // Return the full 64-bit x0 from the restored context.
    // IMPORTANT: The caller (handle_interrupt) must NOT modify x0 after
    // this returns, because the full register state was restored from the
    // signal frame. We return int64_t to preserve all 64 bits.
    return (int64_t)cpu->regs[0];
}

struct sighand *sighand_new(void) {
    struct sighand *sighand = malloc(sizeof(struct sighand));
    if (sighand == NULL)
        return NULL;
    memset(sighand, 0, sizeof(struct sighand));
    sighand->refcount = 1;
    lock_init(&sighand->lock);
    return sighand;
}

struct sighand *sighand_copy(struct sighand *sighand) {
    struct sighand *new_sighand = sighand_new();
    if (new_sighand == NULL)
        return NULL;
    memcpy(new_sighand->action, sighand->action, sizeof(new_sighand->action));
    return new_sighand;
}

void sighand_release(struct sighand *sighand) {
    if (--sighand->refcount == 0) {
        free(sighand);
    }
}

static int do_sigaction(int sig, const struct sigaction_ *action, struct sigaction_ *oldaction) {
    if (sig >= NUM_SIGS)
        return _EINVAL;
    if (!signal_is_blockable(sig))
        return _EINVAL;

    struct sighand *sighand = current->sighand;
    lock(&sighand->lock);
    if (oldaction)
        *oldaction = sighand->action[sig];
    if (action)
        sighand->action[sig] = *action;
    unlock(&sighand->lock);
    return 0;
}

dword_t sys_rt_sigaction(dword_t signum, addr_t action_addr, addr_t oldaction_addr, dword_t sigset_size) {
    if (!sigset_size_valid(sigset_size))
        return _EINVAL;
    struct sigaction_ action = {}, oldaction;
    if (action_addr != 0) {
        int err = user_get_sigaction_arm64(action_addr, sigset_size, &action);
        if (err)
            return err;
    }
    STRACE("rt_sigaction(%d, %#x {handler=%#x, flags=%#x, restorer=%#x, mask=%#llx}, 0x%x, %d)", signum,
            action_addr, action.handler, action.flags, action.restorer,
            (unsigned long long) action.mask, oldaction_addr, sigset_size);

    int err = do_sigaction(signum,
            action_addr ? &action : NULL,
            oldaction_addr ? &oldaction : NULL);
    if (err < 0)
        return err;

    if (oldaction_addr != 0)
    {
        int err = user_put_sigaction_arm64(oldaction_addr, sigset_size, &oldaction);
        if (err)
            return err;
    }
    return err;
}

dword_t sys_sigaction(dword_t signum, addr_t action_addr, addr_t oldaction_addr) {
    return sys_rt_sigaction(signum, action_addr, oldaction_addr, 1);
}

static void sigmask_set(sigset_t_ set) {
    current->blocked = (set & ~UNBLOCKABLE_MASK);
}

static void sigmask_set_temp_unlocked(sigset_t_ mask) {
    current->saved_mask = current->blocked;
    current->has_saved_mask = true;
    sigmask_set(mask);
}

void sigmask_set_temp(sigset_t_ mask) {
    lock(&current->sighand->lock);
    sigmask_set_temp_unlocked(mask);
    unlock(&current->sighand->lock);
}

static int do_sigprocmask(dword_t how, sigset_t_ set) {
    if (how == SIG_BLOCK_)
        sigmask_set(current->blocked | set);
    else if (how == SIG_UNBLOCK_)
        sigmask_set(current->blocked & ~set);
    else if (how == SIG_SETMASK_)
        sigmask_set(set);
    else
        return _EINVAL;
    return 0;
}

dword_t sys_rt_sigprocmask(dword_t how, addr_t set_addr, addr_t oldset_addr, dword_t size) {
    if (!sigset_size_valid(size))
        return _EINVAL;

    sigset_t_ set;
    if (set_addr != 0) {
        int err = user_get_sigset(set_addr, size, &set);
        if (err)
            return err;
    }
    STRACE("rt_sigprocmask(%s, %#llx, %#x, %d)",
            how == SIG_BLOCK_ ? "SIG_BLOCK" :
            how == SIG_UNBLOCK_ ? "SIG_UNBLOCK" :
            how == SIG_SETMASK_ ? "SIG_SETMASK" : "??",
            set_addr != 0 ? (long long) set : -1, oldset_addr, size);

    if (oldset_addr != 0) {
        int err = user_put_sigset(oldset_addr, size, current->blocked);
        if (err)
            return err;
    }
    if (set_addr != 0) {
        struct sighand *sighand = current->sighand;
        lock(&sighand->lock);
        int err = do_sigprocmask(how, set);
        unlock(&sighand->lock);
        if (err < 0)
            return err;
    }
    return 0;
}

int_t sys_rt_sigpending(addr_t set_addr, dword_t size) {
    STRACE("rt_sigpending(%#x, %d)", set_addr, size);
    // as defined by the standard
    sigset_t_ pending = current->pending & current->blocked;
    return user_put_sigset(set_addr, size, pending);
}

static bool is_on_altstack(addr_t sp) {
    return sp > current->altstack && sp <= current->altstack + current->altstack_size;
}

static void altstack_to_user(struct stack_t_ *user_stack) {
    user_stack->stack = current->altstack;
    user_stack->size = current->altstack_size;
    user_stack->flags = 0;
    if (current->altstack == 0)
        user_stack->flags |= SS_DISABLE_;
    if (is_on_altstack(current->cpu.sp))
        user_stack->flags |= SS_ONSTACK_;
}

dword_t sys_sigaltstack(addr_t ss_addr, addr_t old_ss_addr) {
    STRACE("sigaltstack(0x%x, 0x%x)", ss_addr, old_ss_addr);
    struct sighand *sighand = current->sighand;
    lock(&sighand->lock);
    if (old_ss_addr != 0) {
        struct stack_t_ old_ss;
        altstack_to_user(&old_ss);
        if (user_put(old_ss_addr, old_ss)) {
            unlock(&sighand->lock);
            return _EFAULT;
        }
    }
    if (ss_addr != 0) {
        if (is_on_altstack(current->cpu.sp)) {
            unlock(&sighand->lock);
            return _EPERM;
        }
        struct stack_t_ ss;
        if (user_get(ss_addr, ss)) {
            unlock(&sighand->lock);
            return _EFAULT;
        }
        if (ss.flags & SS_DISABLE_) {
            current->altstack = 0;
        } else {
            if (ss.size < MINSIGSTKSZ_) {
                unlock(&sighand->lock);
                return _ENOMEM;
            }
            current->altstack = ss.stack;
            current->altstack_size = ss.size;
        }
    }
    unlock(&sighand->lock);
    return 0;
}

int_t sys_rt_sigsuspend(addr_t mask_addr, uint_t size) {
    sigset_t_ mask;
    int err = user_get_sigset(mask_addr, size, &mask);
    if (err)
        return err;
    STRACE("sigsuspend(0x%llx) = ...\n", (long long) mask);

    lock(&current->sighand->lock);
    sigmask_set_temp_unlocked(mask);
    while (wait_for(&current->pause, &current->sighand->lock, NULL) != _EINTR)
        continue;
    unlock(&current->sighand->lock);
    STRACE("%d done sigsuspend", current->pid);
    return _EINTR;
}

int_t sys_pause(void) {
    lock(&current->sighand->lock);
    while (wait_for(&current->pause, &current->sighand->lock, NULL) != _EINTR)
        continue;
    unlock(&current->sighand->lock);
    return _EINTR;
}

bool signal_dequeue(struct task *task, sigset_t_ set, struct siginfo_ *info) {
    struct sigqueue *sigqueue, *found = NULL;
    list_for_each_entry(&task->queue, sigqueue, queue) {
        if (sigset_has(set, sigqueue->info.sig)) {
            found = sigqueue;
            break;
        }
    }
    if (found == NULL) {
        task->pending &= ~set;
        return false;
    }
    list_remove(&found->queue);
    *info = found->info;
    free(found);
    posix_timer_note_received(task, info);

    // There can be more than one of the same realtime signal
    list_for_each_entry(&task->queue, sigqueue, queue)
        if (sigqueue->info.sig == info->sig)
            return true;
    sigset_del(&task->pending, info->sig);
    return true;
}

int_t sys_rt_sigtimedwait(addr_t set_addr, addr_t info_addr, addr_t timeout_addr, uint_t set_size) {
    sigset_t_ set;
    int err = user_get_sigset(set_addr, set_size, &set);
    if (err)
        return err;
    struct timespec timeout;
    if (timeout_addr != 0) {
        struct timespec_ fake_timeout;
        if (user_get(timeout_addr, fake_timeout))
            return _EFAULT;
        timeout.tv_sec = fake_timeout.sec;
        timeout.tv_nsec = fake_timeout.nsec;
    }
    STRACE("sigtimedwait(%#llx, %#x, %#x) = ...\n", (long long) set, info_addr, timeout_addr);

    lock(&current->sighand->lock);
    assert(current->waiting == 0);
    current->waiting = set;
    // A signal in `set` is normally BLOCKED by the caller — that is how
    // sigwait/sigtimedwait are used (bind9's isc_app_run blocks SIGTERM/SIGINT
    // in every thread and waits for them here). wait_for() classifies a wakeup
    // as "real" only when (pending & ~blocked) != 0, so a delivery of a blocked
    // signal — the only kind this syscall exists to consume — always reads as a
    // spurious wakeup: deliver_signal queues it and notifies waiting_cond, we
    // wake, wait_for returns 0, and the old `while (wait_err == 0)` loop went
    // straight back to sleep. Forever. Field case: bind-tools nslookup prints
    // its answer, isc_app_shutdown raises SIGTERM at the sigwaiting main
    // thread, the wake is discarded, and the process hangs with
    // pending=0x4002 blocked=0x4003 (SIGTERM+SIGINT delivered, never consumed);
    // Ctrl-C dies the same way, and only unblockable SIGKILL gets through.
    // The loop must therefore check for awaited-signal arrival itself, before
    // every sleep — which also consumes a signal that was already pending on
    // entry, as POSIX requires.
    // Each wait gets the time left until one end time: waking up for something
    // else (like a stop and continue) used to start the whole time over.
    struct timespec end = {0};
    if (timeout_addr != 0) {
        struct timespec start;
        clock_gettime(CLOCK_MONOTONIC, &start);
        long long ns = (long long) start.tv_nsec + timeout.tv_nsec;
        end.tv_sec = start.tv_sec + timeout.tv_sec + ns / 1000000000LL;
        end.tv_nsec = ns % 1000000000LL;
    }
    int wait_err = 0;
    while (!(current->pending & set)) {
        if (timeout_addr != 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long long left = (long long) (end.tv_sec - now.tv_sec) * 1000000000LL + (end.tv_nsec - now.tv_nsec);
            if (left <= 0) {
                wait_err = _ETIMEDOUT;
                break;
            }
            timeout = (struct timespec) {left / 1000000000LL, left % 1000000000LL};
        }
        wait_err = wait_for(&current->pause, &current->sighand->lock, timeout_addr == 0 ? NULL : &timeout);
        if (wait_err != 0)
            break;
    }
    current->waiting = 0;
    if (wait_err == _ETIMEDOUT) {
        unlock(&current->sighand->lock);
        STRACE("sigtimedwait timed out\n");
        return _EAGAIN;
    }

    struct siginfo_ info;
    bool found = signal_dequeue(current, set, &info);
    unlock(&current->sighand->lock);
    if (!found)
        return _EINTR;
    if (info_addr != 0)
        if (user_put(info_addr, info))
            return _EFAULT;
    STRACE("done sigtimedwait = %d\n", info.sig);
    return info.sig;
}

// A signal sent to a process (kill, killpg) can be taken by any of its threads
// that doesn't block it, like on Linux. It used to go to the thread it was
// addressed to, usually the main one, and wait there forever if that thread
// blocked it, which is how many programs (and Go, Java and glibc's timers)
// arrange for one thread to handle signals. pids_lock must be held.
static struct task *signal_target_thread(struct task *task, int sig) {
    if (!signal_is_blockable(sig) || task->sighand == NULL)
        return task;
    struct task *target = task;
    lock(&task->sighand->lock);
    if (sigset_has(task->blocked & ~task->waiting, sig) || task->exiting || task->zombie) {
        struct task *thread;
        list_for_each_entry(&task->group->threads, thread, group_links) {
            if (thread->exiting || thread->zombie || thread->sighand != task->sighand)
                continue;
            if (!sigset_has(thread->blocked & ~thread->waiting, sig)) {
                target = thread;
                break;
            }
        }
    }
    unlock(&task->sighand->lock);
    return target;
}

static int kill_task_or_thread(struct task *task, dword_t sig, bool whole_process);
static int kill_task(struct task *task, dword_t sig) {
    return kill_task_or_thread(task, sig, true);
}
static int kill_task_or_thread(struct task *task, dword_t sig, bool whole_process) {
    if (!superuser() &&
            current->uid != task->uid &&
            current->uid != task->suid &&
            current->euid != task->uid &&
            current->euid != task->suid)
        return _EPERM;
    // Like Linux, the first process (init) only gets the signals it has a handler for, or that it blocked: it can wait
    // for those with sigtimedwait, which is what busybox init does. Anything else, even SIGKILL and SIGSTOP, is dropped,
    // so it can't be stopped or killed by accident.
    if (task->parent == NULL && sig != 0 && task->sighand != NULL) {
        lock(&task->sighand->lock);
        bool handled = signal_action(task->sighand, sig) == SIGNAL_CALL_HANDLER ||
            (signal_is_blockable(sig) && sigset_has(task->blocked, sig));
        unlock(&task->sighand->lock);
        if (!handled)
            return 0;
    }
    struct siginfo_ info = {
        .code = SI_USER_,
        .kill.pid = current->pid,
        .kill.uid = current->uid,
    };
    if (whole_process && sig != 0)
        task = signal_target_thread(task, sig);
    send_signal(task, sig, info);
    return 0;
}

static int kill_group(pid_t_ pgid, dword_t sig) {
    struct pid *pid = pid_get(pgid);
    if (pid == NULL) {
        unlock(&pids_lock);
        return _ESRCH;
    }
    struct tgroup *tgroup;
    int err = _EPERM;
    list_for_each_entry(&pid->pgroup, tgroup, pgroup) {
        int kill_err = kill_task(tgroup->leader, sig);
        // killing a group should return an error only if no process can be signaled
        if (err == _EPERM)
            err = kill_err;
    }
    return err;
}

static int kill_everything(dword_t sig) {
    int err = _EPERM;
    for (int i = 2; i < MAX_PID; i++) {
        struct task *task = pid_get_task(i);
        if (task == NULL || task == current || !task_is_leader(task))
            continue;
        int kill_err = kill_task(task, sig);
        if (err == _EPERM)
            err = kill_err;
    }
    return err;
}

static int do_kill(pid_t_ pid, dword_t sig, pid_t_ tgid, bool thread_only) {
    STRACE("kill(%d, %d)", pid, sig);
    if (sig >= NUM_SIGS)
        return _EINVAL;
    if (pid == 0)
        pid = -current->group->pgid;

    int err;
    lock(&pids_lock);

    if (pid == -1) {
        err = kill_everything(sig);
    } else if (pid < 0) {
        err = kill_group(-pid, sig);
    } else {
        struct task *task = pid_get_task(pid);
        if (task == NULL) {
            unlock(&pids_lock);
            return _ESRCH;
        }

        // If tgid is nonzero, it must be correct
        if (tgid != 0 && task->tgid != tgid) {
            unlock(&pids_lock);
            return _ESRCH;
        }

        // tkill and tgkill name one thread; kill names the process
        err = kill_task_or_thread(task, sig, !thread_only);
    }

    unlock(&pids_lock);
    return err;
}

dword_t sys_kill(pid_t_ pid, dword_t sig) {
    return do_kill(pid, sig, 0, false);
}
dword_t sys_tgkill(pid_t_ tgid, pid_t_ tid, dword_t sig) {
    if (tid <= 0 || tgid <= 0)
        return _EINVAL;
    return do_kill(tid, sig, tgid, true);
}
dword_t sys_tkill(pid_t_ tid, dword_t sig) {
    if (tid <= 0)
        return _EINVAL;
    return do_kill(tid, sig, 0, true);
}

static int_t sigqueue_task(pid_t_ tgid, pid_t_ pid, int_t sig, addr_t info_addr) {
    if (sig < 0 || sig >= NUM_SIGS)
        return _EINVAL;
    struct siginfo_ info;
    if (user_get(info_addr, info))
        return _EFAULT;
    lock(&pids_lock);
    struct task *task = pid_get_task(pid);
    int_t err = 0;
    if (task == NULL || (tgid != 0 && task->tgid != tgid))
        err = _ESRCH;
    else if (info.code >= 0 && task->tgid != current->tgid)
        err = _EPERM; // don't let it pretend to be from the kernel, or kill
    else if (!superuser() && current->uid != task->uid && current->uid != task->suid && current->euid != task->uid && current->euid != task->suid)
        err = _EPERM;
    else
        send_signal(task, sig, info);
    unlock(&pids_lock);
    return err;
}
int_t sys_rt_sigqueueinfo(pid_t_ pid, int_t sig, addr_t info_addr) {
    STRACE("rt_sigqueueinfo(%d, %d, %#llx)", pid, sig, (long long) info_addr);
    if (pid <= 0)
        return _EINVAL;
    return sigqueue_task(0, pid, sig, info_addr);
}
int_t sys_rt_tgsigqueueinfo(pid_t_ tgid, pid_t_ pid, int_t sig, addr_t info_addr) {
    STRACE("rt_tgsigqueueinfo(%d, %d, %d, %#llx)", tgid, pid, sig, (long long) info_addr);
    if (pid <= 0 || tgid <= 0)
        return _EINVAL;
    return sigqueue_task(tgid, pid, sig, info_addr);
}
