#include <stdint.h>
#include <stdio.h>
#include <setjmp.h>
#include <pthread.h>
#include "sched.h"
#include "mmu.h"
#include "cpu.h"

extern void sched_test_set_cpu_id(uint32_t cpu_id);

static jmp_buf scheduler_start;
static task_t *destroyed_tasks[8];
static unsigned int destroyed_task_count;
static int destroy_reenters_scheduler;
static volatile int exit_race_start;
static task_t *terminated_task;

static void *schedule_concurrently(void *argument) {
    uint32_t cpu_id = (uint32_t)(uintptr_t)argument;
    sched_test_set_cpu_id(cpu_id);
    for (uint32_t i = 0; i < 10000; i++) {
        (void)sched_yield_from_frame(0x6000 + ((uint64_t)cpu_id << 12));
    }
    return 0;
}

static void wait_for_exit_race_start(void) {
    while (!__atomic_load_n(&exit_race_start, __ATOMIC_ACQUIRE)) {
    }
}

static void *schedule_during_exit(void *argument) {
    (void)argument;
    sched_test_set_cpu_id(1);
    wait_for_exit_race_start();
    for (uint32_t i = 0; i < 10000; i++) {
        (void)sched_yield_from_frame(0x8000);
    }
    return 0;
}

static void *terminate_current_concurrently(void *argument) {
    (void)argument;
    sched_test_set_cpu_id(0);
    wait_for_exit_race_start();
    terminated_task = sched_current();
    sched_mark_current_dead(0xDEAD1234);
    (void)sched_yield_from_frame(0x9000);
    return 0;
}

void task_destroy(task_t *task) {
    if (destroy_reenters_scheduler) sched_wake_blocked();
    if (destroyed_task_count < sizeof(destroyed_tasks) / sizeof(destroyed_tasks[0]))
        destroyed_tasks[destroyed_task_count++] = task;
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
    longjmp(scheduler_start, 1);
}

static int task_is_scheduled(task_t *task) {
    task_t *first = sched_first();
    if (!first) return 0;

    task_t *current = first;
    do {
        if (current == task) return 1;
        current = current->next;
    } while (current != first);
    return 0;
}

static int check(int condition, const char *description) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", description);
        return 0;
    }
    printf("PASS: %s\n", description);
    return 1;
}

int main(void) {
    task_t init = {.id = 1, .state = TASK_READY};
    task_t parent = {.id = 2, .state = TASK_READY};
    task_t child = {.id = 3, .state = TASK_READY, .parent_id = 2};
    task_t outsider = {.id = 4, .state = TASK_READY};
    task_t dead = {.id = 5, .state = TASK_DEAD};
    task_t idle0 = {.id = 100, .state = TASK_READY, .sp_saved = 0x7000};
    task_t idle1 = {.id = 101, .state = TASK_READY, .sp_saved = 0x7100};
    int passed = 1;

    sched_test_set_cpu_id(0);
    cpu_by_id(0)->idle = &idle0;
    cpu_by_id(1)->idle = &idle1;
    cpu_by_id(1)->sched_active = 1;

    task_t service_roles = {
        .console_server = 1,
        .vfs_backend = 1,
        .to_window = 1,
    };
    task_clear_service_roles(&service_roles);
    passed &= check(!service_roles.console_server &&
                    !service_roles.vfs_backend && service_roles.to_window,
                    "exec/fork role reset clears service authority but preserves window output context");

    sched_add(&init);
    sched_add(&parent);
    sched_add(&child);

    passed &= check(!sched_set_reaper(&outsider),
                    "reaper registration rejects tasks outside the scheduler");
    passed &= check(!sched_set_reaper(&dead),
                    "reaper registration rejects dead tasks");
    passed &= check(sched_set_reaper(&init),
                    "live scheduled task can become the reaper");

    sched_reparent_children(parent.id);
    passed &= check(child.parent_id == init.id,
                    "orphan is adopted by the registered reaper");

    sched_reparent_children(init.id);
    passed &= check(child.parent_id == 0,
                    "orphan falls back to kernel ownership when reaper exits");

    child.parent_id = parent.id;
    sched_reparent_children(parent.id);
    passed &= check(child.parent_id == 0,
                    "orphan falls back to kernel ownership without a reaper");

    task_t orphan = {.id = 10, .state = TASK_DEAD, .switched_out = 1};
    task_t adopted = {.id = 11, .state = TASK_READY, .parent_id = 10};
    sched_add(&orphan);
    sched_add(&adopted);
    passed &= check(sched_set_reaper(&init),
                    "live task can be restored as the orphan reaper");

    if (setjmp(scheduler_start) == 0) sched_start();
    passed &= check(sched_current() == &init,
                    "scheduler starts with the first runnable task");

    (void)sched_yield_from_frame(0x1000);
    passed &= check(task_is_scheduled(&orphan) && destroyed_task_count == 0,
                    "dead orphan is retained outside syscall scheduling");

    destroy_reenters_scheduler = 1;
    task_t *syscall_prev = sched_current();
    syscall_prev->in_syscall = 1;
    (void)sched_yield_from_frame(0x2000);
    syscall_prev->in_syscall = 0;
    destroy_reenters_scheduler = 0;
    passed &= check(!task_is_scheduled(&orphan) &&
                    destroyed_task_count == 1 &&
                    destroyed_tasks[0] == &orphan,
                    "dead orphan is removed and destroyed at syscall scheduling");
    passed &= check(adopted.parent_id == init.id,
                    "dead orphan's child is adopted before teardown");
    passed &= check(sched_current() == &child &&
                    child.state == TASK_RUNNING,
                    "scheduler switches to a runnable task after orphan teardown");

    uint64_t blocked_frame[0x120 / sizeof(uint64_t)] = {0};
    blocked_frame[0] = 3;
    blocked_frame[0x100 / sizeof(uint64_t)] = 0x1004;
    uint64_t blocked_sp = (uint64_t)blocked_frame;
    uint64_t next_sp = sched_block_retry(blocked_sp);
    passed &= check(next_sp != blocked_sp &&
                    blocked_frame[0x100 / sizeof(uint64_t)] == 0x1000 &&
                    blocked_frame[0] == 3 &&
                    child.state == TASK_BLOCKED &&
                    sched_current() != &child,
                    "blocking syscall saves a retry frame and switches tasks");

    sched_wake_blocked();
    passed &= check(child.state == TASK_READY,
                    "event wake makes blocked syscall task runnable");

    task_t *current = sched_current();
    for (task_t *task = sched_first(); task; ) {
        task->state = task == current ? TASK_RUNNING : TASK_BLOCKED;
        task = task->next;
        if (task == sched_first()) break;
    }
    uint64_t idle_frame[0x120 / sizeof(uint64_t)] = {0};
    idle_frame[0x100 / sizeof(uint64_t)] = 0x2004;
    uint64_t idle_sp = (uint64_t)idle_frame;
    uint64_t idle_ret = sched_block_retry(idle_sp);
    passed &= check(idle_ret == idle0.sp_saved &&
                    idle_frame[0x100 / sizeof(uint64_t)] == 0x2000 &&
                    current->state == TASK_BLOCKED &&
                    sched_current() == &idle0,
                    "blocking with no peer switches to the per-CPU idle task");
    sched_wake_blocked();
    passed &= check(current->state == TASK_READY,
                    "scheduler lock is released after an idle fallback yield");

    parent.sp_saved = 0x3030;
    sched_test_set_cpu_id(1);
    uint64_t cpu1_sp = sched_yield_from_frame(0x3000);
    task_t *cpu1_current = sched_current();
    passed &= check(cpu1_current && cpu1_current != current &&
                    cpu1_current->state == TASK_RUNNING,
                    "global scheduler assigns a distinct task to another CPU");

    sched_test_set_cpu_id(0);
    uint64_t cpu0_sp = sched_yield_from_frame(0x4000);
    task_t *cpu0_current = sched_current();
    passed &= check(cpu0_current && cpu0_current != cpu1_current &&
                    cpu0_current->state == TASK_RUNNING &&
                    cpu1_current->state == TASK_RUNNING &&
                    cpu0_sp != 0 && cpu1_sp != 0,
                    "concurrent CPU scheduling never selects an already-running task");

    task_t *first_task = sched_first();
    task_t *task = first_task;
    do {
        task->state = task == cpu0_current ? TASK_READY :
                      task == cpu1_current ? TASK_RUNNING : TASK_BLOCKED;
        task = task->next;
    } while (task != first_task);
    sched_test_set_cpu_id(1);
    uint64_t wake_race_sp = sched_yield_from_frame(0x5000);
    passed &= check(sched_current() == cpu1_current &&
                    cpu0_current->state == TASK_READY &&
                    wake_race_sp == 0x5000,
                    "scheduler excludes another CPU's task during blocked-wake interleaving");
    cpu0_current->state = TASK_RUNNING;

    task_t waiting_child = {
        .id = 20,
        .state = TASK_READY,
        .parent_id = init.id,
    };
    sched_add(&waiting_child);
    uint64_t child_exit_code = 0;
    passed &= check(sched_wait_child(init.id, 20, &child_exit_code) == 0,
                    "wait reports a live child as pending");
    waiting_child.state = TASK_DEAD;
    waiting_child.switched_out = 1;
    waiting_child.exit_code = 77;
    destroy_reenters_scheduler = 1;
    int wait_result = sched_wait_child(init.id, 20, &child_exit_code);
    destroy_reenters_scheduler = 0;
    passed &= check(wait_result == 1 && child_exit_code == 77 &&
                    !task_is_scheduled(&waiting_child),
                    "wait removes a dead child and destroys it outside the scheduler lock");

    task_t peeked_child = {
        .id = 21,
        .state = TASK_DEAD,
        .switched_out = 1,
        .parent_id = init.id,
        .exit_code = 5,
        .exit_signal = 15,
    };
    sched_add(&peeked_child);
    uint64_t peek_code = 0;
    int peek_signal = 0;
    uint64_t peek_id = 0;
    uint32_t peek_uid = 0;
    passed &= check(sched_peek_child_status(init.id, -1, &peek_code,
                                            &peek_signal, &peek_id,
                                            &peek_uid) == 1 &&
                    peek_code == 5 && peek_signal == 15 && peek_id == 21 &&
                    task_is_scheduled(&peeked_child),
                    "waitid(WNOWAIT) reports a dead child without reaping it");
    passed &= check(sched_wait_child_status(init.id, 21, &peek_code,
                                            &peek_signal, &peek_id,
                                            &peek_uid) == 1 &&
                    peek_code == 5 && peek_signal == 15 &&
                    !task_is_scheduled(&peeked_child),
                    "wait reaps a peeked child on the next call");

    uint64_t generation_before = sched_wait_generation();
    sched_bump_wake_generation();
    passed &= check(sched_wait_generation() != generation_before,
                    "sched_bump_wake_generation advances the wake generation");

    pthread_t cpu_threads[2];
    if (pthread_create(&cpu_threads[0], 0, schedule_concurrently,
                       (void *)(uintptr_t)0) != 0) {
        fprintf(stderr, "FAIL: create concurrent scheduler test threads\n");
        return 1;
    }
    if (pthread_create(&cpu_threads[1], 0, schedule_concurrently,
                       (void *)(uintptr_t)1) != 0) {
        pthread_join(cpu_threads[0], 0);
        fprintf(stderr, "FAIL: create concurrent scheduler test threads\n");
        return 1;
    }
    pthread_join(cpu_threads[0], 0);
    pthread_join(cpu_threads[1], 0);

    sched_test_set_cpu_id(0);
    task_t *concurrent_cpu0 = sched_current();
    sched_test_set_cpu_id(1);
    task_t *concurrent_cpu1 = sched_current();
    passed &= check(concurrent_cpu0 && concurrent_cpu1 &&
                    concurrent_cpu0 != concurrent_cpu1 &&
                    concurrent_cpu0->state == TASK_RUNNING &&
                    concurrent_cpu1->state == TASK_RUNNING,
                    "simultaneous scheduler execution preserves per-CPU task ownership");

    __atomic_store_n(&exit_race_start, 0, __ATOMIC_RELAXED);
    pthread_t scheduling_cpu;
    pthread_t exiting_cpu;
    if (pthread_create(&scheduling_cpu, 0, schedule_during_exit, 0) != 0) {
        fprintf(stderr, "FAIL: create scheduler/exit race threads\n");
        return 1;
    }
    if (pthread_create(&exiting_cpu, 0, terminate_current_concurrently, 0) != 0) {
        __atomic_store_n(&exit_race_start, 1, __ATOMIC_RELEASE);
        pthread_join(scheduling_cpu, 0);
        fprintf(stderr, "FAIL: create scheduler/exit race threads\n");
        return 1;
    }
    __atomic_store_n(&exit_race_start, 1, __ATOMIC_RELEASE);
    pthread_join(scheduling_cpu, 0);
    pthread_join(exiting_cpu, 0);

    sched_test_set_cpu_id(1);
    task_t *after_exit_cpu1 = sched_current();
    passed &= check(terminated_task && terminated_task->state == TASK_DEAD &&
                    terminated_task->exit_code == 0xDEAD1234 &&
                    after_exit_cpu1 && after_exit_cpu1 != terminated_task &&
                    after_exit_cpu1->state == TASK_RUNNING,
                    "concurrent task exit cannot expose the dying task to another CPU");

    return passed ? 0 : 1;
}
