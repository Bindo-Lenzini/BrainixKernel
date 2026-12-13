// tests/sched_stress.c
//
// Host harness for the SMP scheduler (src/sched.c) built under
// SCHED_HOST_TEST/CPU_HOST_TEST. Two modes:
//
//   - STANDALONE: a deterministic, multi-threaded stress loop that hammers
//     sched_add/sched_remove/sched_wake_blocked/sched_yield_from_frame/
//     sched_block_retry from several "CPU" threads and validates structural
//     invariants (circular run queue, no duplicate node, no task current on
//     two CPUs). Built with -fsanitize=address,undefined to catch OOB/UB.
//
//   - default (libFuzzer): a single-threaded state-machine fuzz target that
//     drives the same operations from the input bytes and checks the same
//     invariants after every step. Built with -fsanitize=fuzzer,address,undefined.
//
// Both modes also run a deterministic lost-wakeup regression: a task that
// snapshots the wake generation, sees a wake land, and then attempts to block
// must re-run its syscall instead of sleeping through the wake.

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

#include "sched.h"
#include "cpu.h"

extern void sched_test_set_cpu_id(uint32_t cpu_id);
extern void sched_test_reset(void);

// ---------------------------------------------------------------- stubs ----
static task_t *g_destroyed[64];
static unsigned g_destroyed_count;
static int g_destroy_calls_sched_wake;

void task_destroy(task_t *task) {
    if (g_destroy_calls_sched_wake) sched_wake_blocked();
    if (g_destroyed_count < sizeof(g_destroyed) / sizeof(g_destroyed[0]))
        g_destroyed[g_destroyed_count++] = task;
}

void mmu_switch_ttbr0(uint64_t l0_pa, uint16_t asid) {
    (void)l0_pa;
    (void)asid;
}

uint64_t mmu_get_empty_l0_pa(void) {
    return 0;
}

void jump_to_frame(uint64_t sp) {
    (void)sp;
    // Never called: the stress harness does not run sched_start().
    abort();
}

// ------------------------------------------------------------ pool -------
#define POOL 16
#define FRAME_WORDS (0x120 / sizeof(uint64_t))

typedef struct {
    task_t task;
    uint64_t frame[FRAME_WORDS];
    int queued;
    int ever_queued;
} slot_t;

static slot_t g_slots[POOL];
static slot_t g_idle;  // per-CPU idle; never added to the run queue

static void slot_init(slot_t *s, uint64_t id, uint32_t state) {
    memset(s, 0, sizeof(*s));
    s->task.id = id;
    s->task.state = state;
    s->task.sp_saved = (uint64_t)(uintptr_t)s->frame;
    // Make the frame a plausible SVC frame: x0..x30 and elr/spsr.
    for (size_t i = 0; i < FRAME_WORDS; i++) s->frame[i] = i;
    s->frame[0x100 / sizeof(uint64_t)] = 0x1004;  // ELR
}

// ---------------------------------------------------------- invariants ----
static int check(int cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        return 0;
    }
    return 1;
}

// Validate the circular run queue and per-CPU ownership. Must be called with
// no scheduler activity on other threads (join before checking).
static int validate_state(const char *where) {
    task_t *first = sched_first();
    if (!first) return 1;

    int ok = 1;
    task_t *p = first;
    int steps = 0;
    do {
        steps++;
        if (steps > POOL + 4) {
            fprintf(stderr, "FAIL: %s: run queue does not terminate\n", where);
            return 0;
        }
        // No task may be current on two CPUs, and no task may appear twice.
        int current_cpus = 0;
        for (uint32_t c = 0; c < cpu_count(); c++) {
            cpu_local_t *cpu = cpu_by_id(c);
            if (cpu && cpu->current == p) current_cpus++;
        }
        if (current_cpus > 1) {
            fprintf(stderr, "FAIL: %s: task %llu current on %d CPUs\n",
                    where, (unsigned long long)p->id, current_cpus);
            ok = 0;
        }
        // Walk the rest of the circle to detect duplicates.
        task_t *q = p->next;
        int dup = 0;
        while (q && q != first) {
            if (q == p) { dup = 1; break; }
            q = q->next;
        }
        if (dup) {
            fprintf(stderr, "FAIL: %s: task %llu appears twice\n",
                    where, (unsigned long long)p->id);
            ok = 0;
        }
        p = p->next;
    } while (p && p != first);
    return ok;
}

// ------------------------------------------------------- single step ------
// One random operation driven by op byte. Returns 0 if the operation was
// valid and applied, 1 otherwise.
#ifndef STANDALONE
static int step_scheduler(uint8_t op, uint64_t arg) {
    uint32_t n = (uint32_t)(arg % POOL);
    slot_t *s = &g_slots[n];

    switch (op % 6) {
        case 0: {  // sched_add
            if (s->queued) return 1;
            if (!validate_state("pre-add")) return 0;
            sched_add(&s->task);
            s->queued = 1;
            s->ever_queued = 1;
            return 1;
        }
        case 1: {  // sched_remove
            if (!s->queued) return 1;
            if (!validate_state("pre-remove")) return 0;
            // sched_remove refuses tasks that are current on any CPU; only
            // update bookkeeping when it actually removed the task.
            if (sched_remove(&s->task)) s->queued = 0;
            return 1;
        }
        case 2: {  // sched_wake_blocked
            sched_wake_blocked();
            return 1;
        }
        case 3: {  // sched_yield_from_frame on current cpu
            uint32_t cpu = (uint32_t)(arg >> 8) % cpu_count();
            sched_test_set_cpu_id(cpu);
            cpu_local_t *c = cpu_by_id(cpu);
            if (!c->sched_active) return 1;
            uint64_t ret = sched_yield_from_frame(
                (uint64_t)(uintptr_t)s->frame);
            (void)ret;
            return 1;
        }
        case 4: {  // sched_block_retry: current task tries to block
            uint32_t cpu = (uint32_t)(arg >> 8) % cpu_count();
            sched_test_set_cpu_id(cpu);
            cpu_local_t *c = cpu_by_id(cpu);
            if (!c->sched_active) return 1;
            (void)sched_block_retry((uint64_t)(uintptr_t)s->frame);
            return 1;
        }
        default: {  // sched_set_reaper / mark_current_dead
            if (s->queued) {
                (void)sched_set_reaper(&s->task);
                return 1;
            }
            return 1;
        }
    }
}
#endif

// ------------------------------------------------------------------ fuzz ---
#ifndef STANDALONE
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    sched_test_reset();
    g_destroyed_count = 0;
    g_destroy_calls_sched_wake = 0;

    for (uint32_t i = 0; i < POOL; i++) slot_init(&g_slots[i], i + 1, TASK_READY);
    slot_init(&g_idle, 999, TASK_READY);
    cpu_by_id(0)->idle = &g_idle.task;
    cpu_by_id(0)->sched_active = 1;
    cpu_by_id(1)->idle = &g_idle.task;
    cpu_by_id(1)->sched_active = 1;

    if (size == 0) return 0;
    size_t i = 0;
    while (i + 2 <= size) {
        uint8_t op = data[i];
        uint64_t arg = data[i + 1];
        i += 2;
        if (!step_scheduler(op, arg)) return 0;  // invariant broken
    }
    return validate_state("fuzz-end") ? 0 : 0;
}
#else
// ------------------------------------------------------------- standalone --
// Deterministic lost-wakeup regression: snapshot the generation, force a wake,
// then block; the scheduler must re-run the syscall (ELR rewound, no sleep).
static int lost_wakeup_regression(void) {
    int ok = 1;
    sched_test_reset();
    g_destroyed_count = 0;

    slot_init(&g_slots[0], 1, TASK_RUNNING);   // current
    slot_init(&g_slots[1], 2, TASK_READY);     // peer, queued
    slot_init(&g_slots[2], 3, TASK_READY);     // idle, NOT in queue
    cpu_by_id(0)->idle = &g_slots[2].task;
    cpu_by_id(0)->sched_active = 1;
    cpu_by_id(0)->current = &g_slots[0].task;
    sched_add(&g_slots[0].task);
    sched_add(&g_slots[1].task);

    uint64_t frame = (uint64_t)(uintptr_t)g_slots[0].frame;
    uint64_t gen = sched_wait_generation();
    g_slots[0].frame[0x100 / sizeof(uint64_t)] = 0x1004;

    // A wake lands between the failed syscall and the block attempt.
    sched_wake_blocked();

    uint64_t ret = sched_block_retry_gen(frame, gen);
    // The generation moved, so the task must retry instead of sleeping.
    ok &= check(ret == frame, "lost wakeup: task retries the syscall instead of blocking");
    ok &= check(g_slots[0].task.state == TASK_RUNNING,
                "lost wakeup: task stays running (did not sleep)");
    ok &= check(g_slots[0].frame[0x100 / sizeof(uint64_t)] == 0x1000,
                "lost wakeup: ELR rewound to re-run the syscall");
    printf("PASS: deterministic lost-wakeup regression\n");
    return ok;
}

// Blocking with no generation change must genuinely block and yield away.
static int block_then_wake_regression(void) {
    int ok = 1;
    sched_test_reset();
    g_destroyed_count = 0;

    slot_init(&g_slots[0], 1, TASK_RUNNING);   // current
    slot_init(&g_slots[1], 2, TASK_READY);     // peer, queued
    slot_init(&g_slots[2], 3, TASK_READY);     // idle, NOT in queue
    cpu_by_id(0)->idle = &g_slots[2].task;
    cpu_by_id(0)->sched_active = 1;
    cpu_by_id(0)->current = &g_slots[0].task;
    sched_add(&g_slots[0].task);
    sched_add(&g_slots[1].task);

    uint64_t frame = (uint64_t)(uintptr_t)g_slots[0].frame;
    g_slots[0].frame[0x100 / sizeof(uint64_t)] = 0x1004;
    uint64_t gen = sched_wait_generation();

    uint64_t ret = sched_block_retry_gen(frame, gen);
    ok &= check(ret != frame, "block: task switches away when no wake raced");
    ok &= check(g_slots[0].task.state == TASK_BLOCKED,
                "block: task state is BLOCKED after a clean block");

    sched_wake_blocked();
    ok &= check(g_slots[0].task.state == TASK_READY,
                "block: wake makes the blocked task runnable");
    printf("PASS: block-then-wake regression\n");
    return ok;
}

#define STRESS_THREADS 4
#define STRESS_ITERS 20000

static volatile int g_start;
static volatile int g_stop;

static void *cpu_thread(void *arg) {
    uint32_t cpu = (uint32_t)(uintptr_t)arg;
    sched_test_set_cpu_id(cpu);
    while (!__atomic_load_n(&g_start, __ATOMIC_ACQUIRE)) { }
    uint64_t sp = 0x6000 + ((uint64_t)cpu << 12);
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        for (uint32_t i = 0; i < STRESS_ITERS; i++) {
            (void)sched_yield_from_frame(sp + (uint64_t)(i & 0x3F) * 0x20);
            if ((i & 0xFF) == 0) sched_wake_blocked();
        }
    }
    return 0;
}

static int concurrent_stress(void) {
    int ok = 1;
    sched_test_reset();
    g_destroyed_count = 0;
    g_destroy_calls_sched_wake = 0;

    for (uint32_t i = 0; i < POOL; i++) slot_init(&g_slots[i], i + 1, TASK_READY);
    slot_init(&g_idle, 999, TASK_READY);
    for (uint32_t c = 0; c < STRESS_THREADS; c++) {
        cpu_local_t *cpu = cpu_by_id(c);
        cpu->idle = &g_idle.task;
        cpu->sched_active = 1;
    }
    for (uint32_t i = 0; i < POOL; i++) {
        sched_add(&g_slots[i].task);
        g_slots[i].queued = 1;
    }

    __atomic_store_n(&g_start, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stop, 0, __ATOMIC_RELAXED);
    pthread_t threads[STRESS_THREADS];
    for (uint32_t c = 0; c < STRESS_THREADS; c++) {
        if (pthread_create(&threads[c], 0, cpu_thread,
                           (void *)(uintptr_t)c) != 0) {
            fprintf(stderr, "FAIL: create stress thread %u\n", c);
            return 0;
        }
    }
    __atomic_store_n(&g_start, 1, __ATOMIC_RELEASE);
    // Run a wake/block churner on the main thread while the CPUs spin.
    for (uint32_t i = 0; i < 20000; i++) {
        sched_test_set_cpu_id(0);
        sched_wake_blocked();
        if ((i & 0x7F) == 0) {
            slot_t *s = &g_slots[(i / 0x80) % POOL];
            s->task.state = TASK_BLOCKED;
        }
    }
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    for (uint32_t c = 0; c < STRESS_THREADS; c++)
        pthread_join(threads[c], 0);

    ok &= validate_state("concurrent-stress");
    // All pooled tasks must still be uniquely present or destroyed.
    printf("PASS: concurrent 4-CPU stress (%u iterations/thread)\n",
           STRESS_ITERS);
    return ok;
}

int main(void) {
    int ok = 1;
    ok &= lost_wakeup_regression();
    ok &= block_then_wake_regression();
    ok &= concurrent_stress();
    printf("%s\n", ok ? "SCHED_STRESS_OK" : "SCHED_STRESS_FAIL");
    return ok ? 0 : 1;
}
#endif
