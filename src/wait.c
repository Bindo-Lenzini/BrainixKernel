#include "wait.h"
#include "task.h"
#include "sched.h"

wait_queue_t g_uart_wq;

void wq_init(wait_queue_t *q) {
    if (!q) return;
    q->n = 0;
    for (int i = 0; i < WQ_MAX; i++) q->tasks[i] = 0;
}

void wq_add(wait_queue_t *q, struct task *t) {
    if (!q || !t) return;
    for (int i = 0; i < q->n; i++) {
        if (q->tasks[i] == t) return;
    }
    if (q->n >= WQ_MAX) return;
    q->tasks[q->n++] = t;
    t->state = TASK_BLOCKED;
}

static void wake_one_locked(wait_queue_t *q, int i) {
    task_t *t = q->tasks[i];
    if (t && t->state == TASK_BLOCKED)
        t->state = TASK_READY;
    q->tasks[i] = q->tasks[q->n - 1];
    q->tasks[q->n - 1] = 0;
    q->n--;
}

void wq_wake_one(wait_queue_t *q) {
    if (!q || q->n <= 0) return;
    wake_one_locked(q, 0);
}

void wq_wake_all(wait_queue_t *q) {
    if (!q) return;
    while (q->n > 0)
        wake_one_locked(q, 0);
}

uint64_t sched_block_retry(uint64_t sp) {
    uint64_t *f = (uint64_t *)sp;
    /* ELR points past SVC; rewind so the syscall restarts after wake. */
    f[0x100 / 8] -= 4;
    task_t *cur = sched_current();
    if (cur) cur->state = TASK_BLOCKED;
    return sched_yield_from_frame(sp);
}
