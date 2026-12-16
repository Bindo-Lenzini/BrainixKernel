// BrainixKernel — signal.c
// POSIX signal state, kill(2), and EL0 delivery (Roadmap 2.0 item 3).
//
// Delivery is frame-based: when a task is about to return to EL0, the kernel
// rewrites its exception frame to enter the user handler with the interrupted
// context saved in a small frame on the user stack. The handler returns through
// a user-space trampoline that issues SYS_RT_SIGRETURN, which restores the
// saved context and blocked mask.
#include "signal.h"
#include "task.h"
#include "sched.h"
#include "uaccess.h"
#include "mmu.h"
#include "cred.h"

#define FRAME_ELR   (0x100 / 8)
#define FRAME_SPSR  (0x108 / 8)
#define FRAME_SP    (0x110 / 8)

typedef struct {
    uint64_t x[31];    // x0..x30
    uint64_t elr;      // interrupted PC
    uint64_t spsr;     // interrupted PSTATE
    uint64_t sp;       // interrupted user SP
    uint64_t signo;
    uint64_t oldmask;  // blocked mask to restore on sigreturn
} signal_frame_t;

_Static_assert(sizeof(signal_frame_t) == 0x120, "signal frame must be 0x120");

static int signal_default_ignored(int signo);
static int signal_default_stops(int signo);

void signal_task_init(task_signal_t *sig) {
    if (!sig) return;
    for (int i = 0; i < SIGNAL_MAX; i++) {
        sig->handler[i] = 0;
        sig->flags[i] = 0;
        sig->restorer[i] = 0;
        sig->mask[i] = 0;
    }
    sig->pending = 0;
    sig->blocked = 0;
    sig->interrupt = 0;
    sig->restart_armed = 0;
    sig->restart_frame = 0;
    for (int i = 0; i < 6; i++) sig->restart_args[i] = 0;
}

void signal_task_fork(task_signal_t *dst, const task_signal_t *src) {
    if (!dst) return;
    if (!src) { signal_task_init(dst); return; }
    for (int i = 0; i < SIGNAL_MAX; i++) {
        dst->handler[i] = src->handler[i];
        dst->flags[i] = src->flags[i];
        dst->restorer[i] = src->restorer[i];
        dst->mask[i] = src->mask[i];
    }
    // Handlers and the blocked mask are inherited; a fresh child has no
    // pending signals of its own.
    dst->pending = 0;
    dst->blocked = src->blocked;
    dst->interrupt = 0;
    dst->restart_armed = 0;
    dst->restart_frame = 0;
    for (int i = 0; i < 6; i++) dst->restart_args[i] = 0;
}

void signal_task_exec(task_signal_t *sig) {
    if (!sig) return;
    for (int i = 0; i < SIGNAL_MAX; i++) {
        // Ignored signals stay ignored across exec; caught handlers reset.
        sig->handler[i] = (sig->handler[i] == 1) ? 1 : 0;
        sig->flags[i] = 0;
        sig->restorer[i] = 0;
        sig->mask[i] = 0;
    }
    sig->pending = 0;
    sig->blocked = 0;
    sig->interrupt = 0;
    sig->restart_armed = 0;
    sig->restart_frame = 0;
    for (int i = 0; i < 6; i++) sig->restart_args[i] = 0;
}

int signal_action_set(task_signal_t *sig, int signo,
                      const posix_sigaction_t *act, posix_sigaction_t *old) {
    if (!sig || !posix_signal_valid(signo)) return -POSIX_EINVAL;
    if (signo == POSIX_SIGKILL || signo == POSIX_SIGSTOP)
        return -POSIX_EINVAL;

    if (old) {
        old->handler = (void (*)(int))(uintptr_t)sig->handler[signo];
        old->flags = sig->flags[signo];
        old->restorer = (void (*)(void))(uintptr_t)sig->restorer[signo];
        old->mask = sig->mask[signo];
    }
    if (!act) return 0;

    uint64_t handler = (uint64_t)(uintptr_t)act->handler;
    uint64_t restorer = (uint64_t)(uintptr_t)act->restorer;
    if (handler > 1) {
        if (handler < USER_CODE_BASE || handler >= USER_VA_LIMIT)
            return -POSIX_EFAULT;
        // A real handler must be able to return to user space through the
        // sigreturn trampoline; reject an action that cannot.
        if (restorer < USER_CODE_BASE || restorer >= USER_VA_LIMIT)
            return -POSIX_EINVAL;
    } else {
        restorer = 0;
    }

    sig->handler[signo] = handler;
    sig->flags[signo] = act->flags;
    sig->restorer[signo] = restorer;
    sig->mask[signo] = posix_sigset_sanitize(act->mask);
    return 0;
}

int signal_mask_set(task_signal_t *sig, int how, uint64_t set,
                    uint64_t *old_bits) {
    if (!sig) return -POSIX_ESRCH;
    if (how != POSIX_SIG_BLOCK && how != POSIX_SIG_UNBLOCK &&
        how != POSIX_SIG_SETMASK)
        return -POSIX_EINVAL;

    uint64_t mask = posix_sigset_sanitize(set);
    if (old_bits) *old_bits = sig->blocked;
    switch (how) {
    case POSIX_SIG_BLOCK:
        sig->blocked = posix_sigset_sanitize(sig->blocked | mask);
        break;
    case POSIX_SIG_UNBLOCK:
        sig->blocked &= ~mask;
        break;
    default:
        sig->blocked = mask;
        break;
    }
    return 0;
}

void signal_post(task_signal_t *sig, int signo) {
    if (!sig || !posix_signal_valid(signo)) return;
    __atomic_fetch_or(&sig->pending, 1ULL << signo, __ATOMIC_RELEASE);
}

// A deliverable signal arriving while the task is blocked in (or entering) a
// syscall must abort or restart that syscall instead of leaving the task
// asleep. Runs with the target task pinned by the scheduler lock.
static void signal_note_interrupt(task_t *t) {
    if (!t) return;
    int signo = signal_next_deliverable(&t->sig);
    if (signo == 0) return;
    if (t->state == TASK_BLOCKED || t->in_syscall)
        __atomic_store_n(&t->sig.interrupt, 1, __ATOMIC_RELEASE);
}

typedef struct {
    int blocked;
} wake_ctx_t;

static int post_child_exit_cb(task_t *t, void *v) {
    wake_ctx_t *ctx = (wake_ctx_t *)v;
    if (t->state == TASK_DEAD || t->state == TASK_REAPED) return 1;
    signal_post(&t->sig, POSIX_SIGCHLD);
    signal_note_interrupt(t);
    if (t->state == TASK_BLOCKED) ctx->blocked = 1;
    return 1;
}

void signal_notify_child_exit(uint64_t parent_id) {
    if (parent_id == 0) return;
    wake_ctx_t ctx = { 0 };
    (void)sched_with_task(parent_id, post_child_exit_cb, &ctx);
    if (ctx.blocked) (void)sched_wake_blocked();
}

typedef struct {
    task_t *sender;
    int     signo;
    int     result;
    int     blocked;
} send_ctx_t;

static int signal_send_cb(task_t *t, void *v) {
    send_ctx_t *ctx = (send_ctx_t *)v;
    ctx->result = 0;
    if (t->state == TASK_DEAD || t->state == TASK_REAPED) {
        ctx->result = -POSIX_ESRCH;
        return 1;
    }
    if (t != ctx->sender) {
        if (!ctx->sender->cred || !t->cred) {
            ctx->result = -POSIX_EPERM;
            return 1;
        }
        if (ctx->sender->cred->euid != 0 &&
            ctx->sender->cred->euid != t->cred->euid &&
            !cred_has_cap(ctx->sender->cred, CAP_KILL)) {
            ctx->result = -POSIX_EPERM;
            return 1;
        }
    }
    signal_post(&t->sig, ctx->signo);
    signal_note_interrupt(t);
    if (t->state == TASK_BLOCKED) ctx->blocked = 1;
    return 1;
}

int signal_send(uint64_t target_id, int signo) {
    task_t *sender = sched_current();
    if (!sender) return -POSIX_ESRCH;
    if (!posix_signal_valid(signo)) return -POSIX_EINVAL;

    send_ctx_t ctx = { sender, signo, -POSIX_ESRCH, 0 };
    (void)sched_with_task(target_id, signal_send_cb, &ctx);
    // A blocked task only observes the signal once it returns to EL0, so make
    // it runnable now instead of waiting for its original wakeup.
    if (ctx.blocked) (void)sched_wake_blocked();
    return ctx.result;
}

static int signal_probe_cb(task_t *t, void *v) {
    int *result = (int *)v;
    task_t *sender = sched_current();
    if (t->state == TASK_DEAD || t->state == TASK_REAPED) {
        *result = -POSIX_ESRCH;
        return 1;
    }
    if (t != sender) {
        if (!sender || !sender->cred || !t->cred) {
            *result = -POSIX_EPERM;
            return 1;
        }
        if (sender->cred->euid != 0 &&
            sender->cred->euid != t->cred->euid &&
            !cred_has_cap(sender->cred, CAP_KILL)) {
            *result = -POSIX_EPERM;
            return 1;
        }
    }
    *result = 0;
    return 1;
}

int signal_probe(uint64_t target_id) {
    if (!sched_current()) return -POSIX_ESRCH;
    int result = -POSIX_ESRCH;
    (void)sched_with_task(target_id, signal_probe_cb, &result);
    return result;
}

static int signal_default_ignored(int signo) {
    switch (signo) {
    case POSIX_SIGCHLD:
    case POSIX_SIGCONT:
    case POSIX_SIGURG:
    case POSIX_SIGWINCH:
    case POSIX_SIGIO:
        return 1;
    default:
        return 0;
    }
}

// Job-control stop signals are accepted but not acted on yet: there is no
// stopped task state or process-group model, so they behave like SIG_IGN.
static int signal_default_stops(int signo) {
    switch (signo) {
    case POSIX_SIGSTOP:
    case POSIX_SIGTSTP:
    case POSIX_SIGTTIN:
    case POSIX_SIGTTOU:
        return 1;
    default:
        return 0;
    }
}

int signal_next_deliverable(const task_signal_t *sig) {
    if (!sig) return 0;
    uint64_t deliverable = sig->pending & ~sig->blocked;
    for (int signo = 1; signo < SIGNAL_MAX; signo++) {
        if (!(deliverable & (1ULL << signo))) continue;
        if (signo == POSIX_SIGKILL) return signo;
        // Job-control stops are accepted but not acted on yet; they must not
        // interrupt a blocking syscall.
        if (signo == POSIX_SIGSTOP) continue;
        if (sig->handler[signo] == 1) continue;              // SIG_IGN
        if (sig->handler[signo] == 0) {
            if (signal_default_ignored(signo)) continue;
            if (signal_default_stops(signo)) continue;
        }
        return signo;
    }
    return 0;
}

static uint64_t signal_terminate(task_t *cur, int signo, uint64_t sp) {
    cur->exit_code = (uint64_t)(128 + signo);
    sched_mark_current_dead(cur->exit_code);
    return sched_yield_from_frame(sp);
}

uint64_t signal_deliver_frame(uint64_t sp, int *switched) {
    if (switched) *switched = 0;
    task_t *cur = sched_current();
    if (!cur) return sp;

    uint64_t *f = (uint64_t *)sp;
    // Only frames returning to EL0 can take a user signal, and a nested IRQ
    // during a syscall must leave delivery to the syscall-exit path.
    if ((f[FRAME_SPSR] & 0xF) != 0) return sp;
    if (cur->in_syscall) return sp;

    for (;;) {
        uint64_t deliverable = cur->sig.pending & ~cur->sig.blocked;
        if (!deliverable) {
            cur->sig.restart_armed = 0;
            return sp;
        }

        int signo = 1;
        while (signo < SIGNAL_MAX &&
               !(deliverable & (1ULL << signo))) signo++;
        if (signo >= SIGNAL_MAX) return sp;

        uint64_t bit = 1ULL << signo;
        cur->sig.pending &= ~bit;

        uint64_t handler = cur->sig.handler[signo];
        if (signo == POSIX_SIGKILL || signo == POSIX_SIGSTOP)
            handler = 0;   // cannot be caught

        if (handler == 1) continue;          // SIG_IGN
        if (handler == 0) {
            if (signal_default_ignored(signo)) continue;
            if (signal_default_stops(signo)) continue;
            if (switched) *switched = 1;
            return signal_terminate(cur, signo, sp);
        }

        // Build the user signal frame below the interrupted stack pointer.
        uint64_t user_sp = f[FRAME_SP];
        if (user_sp < sizeof(signal_frame_t))
            return signal_terminate(cur, POSIX_SIGSEGV, sp);
        uint64_t frame_va = (user_sp - sizeof(signal_frame_t)) & ~0xFULL;

        // Tie a pending SA_RESTART to the frame we are about to enter, so only
        // this handler's sigreturn restarts the interrupted syscall.
        if (cur->sig.restart_armed) {
            cur->sig.restart_frame = frame_va;
            cur->sig.restart_armed = 0;
        }

        signal_frame_t sf;
        for (int i = 0; i < 31; i++) sf.x[i] = f[i];
        sf.elr = f[FRAME_ELR];
        sf.spsr = f[FRAME_SPSR];
        sf.sp = user_sp;
        sf.signo = (uint64_t)signo;
        sf.oldmask = cur->sig.blocked;

        if (copy_to_user((void *)(uintptr_t)frame_va, &sf, sizeof(sf)) < 0) {
            if (switched) *switched = 1;
            return signal_terminate(cur, POSIX_SIGSEGV, sp);
        }

        uint64_t newmask = cur->sig.blocked | cur->sig.mask[signo];
        if (!(cur->sig.flags[signo] & POSIX_SA_NODEFER)) newmask |= bit;
        cur->sig.blocked = posix_sigset_sanitize(newmask);
        if (cur->sig.flags[signo] & POSIX_SA_RESETHAND)
            cur->sig.handler[signo] = 0;

        f[0] = (uint64_t)signo;                     // x0 = signal number
        f[30] = cur->sig.restorer[signo];           // x30 = trampoline
        f[FRAME_ELR] = handler;
        f[FRAME_SPSR] = SPSR_EL0T_UNMASKED;
        f[FRAME_SP] = frame_va;
        return sp;
    }
}

uint64_t signal_rt_sigreturn(uint64_t sp) {
    task_t *cur = sched_current();
    uint64_t *f = (uint64_t *)sp;
    uint64_t frame_va = f[0];

    signal_frame_t sf;
    if (!cur ||
        copy_from_user(&sf, (const void *)(uintptr_t)frame_va, sizeof(sf)) < 0 ||
        sf.elr == 0 || sf.elr >= USER_VA_LIMIT ||
        sf.sp >= USER_VA_LIMIT) {
        if (cur) {
            cur->exit_code = (uint64_t)(128 + POSIX_SIGSEGV);
            sched_mark_current_dead(cur->exit_code);
        }
        return sched_yield_from_frame(sp);
    }

    for (int i = 0; i < 31; i++) f[i] = sf.x[i];
    f[FRAME_ELR] = sf.elr;
    f[FRAME_SPSR] = SPSR_EL0T_UNMASKED;
    f[FRAME_SP] = sf.sp;
    cur->sig.blocked = posix_sigset_sanitize(sf.oldmask);

    // A blocking syscall with SA_RESTART was interrupted: re-issue the SVC
    // with its original arguments instead of returning EINTR to the caller.
    // Only the exact frame that armed the restart does this, so a nested
    // signal handler returning first cannot consume it.
    if (cur->sig.restart_frame == frame_va && frame_va != 0) {
        for (int i = 0; i < 6; i++) f[i] = cur->sig.restart_args[i];
        if (sf.elr >= 4) f[FRAME_ELR] = sf.elr - 4;
        cur->sig.restart_frame = 0;
    }
    return sp;
}
