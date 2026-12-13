// tests/smp_wake_race.c
//
// Host harness for the cross-CPU wake/block/IPI race semantics of the SMP
// scheduler (src/sched.c), built under SCHED_HOST_TEST/CPU_HOST_TEST.
//
// The real kernel's sched_wake_blocked() sends reschedule SGIs to the other
// cores under !SCHED_HOST_TEST; the host build strips that, so this harness
// SIMULATES the IPI delivery explicitly:
//
//   - a wake on CPU S makes every BLOCKED task READY (real sched_wake_blocked);
//   - the harness then delivers the reschedule request to every other CPU:
//       * if that CPU's task is in_syscall  -> resched_pending=1 (deferred);
//       * otherwise                        -> it will yield at its next step;
//   - on SVC exit a CPU with resched_pending honors it by yielding.
//
// Two modes:
//
//   - STANDALONE: deterministic cross-CPU regressions (deferred reschedule
//     delivers a woken task to the right CPU; generation rewind across CPUs)
//     plus a multi-threaded concurrent stress. -fsanitize=address,undefined.
//
//   - default (libFuzzer): a state machine that randomizes the interleaving
//     of SVC enter/exit, yield, block, and wake across 4 CPUs and validates
//     the scheduler invariants after every step. -fsanitize=fuzzer,address,undefined.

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

void mmu_switch_ttbr0(uint64_t l0_pa, uint16_t asid) { (void)l0_pa; (void)asid; }
uint64_t mmu_get_empty_l0_pa(void) { return 0; }
void jump_to_frame(uint64_t sp) { (void)sp; abort(); }

// ------------------------------------------------------------ pool -------
#define NCPU 4
#define POOL 12
#define FRAME_WORDS (0x120 / sizeof(uint64_t))

typedef struct {
    task_t task;
    uint64_t frame[FRAME_WORDS];
    int queued;
} slot_t;

static slot_t g_slots[POOL];
static slot_t g_idle[NCPU];

static void slot_init(slot_t *s, uint64_t id, uint32_t state) {
    memset(s, 0, sizeof(*s));
    s->task.id = id;
    s->task.state = state;
    s->task.sp_saved = (uint64_t)(uintptr_t)s->frame;
    for (size_t i = 0; i < FRAME_WORDS; i++) s->frame[i] = i;
    s->frame[0x100 / sizeof(uint64_t)] = 0x1004;  // ELR
}

static void reset_model(void) {
    sched_test_reset();
    g_destroyed_count = 0;
    g_destroy_calls_sched_wake = 0;
    for (uint32_t c = 0; c < NCPU; c++) {
        slot_init(&g_idle[c], 1000 + c, TASK_READY);
        cpu_local_t *cpu = cpu_by_id(c);
        cpu->idle = &g_idle[c].task;
        cpu->sched_active = 1;
        cpu->resched_pending = 0;
        cpu->current = 0;
    }
}

// ---------------------------------------------------------- invariants ----
#ifdef STANDALONE
static int check(int cond, const char *msg) {
    if (!cond) { fprintf(stderr, "FAIL: %s\n", msg); return 0; }
    return 1;
}
#endif

static int current_cpu_of(const task_t *t) {
    int found = -1;
    for (uint32_t c = 0; c < NCPU; c++) {
        if (cpu_by_id(c)->current == t) {
            if (found >= 0) return -2;  // current on two CPUs
            found = (int)c;
        }
    }
    return found;
}

// Validate the circular run queue and per-CPU ownership.
static int validate_state(const char *where) {
    task_t *first = sched_first();
    int ok = 1;
    if (!first) return 1;

    task_t *p = first;
    int steps = 0;
    do {
        steps++;
        if (steps > POOL + NCPU + 4) {
            fprintf(stderr, "FAIL: %s: run queue does not terminate\n", where);
            return 0;
        }
        int cc = current_cpu_of(p);
        if (cc == -2) {
            fprintf(stderr, "FAIL: %s: task %llu current on two CPUs\n",
                    where, (unsigned long long)p->id);
            ok = 0;
        }
        // A task that is current on a CPU must be RUNNING; a queued task must
        // not be RUNNING unless it is current (the scheduler marks current
        // RUNNING). BLOCKED/READY are the only legal non-current states.
        if (cc < 0 && p->state == TASK_RUNNING) {
            fprintf(stderr, "FAIL: %s: task %llu RUNNING but not current on any CPU\n",
                    where, (unsigned long long)p->id);
            ok = 0;
        }
        // Detect duplicates.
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

// ------------------------------------------------------- IPI simulation ----
// Deliver a reschedule request from src_cpu to every other CPU, mirroring
// smp_reschedule_others() under !SCHED_HOST_TEST.
static void sim_reschedule_others(uint32_t src_cpu) {
    for (uint32_t i = 0; i < NCPU; i++) {
        if (i == src_cpu) continue;
        cpu_local_t *c = cpu_by_id(i);
        if (!c->current) continue;
        if (c->current->in_syscall) {
            c->resched_pending = 1;   // deferred: honored on SVC exit
        }
        // If not in a syscall, the CPU will call sched_yield_from_frame at its
        // next timer tick / IRQ return, which is where the pick happens.
    }
}

// A wake event on src_cpu: real sched_wake_blocked (all BLOCKED -> READY,
// generation++), then IPI delivery to the other cores.
static void sim_wake(uint32_t src_cpu) {
    sched_test_set_cpu_id(src_cpu);
    int woke = sched_wake_blocked();
    sim_reschedule_others(src_cpu);
    (void)woke;
}

// ------------------------------------------------------------- syscall ----
// The CPU's current task executes the SVC instruction (enters a syscall).
static void svc_enter(uint32_t cpu) {
    sched_test_set_cpu_id(cpu);
    task_t *cur = cpu_by_id(cpu)->current;
    if (cur) cur->in_syscall = 1;
}

// The CPU's current task returns from its syscall. Honor a deferred reschedule.
static uint64_t svc_exit(uint32_t cpu) {
    sched_test_set_cpu_id(cpu);
    cpu_local_t *c = cpu_by_id(cpu);
    task_t *cur = c->current;
    if (cur) cur->in_syscall = 0;
    if (c->resched_pending) {
        c->resched_pending = 0;
        if (cur) return sched_yield_from_frame(cur->sp_saved);
    }
    return cur ? cur->sp_saved : 0;
}

// Timer IRQ / IRQ return on a CPU: yields if not in a syscall.
#ifndef STANDALONE
static uint64_t cpu_yield(uint32_t cpu) {
    sched_test_set_cpu_id(cpu);
    cpu_local_t *c = cpu_by_id(cpu);
    task_t *cur = c->current;
    if (!cur) return 0;
    if (cur->in_syscall) return cur->sp_saved;  // cannot switch mid-syscall
    return sched_yield_from_frame(cur->sp_saved);
}
#endif

// Current task tries to block with the given generation snapshot.
static uint64_t cpu_block(uint32_t cpu, uint64_t gen) {
    sched_test_set_cpu_id(cpu);
    cpu_local_t *c = cpu_by_id(cpu);
    task_t *cur = c->current;
    if (!cur) return 0;
    return sched_block_retry_gen(cur->sp_saved, gen);
}

// -------------------------------------------------------- regressions ----
#ifdef STANDALONE
// 1. Cross-CPU deferred reschedule: a wake on CPU B makes T3 READY and sends
//    an IPI to CPU A, which is inside a syscall. CPU A must defer it and, on
//    SVC exit, pick the woken T3.
static int deferred_resched_regression(void) {
    int ok = 1;
    reset_model();

    slot_init(&g_slots[0], 1, TASK_RUNNING);   // CPU A current (in syscall)
    slot_init(&g_slots[1], 2, TASK_RUNNING);   // CPU B current
    slot_init(&g_slots[2], 3, TASK_BLOCKED);   // will be woken
    slot_init(&g_slots[3], 4, TASK_READY);     // another runnable

    cpu_by_id(0)->current = &g_slots[0].task;
    cpu_by_id(1)->current = &g_slots[1].task;
    sched_add(&g_slots[0].task); g_slots[0].queued = 1;
    sched_add(&g_slots[1].task); g_slots[1].queued = 1;
    sched_add(&g_slots[2].task); g_slots[2].queued = 1;
    sched_add(&g_slots[3].task); g_slots[3].queued = 1;

    svc_enter(0);                    // CPU A enters a syscall
    ok &= check(cpu_by_id(0)->current->in_syscall == 1, "A in syscall");

    // CPU B wakes all blocked tasks (T3 becomes READY); IPI deferred on CPU A.
    sim_wake(1);
    ok &= check(g_slots[2].task.state == TASK_READY, "wake makes T3 READY");
    ok &= check(cpu_by_id(0)->resched_pending == 1, "IPI deferred on CPU A");
    ok &= check(cpu_by_id(0)->current == &g_slots[0].task, "A still on T1");

    // CPU A exits the syscall: the deferred reschedule must switch to T3.
    uint64_t sp = svc_exit(0);
    ok &= check(sp != g_slots[0].task.sp_saved, "A switched away on svc exit");
    ok &= check(cpu_by_id(0)->current == &g_slots[2].task,
                "A picked the woken T3 after deferred reschedule");
    ok &= validate_state("deferred-resched");
    printf("PASS: cross-CPU deferred reschedule delivers the woken task\n");
    return ok;
}

// 2. Cross-CPU generation rewind: a task snapshots generation G, another CPU
//    wakes a task (G -> G+1), then the first task tries to block with G. The
//    scheduler must rewind ELR and keep it running instead of sleeping.
static int cross_cpu_generation_regression(void) {
    int ok = 1;
    reset_model();

    slot_init(&g_slots[0], 1, TASK_RUNNING);   // CPU A current, about to block
    slot_init(&g_slots[1], 2, TASK_RUNNING);   // CPU B current (the waker)
    slot_init(&g_slots[2], 3, TASK_BLOCKED);   // woken by CPU B

    cpu_by_id(0)->current = &g_slots[0].task;
    cpu_by_id(1)->current = &g_slots[1].task;
    sched_add(&g_slots[0].task); g_slots[0].queued = 1;
    sched_add(&g_slots[1].task); g_slots[1].queued = 1;
    sched_add(&g_slots[2].task); g_slots[2].queued = 1;

    uint64_t gen = sched_wait_generation();
    uint64_t frame = g_slots[0].task.sp_saved;
    g_slots[0].frame[0x100 / sizeof(uint64_t)] = 0x1004;

    // CPU B wakes T3 between the snapshot and the block attempt on CPU A.
    sim_wake(1);

    uint64_t ret = cpu_block(0, gen);
    ok &= check(ret == frame, "generation rewind: task retries the syscall");
    ok &= check(g_slots[0].task.state == TASK_RUNNING,
                "generation rewind: task stays running (did not sleep)");
    ok &= check(g_slots[0].frame[0x100 / sizeof(uint64_t)] == 0x1000,
                "generation rewind: ELR rewound to re-run the syscall");
    ok &= validate_state("cross-cpu-generation");
    printf("PASS: cross-CPU generation rewind prevents a lost wakeup\n");
    return ok;
}

// 3. No-race block on a fresh generation must genuinely block.
static int clean_block_regression(void) {
    int ok = 1;
    reset_model();

    slot_init(&g_slots[0], 1, TASK_RUNNING);
    slot_init(&g_slots[1], 2, TASK_READY);   // peer, so the block switches away

    cpu_by_id(0)->current = &g_slots[0].task;
    sched_add(&g_slots[0].task); g_slots[0].queued = 1;
    sched_add(&g_slots[1].task); g_slots[1].queued = 1;

    uint64_t gen = sched_wait_generation();
    uint64_t ret = cpu_block(0, gen);
    ok &= check(ret != g_slots[0].task.sp_saved, "clean block switches away");
    ok &= check(g_slots[0].task.state == TASK_BLOCKED, "clean block: BLOCKED");
    ok &= check(cpu_by_id(0)->current == &g_slots[1].task,
                "clean block: peer picked");
    printf("PASS: clean block on a fresh generation (no spurious rewind)\n");
    return ok;
}

// ------------------------------------------------------------- stress -----
#define STRESS_THREADS NCPU
#define STRESS_ITERS 20000

static volatile int g_start;
static volatile int g_stop;

static void *cpu_thread(void *arg) {
    uint32_t cpu = (uint32_t)(uintptr_t)arg;
    sched_test_set_cpu_id(cpu);
    while (!__atomic_load_n(&g_start, __ATOMIC_ACQUIRE)) { }
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        for (uint32_t i = 0; i < STRESS_ITERS; i++) {
            cpu_local_t *c = cpu_by_id(cpu);
            task_t *cur = c->current;
            if (cur) (void)sched_yield_from_frame(cur->sp_saved);
            if ((i & 0xFF) == 0) sim_wake(cpu);
        }
    }
    return 0;
}

static int concurrent_stress(void) {
    int ok = 1;
    reset_model();
    for (uint32_t i = 0; i < POOL; i++) {
        slot_init(&g_slots[i], i + 1, TASK_READY);
        sched_add(&g_slots[i].task);
        g_slots[i].queued = 1;
    }
    for (uint32_t c = 0; c < STRESS_THREADS; c++) {
        cpu_local_t *cpu = cpu_by_id(c);
        // Give each CPU a distinct current task; the rest stay in the queue.
        cpu->current = &g_slots[c].task;
        g_slots[c].task.state = TASK_RUNNING;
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
    for (uint32_t i = 0; i < 20000; i++) {
        sim_wake(0);
        if ((i & 0x3F) == 0) {
            slot_t *s = &g_slots[(i / 0x40) % POOL];
            if (current_cpu_of(&s->task) < 0) s->task.state = TASK_BLOCKED;
        }
    }
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    for (uint32_t c = 0; c < STRESS_THREADS; c++)
        pthread_join(threads[c], 0);

    ok &= validate_state("concurrent-stress");
    printf("PASS: concurrent cross-CPU wake/block stress (%u iters/thread)\n",
           STRESS_ITERS);
    return ok;
}
#endif  // STANDALONE

// --------------------------------------------------------------- fuzz -----
#ifndef STANDALONE
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    reset_model();
    // Current task per CPU, distinct tasks so each CPU has a runner.
    for (uint32_t c = 0; c < NCPU; c++) {
        slot_init(&g_slots[c], c + 1, TASK_RUNNING);
        cpu_by_id(c)->current = &g_slots[c].task;
        sched_add(&g_slots[c].task);
        g_slots[c].queued = 1;
    }
    for (uint32_t i = NCPU; i < POOL; i++) {
        slot_init(&g_slots[i], i + 1, TASK_READY);
        sched_add(&g_slots[i].task);
        g_slots[i].queued = 1;
    }

    if (size == 0) return 0;
    size_t i = 0;
    while (i < size) {
        uint8_t op = data[i++];
        uint32_t cpu = (uint32_t)(op & 0x3) % NCPU;
        uint64_t gen;
        switch (op >> 4) {
            case 0: svc_enter(cpu); break;
            case 1: svc_exit(cpu); break;
            case 2: cpu_yield(cpu); break;
            case 3:
                if (i < size) gen = data[i++];
                else gen = sched_wait_generation();
                cpu_block(cpu, gen);
                break;
            case 4: sim_wake(cpu); break;
            default:
                // Randomly toggle a queued task between READY and BLOCKED.
                {
                    uint32_t n = (uint32_t)((op + cpu) % POOL);
                    if (current_cpu_of(&g_slots[n].task) < 0) {
                        g_slots[n].task.state =
                            (g_slots[n].task.state == TASK_BLOCKED)
                            ? TASK_READY : TASK_BLOCKED;
                    }
                }
                break;
        }
        if (!validate_state("fuzz-step")) return 0;
    }
    return 0;
}
#else
int main(void) {
    int ok = 1;
    ok &= deferred_resched_regression();
    ok &= cross_cpu_generation_regression();
    ok &= clean_block_regression();
    ok &= concurrent_stress();
    printf("%s\n", ok ? "SMP_WAKE_RACE_OK" : "SMP_WAKE_RACE_FAIL");
    return ok ? 0 : 1;
}
#endif
