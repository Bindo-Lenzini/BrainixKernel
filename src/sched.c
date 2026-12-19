// BrainixKernel — sched.c
//
// Round-robin. При переключении на user-задачу — TTBR0 с её ASID.
// TLB не сбрасываем: записи для каждого ASID сосуществуют.

#include "sched.h"
#include "task.h"
#include "mmu.h"
#include "spinlock.h"
#include "cpu.h"
#include "smp.h"
#include "service.h"
#include "fp.h"

#ifndef SCHED_HOST_TEST
extern void uart_puts(const char *s);
extern void uart_putu(uint64_t v);
extern void uart_puthex(uint64_t v);
static void sched_bad_stack(const char *where, const task_t *t, uint64_t sp) {
    uart_puts("\n[sched bad stack] "); uart_puts(where);
    uart_puts(" task="); uart_puts(t ? t->name : "?");
    uart_puts(" id="); uart_putu(t ? t->id : 0);
    uart_puts(" sp="); uart_puthex(sp);
    uart_puts(" kbase="); uart_puthex(t ? t->kstack_base : 0);
    uart_puts(" current=");
    uart_puthex((uint64_t)(uintptr_t)(t ? t->sp_saved : 0));
    uart_puts("\n[halted]\n");
    for (;;) __asm__ volatile("wfe");
}
#define SCHED_CHECK_STACK(where, t, sp) do { \
    uint64_t __sp = (sp); \
    uint64_t __base = (t) ? (t)->kstack_base : 0; \
    if (!(t) || !__base || __sp < __base || \
        __sp > __base + TASK_STACK_SIZE - 0x120) \
        sched_bad_stack(where, (t), __sp); \
} while (0)
#else
#define SCHED_CHECK_STACK(where, t, sp) ((void)0)
#endif

static spinlock_t sched_lock = SPINLOCK_INIT;


static task_t *g_head = 0;
static uint64_t g_reaper_id;
// Incremented whenever blocked tasks may have become runnable. A task that is
// about to block compares its snapshot with this value: if an event arrived
// between the failed syscall and the block, the syscall is retried instead of
// sleeping through a lost wakeup (possible now that events come from APs).
static uint64_t g_wake_generation;

#ifdef SCHED_HOST_TEST
void sched_test_set_cpu_id(uint32_t cpu_id) {
    cpu_test_set_id(cpu_id);
}

// Reset all scheduler-global state for a fresh fuzz/stress iteration. Only the
// per-CPU "current" pointers, idle tasks and sched_active flags are left alone:
// the host harness owns those. Must be called with no other scheduler activity.
void sched_test_reset(void) {
    spinlock_init(&sched_lock);
    g_head = 0;
    g_reaper_id = 0;
    __atomic_store_n(&g_wake_generation, 0, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < cpu_count(); i++) {
        cpu_local_t *c = cpu_by_id(i);
        if (c) {
            c->current = 0;
            c->retired = 0;
            c->resched_pending = 0;
        }
    }
}
#endif

static int task_is_current_unlocked(const task_t *task) {
    for (uint32_t i = 0; i < cpu_count(); i++) {
        cpu_local_t *cpu = cpu_by_id(i);
        if (cpu && cpu->current == task) return 1;
    }
    return 0;
}

static task_t *find_task_unlocked(uint64_t id) {
    if (!g_head || id == 0) return 0;

    task_t *p = g_head;
    do {
        if (p->id == id) return p;
        p = p->next;
    } while (p != g_head);
    return 0;
}

void sched_add(task_t *t) {
    if (!t) return;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    if (!g_head) {
        g_head = t;
        t->next = t;
        spinlock_unlock_irqrestore(&sched_lock, irq_state);
#ifndef SCHED_HOST_TEST
        smp_reschedule_others();
#endif
        return;
    }

    task_t *p = g_head;
    while (p->next != g_head) p = p->next;
    p->next = t;
    t->next = g_head;
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
#ifndef SCHED_HOST_TEST
    smp_reschedule_others();
#endif
}

static int sched_remove_unlocked(task_t *t) {
    if (!t || !g_head || task_is_current_unlocked(t)) return 0;

    task_t *prev = g_head;
    while (prev->next != t && prev->next != g_head) prev = prev->next;
    if (prev->next != t) return 0;

    if (t == g_head) g_head = (t->next == t) ? 0 : t->next;
    prev->next = t->next;
    t->next = 0;
    return 1;
}

int sched_remove(task_t *t) {
    if (!t) return 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    if (!g_head || task_is_current_unlocked(t)) {
        spinlock_unlock_irqrestore(&sched_lock, irq_state);
        return 0;
    }
    int result = sched_remove_unlocked(t);
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
    return result;
}

int sched_set_reaper(task_t *t) {
    if (!t) return 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    if (find_task_unlocked(t->id) != t ||
        t->state == TASK_DEAD || t->state == TASK_REAPED) {
        spinlock_unlock_irqrestore(&sched_lock, irq_state);
        return 0;
    }

    g_reaper_id = t->id;
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
    return 1;
}

static void sched_reparent_children_unlocked(uint64_t parent_id) {
    if (!g_head) return;

    if (parent_id == g_reaper_id) g_reaper_id = 0;
    task_t *reaper = find_task_unlocked(g_reaper_id);
    if (!reaper || reaper->state == TASK_DEAD ||
        reaper->state == TASK_REAPED || reaper->id == parent_id) {
        reaper = 0;
    }

    task_t *p = g_head;
    do {
        if (p->parent_id == parent_id) {
            p->parent_id = reaper ? reaper->id : 0;
        }
        p = p->next;
    } while (p != g_head);
}

void sched_reparent_children(uint64_t parent_id) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    sched_reparent_children_unlocked(parent_id);
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
}

void sched_mark_current_dead(uint64_t exit_code) {
    cpu_local_t *cpu = cpu_local();
    if (!cpu || cpu->id >= cpu_count()) return;

    task_t *dying = cpu->current;
    // A thread, or a leader that still has threads, follows group semantics:
    // it drops only its own live reference and the group is reported once.
    // A vfork child shares its parent's mm but is its own process, so it must
    // take the normal leader path (and wake the suspended parent).
    if (dying && (dying->is_thread ||
                  (!dying->is_vfork && dying->mm &&
                   __atomic_load_n(&dying->mm->live, __ATOMIC_ACQUIRE) > 1))) {
        sched_thread_exit(exit_code);
        return;
    }

    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *current = cpu->current;
    uint64_t parent_id = 0;
    if (current && current->state != TASK_DEAD &&
        current->state != TASK_REAPED) {
        current->exit_code = exit_code;
        current->state = TASK_DEAD;
        if (current->mm)
            __atomic_sub_fetch(&current->mm->live, 1, __ATOMIC_ACQ_REL);
        parent_id = current->parent_id;
        sched_reparent_children_unlocked(current->id);
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);

    // A vfork child that exits without exec releases its suspended parent.
    if (current && current->vfork_parent_id)
        sched_vfork_complete(current);

    // POSIX: a child's death posts SIGCHLD to its parent (default: ignored).
#ifndef SCHED_HOST_TEST
    if (parent_id != 0 && current) {
        uint32_t child_uid = current->cred ? current->cred->euid : 0;
        int32_t status = current->exit_signal
            ? current->exit_signal : (int32_t)exit_code;
        int32_t code = current->exit_signal
            ? POSIX_CLD_KILLED : POSIX_CLD_EXITED;
        signal_notify_child_exit(parent_id, current->id, child_uid,
                                 status, code);
    }
#else
    (void)parent_id;
#endif

#ifndef SCHED_HOST_TEST
    // Stage 4: a dying task may be a managed service. Revoke its CSpace
    // (cascade) and schedule a bounded-authority restart. Runs after the
    // scheduler lock is released and while the task is still alive (it is not
    // reaped until a parent waits), so task->cspace is valid.
    if (current && current->state == TASK_DEAD)
        service_on_task_exit(current, exit_code);
#endif
}

// Kill a task that is not necessarily the caller. Used by the SMMU fault path:
// the offending driver may be blocked in a wait, so it cannot report its own
// death. The service teardown (CSpace revocation, sbuf/SMMU purge) runs here,
// after the scheduler lock is released, exactly once.
int sched_kill_task(uint64_t id, uint64_t exit_code) {
    if (id == 0) return 0;

    task_t *victim = 0;
    uint64_t parent_id = 0;
    uint32_t child_uid = 0;
    int signo = 0;

    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *t = find_task_unlocked(id);
    if (!t || t->state == TASK_DEAD || t->state == TASK_REAPED) {
        spinlock_unlock_irqrestore(&sched_lock, irq_state);
        return 0;
    }
    int was_running = (t->state == TASK_RUNNING);
    t->exit_code = exit_code;
    if (exit_code >= 128 && exit_code < 128 + 64) {
        signo = (int)(exit_code - 128);
        t->exit_signal = signo;
    }
    t->state = TASK_DEAD;
    if (t->mm)
        __atomic_sub_fetch(&t->mm->live, 1, __ATOMIC_ACQ_REL);
    parent_id = t->parent_id;
    child_uid = t->cred ? t->cred->euid : 0;
    // A task that is not currently executing on any CPU has an idle kernel
    // stack, so it can be reaped without waiting for a context switch.
    if (!was_running) t->switched_out = 1;
    sched_reparent_children_unlocked(t->id);
    victim = t;
    spinlock_unlock_irqrestore(&sched_lock, irq_state);

    if (victim->vfork_parent_id) sched_vfork_complete(victim);

#ifndef SCHED_HOST_TEST
    if (parent_id != 0)
        signal_notify_child_exit(parent_id, victim->id, child_uid,
                                 signo ? signo : (int32_t)exit_code,
                                 signo ? POSIX_CLD_KILLED : POSIX_CLD_EXITED);
    service_on_task_exit(victim, exit_code);
    smp_reschedule_others();
#else
    (void)parent_id;
    (void)child_uid;
    (void)signo;
#endif
    (void)sched_wake_blocked();
    return 1;
}

// Exit the calling thread. A thread is invisible to wait4/waitid; the group is
// reported exactly once, when the last thread has exited. A group leader that
// leaves while threads are still alive is parked in TASK_EXITING (never
// scheduled) until the last thread turns it into TASK_DEAD.
void sched_thread_exit(uint64_t exit_code) {
    cpu_local_t *cpu = cpu_local();
    if (!cpu || cpu->id >= cpu_count()) return;

    task_t *notify = 0;
    uint64_t parent_id = 0;
    uint64_t child_id = 0;
    uint32_t child_uid = 0;
    int32_t status = 0;
    int32_t code = 0;

    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *current = cpu->current;
    if (current && current->state != TASK_DEAD &&
        current->state != TASK_REAPED && current->state != TASK_EXITING) {
        current->exit_code = exit_code;
        uint32_t live = current->mm
            ? __atomic_sub_fetch(&current->mm->live, 1, __ATOMIC_ACQ_REL) : 0;

        if (live == 0) {
            current->state = TASK_DEAD;
            task_t *leader = find_task_unlocked(current->tgid);
            // The parent knows the group by the leader's id. The leader may
            // already be parked (TASK_EXITING) or, after exit_group(), dead.
            notify = (leader && leader != current) ? leader : current;
            if (notify != current) {
                notify->exit_code = exit_code;
                notify->exit_signal = current->exit_signal;
                notify->state = TASK_DEAD;
            }
            parent_id = notify->parent_id;
            child_id = notify->id;
            child_uid = notify->cred ? notify->cred->euid : 0;
            status = notify->exit_signal
                ? notify->exit_signal : (int32_t)notify->exit_code;
            code = notify->exit_signal
                ? POSIX_CLD_KILLED : POSIX_CLD_EXITED;
            if (notify->state == TASK_DEAD)
                sched_reparent_children_unlocked(notify->id);
        } else if (current->is_thread) {
            current->state = TASK_DEAD;
        } else {
            current->state = TASK_EXITING;
        }
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);

#ifndef SCHED_HOST_TEST
    // POSIX: the parent of the group is told once, through the leader's id.
    if (parent_id != 0 && notify) {
        signal_notify_child_exit(parent_id, child_id, child_uid,
                                 status, code);
    }
    // A managed service whose last thread died is restarted exactly once, on
    // the same path as a single-threaded service exit.
    if (notify && !notify->is_thread && notify->state == TASK_DEAD)
        service_on_task_exit(notify, notify->exit_code);
#else
    (void)parent_id; (void)child_id; (void)child_uid; (void)status; (void)code;
#endif
}

// exit_group(2): mark every other live task of the group dead and drop its
// live reference, so the caller becomes the last thread of the group. A task
// that is running on another CPU keeps executing until its next exception
// boundary, where the scheduler retires it (there is no signal-style kill).
// Returns the number of tasks marked dead.
int sched_exit_group_threads(uint64_t tgid, uint64_t self_id,
                             uint64_t exit_code) {
    int killed = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *self = find_task_unlocked(self_id);
    if (g_head) {
        task_t *p = g_head;
        do {
            if (p->id != self_id && p->tgid == tgid &&
                (p->state == TASK_RUNNING || p->state == TASK_READY ||
                 p->state == TASK_BLOCKED)) {
                // A task that is not RUNNING is not executing on any CPU, so
                // its kernel stack is already idle: it can be reaped without
                // waiting for a context switch. A RUNNING task on another CPU
                // publishes switched_out itself when it is next retired.
                if (p->state != TASK_RUNNING) p->switched_out = 1;
                p->exit_code = exit_code;
                p->state = TASK_DEAD;
                killed++;
            }
            p = p->next;
        } while (p != g_head);
    }
    if (self && self->mm && killed > 0)
        __atomic_sub_fetch(&self->mm->live, (uint32_t)killed, __ATOMIC_ACQ_REL);
    spinlock_unlock_irqrestore(&sched_lock, irq_state);

#ifndef SCHED_HOST_TEST
    if (killed) smp_reschedule_others();
#endif
    return killed;
}

// vfork: exec marks the child done so the suspended parent's clone() retry
// observes it. The generation bump covers a parent that is between checking
// and blocking.
void sched_vfork_complete(task_t *child) {
    if (!child) return;
    __atomic_store_n(&child->vfork_done, 1, __ATOMIC_RELEASE);

    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    __atomic_add_fetch(&g_wake_generation, 1, __ATOMIC_RELEASE);
    // Wake the parent suspended in clone(): it is blocked on exactly this
    // child id, so record the result here instead of relying on a timer. The
    // id itself must stay set until the parent consumes it: clone() retries
    // the SVC, and only a nonzero vfork_child_id tells it this is a resume
    // rather than a fresh vfork. Clearing it here used to make the retry
    // create another child (a vfork storm that leaked address spaces).
    if (g_head) {
        task_t *p = g_head;
        do {
            if (p->state == TASK_BLOCKED && p->vfork_child_id == child->id) {
                p->vfork_result = child->id;
                p->state = TASK_READY;
            }
            p = p->next;
        } while (p != g_head);
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);

#ifndef SCHED_HOST_TEST
    smp_reschedule_others();
#endif
}

int sched_vfork_done(uint64_t child_id) {
    int done = 1;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *t = find_task_unlocked(child_id);
    if (t)
        done = (t->state == TASK_DEAD || t->state == TASK_REAPED ||
                __atomic_load_n(&t->vfork_done, __ATOMIC_ACQUIRE));
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
    return done;
}

// Process-group and session ids live on every task of a thread group, so they
// are updated together under the scheduler lock.
void sched_set_group_ids(uint64_t tgid, uint64_t pgid, uint64_t sid) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    if (g_head) {
        task_t *p = g_head;
        do {
            if (p->tgid == tgid) {
                if (pgid) p->pgid = pgid;
                if (sid) p->sid = sid;
            }
            p = p->next;
        } while (p != g_head);
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
}

int sched_group_exists(uint64_t pgid, uint64_t sid) {
    int found = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    if (g_head) {
        task_t *p = g_head;
        do {
            if (!p->is_thread && p->tgid == p->id &&
                p->state != TASK_DEAD && p->state != TASK_REAPED &&
                p->pgid == pgid && p->sid == sid) {
                found = 1;
                break;
            }
            p = p->next;
        } while (p != g_head);
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
    return found;
}

int sched_task_group_info(uint64_t id, uint64_t *out_pgid, uint64_t *out_sid,
                          uint64_t *out_tgid, uint64_t *out_parent_id,
                          int *out_did_exec) {
    int found = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *t = find_task_unlocked(id);
    if (t && t->state != TASK_DEAD && t->state != TASK_REAPED) {
        if (out_pgid) *out_pgid = t->pgid;
        if (out_sid) *out_sid = t->sid;
        if (out_tgid) *out_tgid = t->tgid;
        if (out_parent_id) *out_parent_id = t->parent_id;
        if (out_did_exec) *out_did_exec = t->did_exec;
        found = 1;
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
    return found;
}

// Register the calling task as a futex waiter. The task stays RUNNING here;
// the dispatcher blocks it (or retries the syscall if a wake raced) through
// sched_block_retry_gen().
void sched_futex_wait_begin(uint64_t mm_key, uint64_t addr, uint32_t bits,
                            uint64_t deadline_ns) {
    cpu_local_t *cpu = cpu_local();
    if (!cpu || cpu->id >= cpu_count()) return;

    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *cur = cpu->current;
    if (cur) {
        cur->futex_mm = mm_key;
        cur->futex_addr = addr;
        cur->futex_bits = bits;
        cur->futex_deadline_ns = deadline_ns;
        __atomic_store_n(&cur->futex_waiting, 1, __ATOMIC_RELEASE);
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
}

// Wake up to `count` blocked futex waiters on (mm_key, addr) whose bit mask
// intersects `bits`. The wake generation is bumped even when no waiter is
// registered yet: a waiter that checked the word and registered just before
// this call must observe the change and retry instead of sleeping through it.
int sched_futex_wake(uint64_t mm_key, uint64_t addr, int count, uint32_t bits) {
    if (count <= 0) return 0;

    int woke = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    __atomic_add_fetch(&g_wake_generation, 1, __ATOMIC_RELEASE);
    if (g_head) {
        task_t *p = g_head;
        do {
            if (woke >= count) break;
            if (p->state == TASK_BLOCKED &&
                __atomic_load_n(&p->futex_waiting, __ATOMIC_ACQUIRE) &&
                p->futex_mm == mm_key && p->futex_addr == addr &&
                (p->futex_bits & bits) != 0) {
                __atomic_store_n(&p->futex_waiting, 0, __ATOMIC_RELEASE);
                p->futex_deadline_ns = 0;
                p->state = TASK_READY;
                woke++;
            }
            p = p->next;
        } while (p != g_head);
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);

#ifndef SCHED_HOST_TEST
    if (woke) smp_reschedule_others();
#endif
    return woke;
}

int sched_wait_child(uint64_t parent_id, int64_t child_id,
                     uint64_t *out_exit_code) {
    return sched_wait_child_status(parent_id, child_id, out_exit_code, 0, 0,
                                   0);
}

// Shared walk over the caller's children. With `reap` set a dead child is
// removed from the run queue, marked TASK_REAPED and returned for destruction;
// without it the child stays reapable (waitid(WNOWAIT)).
static int wait_child_common(uint64_t parent_id, int64_t child_id,
                             uint64_t pgid, int reap,
                             uint64_t *out_exit_code, int *out_exit_signal,
                             uint64_t *out_child_id, uint32_t *out_uid) {
    if (!out_exit_code) return -1;

    task_t *reaped = 0;
    uint64_t exit_code = 0;
    int exit_signal = 0;
    uint64_t child = 0;
    uint32_t uid = 0;
    int result = -1;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    if (g_head) {
        task_t *p = g_head;
        do {
            // Threads are invisible to wait4/waitid: only the group leader
            // (tgid == id) is reported, and only after the whole group died.
            if (!p->is_thread && p->parent_id == parent_id &&
                (pgid == 0 || p->pgid == pgid) &&
                (child_id == -1 || (uint64_t)child_id == p->id)) {
                // A group is reportable only once every thread has exited:
                // exit_group() marks the leader dead early, but a thread may
                // still be running on another CPU. A vfork child shares its
                // parent's mm, so it is always a group of one.
                uint32_t group_live = p->mm && !p->is_vfork
                    ? __atomic_load_n(&p->mm->live, __ATOMIC_ACQUIRE) : 0;
                if (p->state == TASK_DEAD && p->switched_out &&
                    group_live == 0 &&
                    !task_is_current_unlocked(p) &&
                    (!reap || sched_remove_unlocked(p))) {
                    exit_code = p->exit_code;
                    exit_signal = p->exit_signal;
                    child = p->id;
                    uid = p->cred ? p->cred->euid : 0;
                    if (reap) {
                        p->state = TASK_REAPED;
                        sched_reparent_children_unlocked(p->id);
                        reaped = p;
                    }
                    result = 1;
                    break;
                }
                // A dead child whose CPU has not finished the context
                // switch yet is not reapable (its kernel stack is still in
                // use), but the caller must not sleep through the exit:
                // bump the wake generation so a blocking wait retries until
                // switched_out is published at the next scheduler entry.
                if (p->state == TASK_DEAD && group_live == 0)
                    __atomic_add_fetch(&g_wake_generation, 1,
                                       __ATOMIC_RELEASE);
                // "any child" keeps scanning past live children so an exited
                // child later in the list is still reported; an explicit pid
                // is pending until that very child exits.
                result = 0;
                if (child_id != -1) break;
            }
            p = p->next;
        } while (p != g_head);
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);

    if (reaped) task_destroy(reaped);
    if (result == 1) {
        *out_exit_code = exit_code;
        if (out_exit_signal) *out_exit_signal = exit_signal;
        if (out_child_id) *out_child_id = child;
        if (out_uid) *out_uid = uid;
    }
    return result;
}

int sched_wait_child_status(uint64_t parent_id, int64_t child_id,
                            uint64_t *out_exit_code, int *out_exit_signal,
                            uint64_t *out_child_id, uint32_t *out_uid) {
    return wait_child_common(parent_id, child_id, 0, 1, out_exit_code,
                             out_exit_signal, out_child_id, out_uid);
}

int sched_wait_child_status_pgid(uint64_t parent_id, uint64_t pgid,
                                 uint64_t *out_exit_code,
                                 int *out_exit_signal,
                                 uint64_t *out_child_id, uint32_t *out_uid) {
    return wait_child_common(parent_id, -1, pgid, 1, out_exit_code,
                             out_exit_signal, out_child_id, out_uid);
}

int sched_peek_child_status(uint64_t parent_id, int64_t child_id,
                            uint64_t *out_exit_code, int *out_exit_signal,
                            uint64_t *out_child_id, uint32_t *out_uid) {
    return wait_child_common(parent_id, child_id, 0, 0, out_exit_code,
                             out_exit_signal, out_child_id, out_uid);
}

int sched_peek_child_status_pgid(uint64_t parent_id, uint64_t pgid,
                                 uint64_t *out_exit_code,
                                 int *out_exit_signal,
                                 uint64_t *out_child_id, uint32_t *out_uid) {
    return wait_child_common(parent_id, -1, pgid, 0, out_exit_code,
                             out_exit_signal, out_child_id, out_uid);
}

static task_t *reap_dead_orphans_unlocked(task_t *exclude) {
    task_t *reap_list = 0;
    if (!g_head) return reap_list;

    uint64_t count = 1;
    for (task_t *p = g_head->next; p != g_head; p = p->next) count++;

    task_t *p = g_head;
    for (uint64_t i = 0; i < count && g_head; i++) {
        task_t *next = p->next;
        // Dead orphans and dead threads are reaped here. A thread keeps its
        // group's parent id, so it is never reaped by wait4 and must not leak.
        if (p != exclude && p->switched_out &&
            !task_is_current_unlocked(p) &&
            p->state == TASK_DEAD &&
            (p->parent_id == 0 || p->is_thread)) {
            sched_reparent_children_unlocked(p->id);
            if (sched_remove_unlocked(p)) {
                p->state = TASK_REAPED;
                p->next = reap_list;
                reap_list = p;
            }
        }
        p = next;
    }
    return reap_list;
}

static void destroy_reaped_tasks(task_t *reap_list) {
    while (reap_list) {
        task_t *next = reap_list->next;
        reap_list->next = 0;
        task_destroy(reap_list);
        reap_list = next;
    }
}

#ifndef SCHED_HOST_TEST
// sched_switch_to() moves SP to the incoming task's frame and only then calls
// this tail, so the outgoing task can never be scheduled on another CPU while
// this CPU is still unwinding on its kernel stack. IRQs stay masked from the
// scheduler lock until the restored frame is eret'ed.
extern void sched_switch_to(uint64_t next_sp, uint64_t lock_state,
                            task_t *reap_list) __attribute__((noreturn));

void sched_switch_tail(uint64_t lock_state, task_t *reap_list) {
    (void)lock_state;
    spinlock_unlock(&sched_lock);
    destroy_reaped_tasks(reap_list);
}
#endif

// Pick the next runnable task. The per-CPU idle task is the fallback and is
// never part of the global run queue. DEAD/REAPED frames are never returned
// to an exception handler (H-1): the idle task takes over instead.
static task_t *pick_next_unlocked(task_t *current) {
    cpu_local_t *cpu = cpu_local();
    task_t *idle = cpu ? cpu->idle : 0;
    task_t *start = g_head;
    if (g_head && current && current != idle) start = current->next;

    if (g_head) {
        task_t *p = start;
        do {
            if (p->state == TASK_READY && !task_is_current_unlocked(p))
                return p;
            p = p->next;
        } while (p != start);
    }

    if (current && current->state == TASK_RUNNING) return current;

    if (idle && idle->state != TASK_DEAD && idle->state != TASK_REAPED &&
        !task_is_current_unlocked(idle)) {
        return idle;
    }
    return 0;
}

uint64_t sched_yield_from_frame(uint64_t sp) {
    cpu_local_t *cpu = cpu_local();
    if (!cpu || cpu->id >= cpu_count()) return sp;
    // Timer IRQs can arrive before sched_start() has installed the first
    // task frame. Until the CPU explicitly enters the scheduler, keep
    // returning the interrupted frame (no idle preemption during boot).
    if (!cpu->sched_active) return sp;

    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *prev = cpu->current;
    task_t *reap_list = 0;

    // Finalize the task we switched away from on this CPU's previous
    // scheduler entry. We are now running on a different kernel stack, so the
    // old stack is no longer in use and the task may be destroyed.
    task_t *retired = cpu->retired;
    if (retired) {
        cpu->retired = 0;
        retired->switched_out = 1;
        if (retired->parent_id == 0) {
            sched_reparent_children_unlocked(retired->id);
            if (sched_remove_unlocked(retired)) {
                retired->state = TASK_REAPED;
                retired->next = reap_list;
                reap_list = retired;
            }
        }
    } else if (prev && prev->in_syscall) {
        reap_list = reap_dead_orphans_unlocked(prev);
    }
    task_t *next = pick_next_unlocked(prev);
    if (!next) {
        spinlock_unlock_irqrestore(&sched_lock, irq_state);
        destroy_reaped_tasks(reap_list);
        return sp;
    }

    if (next == prev) {
        spinlock_unlock_irqrestore(&sched_lock, irq_state);
        destroy_reaped_tasks(reap_list);
        return sp;
    }

    task_t *retire = 0;
    if (prev) {
        // A parked group leader (TASK_EXITING) is switched away like a dead
        // task: the scheduler publishes switched_out so wait4 may later reap it
        // once the last thread turns it into TASK_DEAD.
        if (prev->state == TASK_DEAD || prev->state == TASK_REAPED ||
            prev->state == TASK_EXITING) {
            retire = prev;
        } else {
            SCHED_CHECK_STACK("save", prev, sp);
            prev->sp_saved = sp;
            if (prev->state == TASK_RUNNING) prev->state = TASK_READY;
        }
    }
    cpu->current = next;
    next->state = TASK_RUNNING;
    if (retire) cpu->retired = retire;
    // A deferred reschedule IPI (resched_pending) requested a switch while this
    // CPU was in a syscall. We are switching now, so the request is satisfied;
    // clearing it prevents a stale flag from causing a spurious yield on the
    // next SVC exit of whichever task runs here afterwards.
    cpu->resched_pending = 0;


    // Переключение TTBR0 с ASID. Без TLB flush: записи предыдущей
    // задачи остаются в TLB, помеченные её ASID.
    if (task_ttbr0(next)) {
        mmu_switch_ttbr0(task_ttbr0(next), task_asid(next));
    } else {
        mmu_switch_ttbr0(mmu_get_empty_l0_pa(), 0);
    }

    uint64_t next_sp = next->sp_saved;
    SCHED_CHECK_STACK("restore", next, next_sp);
#ifndef SCHED_HOST_TEST
    // Preserve kernel SIMD/FP state across the switch. Only kernel code (fb.c
    // pixel primitives, always invoked in task context) touches the FP
    // registers; userland is compiled -mgeneral-regs-only and never does. So
    // the FP context is saved/restored here, at the single context-switch
    // point, rather than on every exception. The next task's kernel FP state
    // must be live when it resumes on this CPU, whether it continues at EL1
    // (kernel task) or erets to EL0 (user task, which ignores FP anyway).
    if (prev) fp_save_state(prev->fp_state);
    fp_restore_state(next->fp_state);
#endif
#ifndef SCHED_HOST_TEST
    // The outgoing task must not be runnable on another CPU while this CPU is
    // still executing on its kernel stack. Switch SP first and release the
    // lock from the incoming stack: the tail never returns here.
    sched_switch_to(next_sp, irq_state, reap_list);
    __builtin_unreachable();
#else
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
    destroy_reaped_tasks(reap_list);
    return next_sp;
#endif
}

uint64_t sched_wait_generation(void) {
    return __atomic_load_n(&g_wake_generation, __ATOMIC_ACQUIRE);
}

uint64_t sched_block_retry(uint64_t sp) {
    return sched_block_retry_gen(sp, sched_wait_generation());
}

uint64_t sched_block_retry_gen(uint64_t sp, uint64_t generation) {
    cpu_local_t *cpu = cpu_local();
    if (!cpu || cpu->id >= cpu_count() || !sp) return sp;

    uint64_t *frame = (uint64_t *)sp;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *current = cpu->current;
    if (!current || current->state != TASK_RUNNING) {
        spinlock_unlock_irqrestore(&sched_lock, irq_state);
        return sp;
    }

    // A signal posted after the syscall returned EAGAIN but before the task
    // reached this point must not be lost by blocking. Leave ELR untouched and
    // let the dispatcher turn the pending signal into EINTR/restart.
    if (__atomic_load_n(&current->sig.interrupt, __ATOMIC_ACQUIRE)) {
        spinlock_unlock_irqrestore(&sched_lock, irq_state);
        return sp;
    }

    // An event may have been delivered after the syscall returned EAGAIN but
    // before this task blocked. Re-run the syscall instead of missing it.
    if (__atomic_load_n(&g_wake_generation, __ATOMIC_ACQUIRE) != generation) {
        frame[0x100 / 8] -= 4;
        spinlock_unlock_irqrestore(&sched_lock, irq_state);
        return sp;
    }

    frame[0x100 / 8] -= 4;
    current->state = TASK_BLOCKED;
    spinlock_unlock_irqrestore(&sched_lock, irq_state);

    uint64_t next_sp = sched_yield_from_frame(sp);
    if (next_sp == sp) {
        irq_state = spinlock_lock_irqsave(&sched_lock);
        current->state = TASK_RUNNING;
        spinlock_unlock_irqrestore(&sched_lock, irq_state);
        frame[0x100 / 8] += 4;
    }
#ifdef SMP_TRACE
    if (current->state == TASK_BLOCKED) {
        uart_puts("[tr:blk] task=");
        uart_puts(current->name);
        uart_puts(" blocked cpu=");
        uart_putu((uint64_t)cpu->id);
        uart_puts("\n");
    }
#endif
    return next_sp;
}

int sched_wake_sleepers(uint64_t now_ns) {
    int woke = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    if (g_head) {
        task_t *p = g_head;
        do {
            // The timer IRQ is also the futex timeout source: a waiter whose
            // monotonic deadline elapsed is made runnable so the retried
            // syscall can report ETIMEDOUT.
            int sleep_due = p->sleep_deadline_ns != 0 &&
                            now_ns >= p->sleep_deadline_ns;
            int futex_due = p->futex_deadline_ns != 0 &&
                            now_ns >= p->futex_deadline_ns;
            if (p->state == TASK_BLOCKED && (sleep_due || futex_due)) {
                if (futex_due) p->futex_waiting = 0;
                p->state = TASK_READY;
                woke = 1;
            }
            p = p->next;
        } while (p != g_head);
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);

#ifndef SCHED_HOST_TEST
    if (woke) smp_reschedule_others();
#endif
    return woke;
}

void sched_bump_wake_generation(void) {
    __atomic_add_fetch(&g_wake_generation, 1, __ATOMIC_RELEASE);
}

int sched_wake_blocked(void) {
    int woke = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    __atomic_add_fetch(&g_wake_generation, 1, __ATOMIC_RELEASE);
    if (g_head) {
        task_t *p = g_head;
        do {
            if (p->state == TASK_BLOCKED) {
                p->state = TASK_READY;
                woke = 1;
            }
            p = p->next;
        } while (p != g_head);
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);

#ifndef SCHED_HOST_TEST
    if (woke) smp_reschedule_others();
#endif
    return woke;
}

#ifndef SCHED_HOST_TEST
static void sched_idle_main(void) {
    for (;;) {
        // Stage 4: restart any service that died, with bounded authority.
        // No-op when nothing is pending. The idle task runs on every CPU, but
        // svc_inst_claim_restart is atomic, so only one CPU restarts a service.
        service_poll();
        __asm__ volatile("wfi" ::: "memory");
    }
}

int sched_init_idle_tasks(void) {
    for (uint32_t i = 0; i < cpu_count(); i++) {
        cpu_local_t *cpu = cpu_by_id(i);
        if (!cpu || cpu->idle) continue;

        task_t *idle = task_create("idle", sched_idle_main);
        if (!idle) return 0;
        cpu->idle = idle;
    }
    return 1;
}
#else
int sched_init_idle_tasks(void) { return 1; }
#endif

void sched_start(void) {
    cpu_local_t *cpu = cpu_local();
    if (!cpu || cpu->id >= cpu_count()) return;

    // Keep timer IRQs from switching away before the first task frame is restored.
#ifndef SCHED_HOST_TEST
    __asm__ volatile("msr daifset, #2\n\tisb" ::: "memory");
#endif
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *next = pick_next_unlocked(cpu->current);
    if (!next) {
        spinlock_unlock_irqrestore(&sched_lock, irq_state);
        return;
    }
    cpu->current = next;
    next->state = TASK_RUNNING;
    cpu->sched_active = 1;
    uint64_t next_sp = next->sp_saved;
    SCHED_CHECK_STACK("start", next, next_sp);
    uint64_t ttbr0_pa = task_ttbr0(next);
    uint16_t asid = task_asid(next);
    spinlock_unlock_irqrestore(&sched_lock, irq_state);

    if (ttbr0_pa) mmu_switch_ttbr0(ttbr0_pa, asid);
    jump_to_frame(next_sp);
}

task_t *sched_current(void) {
    cpu_local_t *cpu = cpu_local();
    return cpu ? cpu->current : 0;
}

task_t *sched_first(void) { return g_head; }

int sched_with_task(uint64_t id, int (*fn)(task_t *, void *), void *ctx) {
    if (!fn || id == 0) return 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *t = find_task_unlocked(id);
    int result = t ? fn(t, ctx) : 0;
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
    return result;
}

int sched_snapshot(sched_snapshot_t *out, int max) {
    if (!out || max <= 0) return 0;
    int n = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    if (g_head) {
        task_t *p = g_head;
        do {
            if (n >= max) break;
            sched_snapshot_t *e = &out[n++];
            e->id = p->id;
            e->tgid = p->tgid;
            e->parent_id = p->parent_id;
            e->start_ms = p->start_ms;
            e->ttbr0_pa = (p->mm && !p->is_thread) ? p->mm->ttbr0_pa : 0;
            e->cspace_id = (uint64_t)(uintptr_t)p->cspace;
            e->state = (uint32_t)p->state;
            uint32_t flags = 0;
            if (p->is_thread) flags |= SCHED_SNAP_THREAD;
            if (p->mm && p->mm->ttbr0_pa) flags |= SCHED_SNAP_EL0;
            if (p->smmu_rid_count) flags |= SCHED_SNAP_DRIVER;
            if (p->to_window) flags |= SCHED_SNAP_WINDOW;
            if (p->console_server) flags |= SCHED_SNAP_CONSOLE;
            if (p->vfs_backend) flags |= SCHED_SNAP_VFS;
            if (p->service) flags |= SCHED_SNAP_SERVICE;
            e->flags = flags;
            for (int i = 0; i < TASK_NAME_MAX; i++) e->name[i] = p->name[i];
            e->name[TASK_NAME_MAX - 1] = 0;
            p = p->next;
        } while (p != g_head);
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
    return n;
}

int sched_with_task_group(uint64_t pgid, int (*fn)(task_t *, void *),
                          void *ctx) {
    if (!fn) return 0;
    int visited = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    if (g_head) {
        task_t *p = g_head;
        do {
            if (!p->is_thread && p->tgid == p->id &&
                (pgid == 0 || p->pgid == pgid)) {
                visited++;
                if (fn(p, ctx)) break;
            }
            p = p->next;
        } while (p != g_head);
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
    return visited;
}
