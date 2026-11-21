// BrainixKernel — wait queues. Sleep until a specific event, not a global wake.
#ifndef BRAINIX_WAIT_H
#define BRAINIX_WAIT_H

#include <stdint.h>

#define WQ_MAX 16

struct task;

typedef struct wait_queue {
    struct task *tasks[WQ_MAX];
    int n;
} wait_queue_t;

void wq_init(wait_queue_t *q);
void wq_add(wait_queue_t *q, struct task *t);
void wq_wake_one(wait_queue_t *q);
void wq_wake_all(wait_queue_t *q);

extern wait_queue_t g_uart_wq;

// Rewind ELR to the SVC instruction, mark the task blocked, switch.
uint64_t sched_block_retry(uint64_t sp);

#endif
