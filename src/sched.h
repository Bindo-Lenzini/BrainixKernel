// BrainixKernel — sched.h
#ifndef BRAINIX_SCHED_H
#define BRAINIX_SCHED_H

#include "task.h"

void sched_add(task_t *t);
int sched_remove(task_t *t);
int sched_set_reaper(task_t *t);
void sched_reparent_children(uint64_t parent_id);
void sched_mark_current_dead(uint64_t exit_code);
// Kill a task by id from kernel context (e.g. the SMMU fault path). Marks the
// whole task dead, reports it to the supervisor and wakes the scheduler; a
// task running on another CPU retires at its next exception boundary. Returns
// 1 if the task existed and was killed, 0 otherwise.
int sched_kill_task(uint64_t id, uint64_t exit_code);
// Exit only the calling thread (SYS_exit from a non-leader, or the group
// leader parking itself until the last thread exits). The group is reported to
// the parent once, when mm->live reaches zero.
void sched_thread_exit(uint64_t exit_code);
// exit_group(2): mark the other live tasks of the group dead and drop their
// live references. Returns how many tasks were killed.
int sched_exit_group_threads(uint64_t tgid, uint64_t self_id,
                             uint64_t exit_code);
// Futex wait registration and targeted wake (see docs/threads-futex-audit.md).
void sched_futex_wait_begin(uint64_t mm_key, uint64_t addr, uint32_t bits,
                            uint64_t deadline_ns);
int sched_futex_wake(uint64_t mm_key, uint64_t addr, int count, uint32_t bits);
int sched_wait_child(uint64_t parent_id, int64_t child_id,
                     uint64_t *out_exit_code);
// Like sched_wait_child(), but also reports how the child died and its id.
// `out_exit_signal` is the terminating signal (0 for a normal exit),
// `out_child_id` the reaped task id and `out_uid` its effective uid. Any out
// pointer may be NULL. Returns 1 when a child was reaped, 0 when a matching
// child exists but is still alive, and -1 when there is no such child.
int sched_wait_child_status(uint64_t parent_id, int64_t child_id,
                            uint64_t *out_exit_code, int *out_exit_signal,
                            uint64_t *out_child_id, uint32_t *out_uid);
// wait4(-pgid)/waitid(P_PGID): any child whose process group is `pgid`.
int sched_wait_child_status_pgid(uint64_t parent_id, uint64_t pgid,
                                 uint64_t *out_exit_code,
                                 int *out_exit_signal,
                                 uint64_t *out_child_id, uint32_t *out_uid);
// Same, but leaves the dead child reapable (waitid() with WNOWAIT).
int sched_peek_child_status(uint64_t parent_id, int64_t child_id,
                            uint64_t *out_exit_code, int *out_exit_signal,
                            uint64_t *out_child_id, uint32_t *out_uid);
int sched_peek_child_status_pgid(uint64_t parent_id, uint64_t pgid,
                                 uint64_t *out_exit_code,
                                 int *out_exit_signal,
                                 uint64_t *out_child_id, uint32_t *out_uid);
// vfork: set by a successful exec (or by the child's death) and observed by
// the suspended parent. The parent blocks inside clone() itself, so the
// completion hands it the child id and makes it runnable again.
void sched_vfork_complete(task_t *child);
int sched_vfork_done(uint64_t child_id);
// Process groups: update every task of `tgid` (0 leaves a field unchanged),
// test whether a group exists in a session, and read one task's ids.
void sched_set_group_ids(uint64_t tgid, uint64_t pgid, uint64_t sid);
int sched_group_exists(uint64_t pgid, uint64_t sid);
int sched_task_group_info(uint64_t id, uint64_t *out_pgid, uint64_t *out_sid,
                          uint64_t *out_tgid, uint64_t *out_parent_id,
                          int *out_did_exec);
// Run fn(task, ctx) for every process-group leader with `pgid` (0 = all
// tasks). fn must not take sched_lock; returning 1 stops the walk.
int sched_with_task_group(uint64_t pgid, int (*fn)(task_t *, void *),
                          void *ctx);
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

// Bounded, lock-safe task snapshot for telemetry (System Monitor). Copies the
// fields the UI needs for every scheduled task (threads included) and returns
// the number copied (at most `max`). The snapshot is taken under the scheduler
// lock, so the pointers are never dereferenced after the lock is released.
#define SCHED_SNAPSHOT_MAX 64
#define SCHED_SNAP_THREAD  (1u << 0)
#define SCHED_SNAP_EL0     (1u << 1)
#define SCHED_SNAP_SERVICE (1u << 2)
#define SCHED_SNAP_DRIVER  (1u << 3)
#define SCHED_SNAP_WINDOW  (1u << 4)
#define SCHED_SNAP_CONSOLE (1u << 5)
#define SCHED_SNAP_VFS     (1u << 6)

typedef struct {
    uint64_t id;
    uint64_t tgid;
    uint64_t parent_id;
    uint64_t start_ms;
    uint64_t ttbr0_pa;
    uint64_t cspace_id;      // opaque CSpace identifier (telemetry matching)
    uint32_t state;
    uint32_t flags;
    char     name[TASK_NAME_MAX];
} sched_snapshot_t;

int sched_snapshot(sched_snapshot_t *out, int max);
// Look up a task by id under the scheduler lock and run fn(task, ctx). Returns
// fn's value, or 0 when the task does not exist. fn must not take sched_lock.
int sched_with_task(uint64_t id, int (*fn)(task_t *, void *), void *ctx);
// Look up a task by id under the scheduler lock. Returns NULL if absent.
task_t *sched_find(uint64_t id);
void jump_to_frame(uint64_t sp) __attribute__((noreturn));

// Разбудить все TASK_BLOCKED → TASK_READY. Возвращает 1, если хотя бы одна
// задача стала READY (т.е. текущий CPU должен перепланировать), иначе 0.
int sched_wake_blocked(void);
// Bump the wake generation without making any blocked task runnable. A syscall
// that decides to block after the event it waits for has already happened
// (e.g. wait4 after a child exit) still observes the change and retries
// instead of sleeping through it.
void sched_bump_wake_generation(void);

#endif