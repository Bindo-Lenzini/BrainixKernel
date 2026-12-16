// BrainixKernel — sched.h
#ifndef BRAINIX_SCHED_H
#define BRAINIX_SCHED_H

#include "task.h"

void sched_add(task_t *t);
int sched_remove(task_t *t);
int sched_set_reaper(task_t *t);
void sched_reparent_children(uint64_t parent_id);
void sched_mark_current_dead(uint64_t exit_code);
int sched_wait_child(uint64_t parent_id, int64_t child_id,
                     uint64_t *out_exit_code);
void sched_start(void);
int sched_init_idle_tasks(void);
uint64_t sched_wait_generation(void);
uint64_t sched_block_retry_gen(uint64_t sp, uint64_t generation);
uint64_t sched_yield_from_frame(uint64_t sp);
uint64_t sched_block_retry(uint64_t sp);
// Wake only TASK_BLOCKED tasks whose nanosleep deadline (monotonic ns) has
// elapsed. Does not bump the global wake generation (other blocked waiters
// stay asleep). Returns 1 if at least one task became READY.
int sched_wake_sleepers(uint64_t now_ns);
task_t *sched_current(void);
task_t *sched_first(void);
// Look up a task by id under the scheduler lock and run fn(task, ctx). Returns
// fn's value, or 0 when the task does not exist. fn must not take sched_lock.
int sched_with_task(uint64_t id, int (*fn)(task_t *, void *), void *ctx);
// Look up a task by id under the scheduler lock. Returns NULL if absent.
task_t *sched_find(uint64_t id);
void jump_to_frame(uint64_t sp) __attribute__((noreturn));

// Разбудить все TASK_BLOCKED → TASK_READY. Возвращает 1, если хотя бы одна
// задача стала READY (т.е. текущий CPU должен перепланировать), иначе 0.
int sched_wake_blocked(void);

#endif