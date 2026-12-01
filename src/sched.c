// BrainixKernel — sched.c
//
// Round-robin. При переключении на user-задачу — TTBR0 с её ASID.
// TLB не сбрасываем: записи для каждого ASID сосуществуют.

#include "sched.h"
#include "task.h"
#include "mmu.h"
#include "spinlock.h"
#include "smp.h"

static spinlock_t sched_lock = SPINLOCK_INIT;


static task_t *g_head = 0;
static task_t *g_current[SMP_MAX_CPUS];
static uint64_t g_reaper_id;
extern volatile int g_in_syscall[SMP_MAX_CPUS];

#ifdef SCHED_HOST_TEST
static _Thread_local uint32_t g_test_cpu_id;

void sched_test_set_cpu_id(uint32_t cpu_id) {
    g_test_cpu_id = cpu_id;
}
#endif

static inline int get_cpu_id(void) {
#ifdef SCHED_HOST_TEST
    return (int)g_test_cpu_id;
#else
    uint64_t mpidr;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    return (int)(mpidr & 0xFF);
#endif
}

static int task_is_current_unlocked(const task_t *task) {
    for (uint32_t i = 0; i < SMP_MAX_CPUS; i++) {
        if (g_current[i] == task) return 1;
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
        return;
    }

    task_t *p = g_head;
    while (p->next != g_head) p = p->next;
    p->next = t;
    t->next = g_head;
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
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
    int cpu_id = get_cpu_id();
    if (cpu_id < 0 || cpu_id >= SMP_MAX_CPUS) return;

    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *current = g_current[cpu_id];
    if (current && current->state != TASK_DEAD &&
        current->state != TASK_REAPED) {
        current->exit_code = exit_code;
        current->state = TASK_DEAD;
        sched_reparent_children_unlocked(current->id);
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
}

int sched_wait_child(uint64_t parent_id, int64_t child_id,
                     uint64_t *out_exit_code) {
    if (!out_exit_code) return -1;

    task_t *reaped = 0;
    int result = -1;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    if (g_head) {
        task_t *p = g_head;
        do {
            if (p->parent_id == parent_id &&
                (child_id == -1 || (uint64_t)child_id == p->id)) {
                if (p->state == TASK_DEAD &&
                    !task_is_current_unlocked(p) &&
                    sched_remove_unlocked(p)) {
                    *out_exit_code = p->exit_code;
                    sched_reparent_children_unlocked(p->id);
                    reaped = p;
                    result = 1;
                } else {
                    result = 0;
                }
                break;
            }
            p = p->next;
        } while (p != g_head);
    }
    spinlock_unlock_irqrestore(&sched_lock, irq_state);

    if (reaped) task_destroy(reaped);
    return result;
}

static task_t *reap_dead_orphans_unlocked(task_t *exclude) {
    task_t *reap_list = 0;
    if (!g_head) return reap_list;

    uint64_t count = 1;
    for (task_t *p = g_head->next; p != g_head; p = p->next) count++;

    task_t *p = g_head;
    for (uint64_t i = 0; i < count && g_head; i++) {
        task_t *next = p->next;
        if (p != exclude && !task_is_current_unlocked(p) &&
            p->state == TASK_DEAD && p->parent_id == 0) {
            sched_reparent_children_unlocked(p->id);
            if (sched_remove_unlocked(p)) {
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

static task_t *pick_next(task_t *current) {
    if (!g_head) return 0;

    task_t *start = current ? current->next : g_head;
    task_t *p = start;
    do {
        if (p->state == TASK_READY && !task_is_current_unlocked(p)) return p;
        p = p->next;
    } while (p != start);

    return current && current->state == TASK_RUNNING ? current : 0;
}

uint64_t sched_yield_from_frame(uint64_t sp) {
    int cpu_id = get_cpu_id();
    if (cpu_id < 0 || cpu_id >= SMP_MAX_CPUS) return sp;

    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *prev = g_current[cpu_id];
    task_t *reap_list = 0;
    if (cpu_id < SMP_MAX_CPUS && g_in_syscall[cpu_id])
        reap_list = reap_dead_orphans_unlocked(prev);
    task_t *next = pick_next(prev);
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

    if (prev) {
        prev->sp_saved = sp;
        if (prev->state == TASK_RUNNING) prev->state = TASK_READY;
    }
    g_current[cpu_id] = next;
    next->state = TASK_RUNNING;


    // Переключение TTBR0 с ASID. Без TLB flush: записи предыдущей
    // задачи остаются в TLB, помеченные её ASID.
    if (next->ttbr0_pa) {
        mmu_switch_ttbr0(next->ttbr0_pa, next->asid);
    } else {
        mmu_switch_ttbr0(mmu_get_empty_l0_pa(), 0);
    }

    uint64_t next_sp = next->sp_saved;
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
    destroy_reaped_tasks(reap_list);
    return next_sp;
}

uint64_t sched_block_retry(uint64_t sp) {
    int cpu_id = get_cpu_id();
    if (cpu_id < 0 || cpu_id >= SMP_MAX_CPUS || !sp) return sp;

    uint64_t *frame = (uint64_t *)sp;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *current = g_current[cpu_id];
    if (!current || current->state != TASK_RUNNING) {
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
    return next_sp;
}

void sched_wake_blocked(void) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    if (!g_head) {
        spinlock_unlock_irqrestore(&sched_lock, irq_state);
        return;
    }
    task_t *p = g_head;
    do {
        if (p->state == TASK_BLOCKED) p->state = TASK_READY;
        p = p->next;
    } while (p != g_head);
    spinlock_unlock_irqrestore(&sched_lock, irq_state);
}

void sched_start(void) {
    int cpu_id = get_cpu_id();
    if (cpu_id < 0 || cpu_id >= SMP_MAX_CPUS) return;

    // Keep timer IRQs from switching away before the first task frame is restored.
#ifndef SCHED_HOST_TEST
    __asm__ volatile("msr daifset, #2\n\tisb" ::: "memory");
#endif
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&sched_lock);
    task_t *next = pick_next(g_current[cpu_id]);
    if (!next) {
        spinlock_unlock_irqrestore(&sched_lock, irq_state);
        return;
    }
    g_current[cpu_id] = next;
    next->state = TASK_RUNNING;
    uint64_t next_sp = next->sp_saved;
    uint64_t ttbr0_pa = next->ttbr0_pa;
    uint16_t asid = next->asid;
    spinlock_unlock_irqrestore(&sched_lock, irq_state);

    if (ttbr0_pa) mmu_switch_ttbr0(ttbr0_pa, asid);
    jump_to_frame(next_sp);
}

task_t *sched_current(void) {
    int cpu_id = get_cpu_id();
    return cpu_id >= 0 && cpu_id < SMP_MAX_CPUS ? g_current[cpu_id] : 0;
}

task_t *sched_first(void) { return g_head; }
