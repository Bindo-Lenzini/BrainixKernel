// BrainixKernel — pipe.c

#include <stdint.h>
#include "pipe.h"
#include "spinlock.h"

typedef struct {
    int      used;
    uint8_t  buf[PIPE_BUF_SIZE];
    uint32_t head;      // индекс чтения
    uint32_t tail;      // индекс записи
    int      readers;
    int      writers;
    uint64_t read_generation;
} pipe_t;

static pipe_t g_pipes[PIPE_MAX];
static spinlock_t g_pipe_lock = SPINLOCK_INIT;
static uint64_t g_next_read_generation = 1;

static uint64_t next_read_generation(void) {
    uint64_t generation = g_next_read_generation++;
    if (g_next_read_generation == 0) g_next_read_generation = 1;
    return generation;
}

static uint32_t pipe_available(const pipe_t *pipe) {
    return (pipe->tail + PIPE_BUF_SIZE - pipe->head) % PIPE_BUF_SIZE;
}

static int pipe_peek_unlocked(int idx, void *buf, uint32_t max,
                              uint64_t *ticket) {
    if (idx < 0 || idx >= PIPE_MAX) return -1;
    pipe_t *p = &g_pipes[idx];
    if (!p->used) return -1;

    uint32_t avail = pipe_available(p);
    if (avail == 0) {
        if (p->writers == 0) return 0;
        return -1;
    }

    uint32_t n = (max < avail) ? max : avail;
    if (n == 0) return 0;
    if (!buf) return -1;
    uint8_t *dst = (uint8_t *)buf;
    for (uint32_t i = 0; i < n; i++)
        dst[i] = p->buf[(p->head + i) % PIPE_BUF_SIZE];
    if (ticket) *ticket = p->read_generation;
    return (int)n;
}

static int pipe_consume_unlocked(int idx, uint32_t len) {
    if (idx < 0 || idx >= PIPE_MAX) return 0;
    pipe_t *p = &g_pipes[idx];
    if (!p->used) return 0;

    uint32_t avail = pipe_available(p);
    if (len > avail) return 0;
    p->head = (p->head + len) % PIPE_BUF_SIZE;
    if (len != 0) p->read_generation = next_read_generation();
    return 1;
}

int pipe_alloc(void) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_pipe_lock);
    for (int i = 0; i < PIPE_MAX; i++) {
        if (!g_pipes[i].used) {
            g_pipes[i].used    = 1;
            g_pipes[i].head    = 0;
            g_pipes[i].tail    = 0;
            g_pipes[i].readers = 0;
            g_pipes[i].writers = 0;
            g_pipes[i].read_generation = next_read_generation();
            spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
            return i;
        }
    }
    spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
    return -1;
}

void pipe_abort(int idx) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_pipe_lock);
    if (idx >= 0 && idx < PIPE_MAX &&
        g_pipes[idx].readers == 0 && g_pipes[idx].writers == 0)
        g_pipes[idx].used = 0;
    spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
}

void pipe_ref_read(int idx) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_pipe_lock);
    if (idx >= 0 && idx < PIPE_MAX && g_pipes[idx].used &&
        g_pipes[idx].readers < 0x7fffffff)
        g_pipes[idx].readers++;
    spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
}

void pipe_ref_write(int idx) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_pipe_lock);
    if (idx >= 0 && idx < PIPE_MAX && g_pipes[idx].used &&
        g_pipes[idx].writers < 0x7fffffff)
        g_pipes[idx].writers++;
    spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
}

// Закрытие концов вызывается через sys_close.
// Их реализует pipe_close_read / pipe_close_write — чтобы декрементить
// и освобождать pipe.
void pipe_close_read(int idx) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_pipe_lock);
    if (idx >= 0 && idx < PIPE_MAX) {
        if (g_pipes[idx].readers > 0) g_pipes[idx].readers--;
        if (g_pipes[idx].readers == 0 && g_pipes[idx].writers == 0)
            g_pipes[idx].used = 0;
    }
    spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
}

void pipe_close_write(int idx) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_pipe_lock);
    if (idx >= 0 && idx < PIPE_MAX) {
        if (g_pipes[idx].writers > 0) g_pipes[idx].writers--;
        if (g_pipes[idx].readers == 0 && g_pipes[idx].writers == 0)
            g_pipes[idx].used = 0;
    }
    spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
}

int pipe_peek(int idx, void *buf, uint32_t max) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_pipe_lock);
    int result = pipe_peek_unlocked(idx, buf, max, 0);
    spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
    return result;
}

int pipe_poll(int idx, int *readable, int *writable, int *eof) {
    if (readable) *readable = 0;
    if (writable) *writable = 0;
    if (eof) *eof = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_pipe_lock);
    int live = idx >= 0 && idx < PIPE_MAX && g_pipes[idx].used;
    if (live) {
        pipe_t *p = &g_pipes[idx];
        uint32_t used = pipe_available(p);
        if (readable) *readable = used != 0;
        if (eof) *eof = used == 0 && p->writers == 0;
        if (writable) *writable = p->readers != 0 && used < PIPE_BUF_SIZE;
    }
    spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
    return live;
}

int pipe_consume(int idx, uint32_t len) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_pipe_lock);
    int result = pipe_consume_unlocked(idx, len);
    spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
    return result;
}

int pipe_peek_ticket(int idx, void *buf, uint32_t max, uint64_t *ticket) {
    if (!ticket) return -1;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_pipe_lock);
    int result = pipe_peek_unlocked(idx, buf, max, ticket);
    spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
    return result;
}

int pipe_consume_ticket(int idx, uint64_t ticket, uint32_t len) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_pipe_lock);
    int result = 0;
    if (idx >= 0 && idx < PIPE_MAX &&
        g_pipes[idx].read_generation == ticket)
        result = pipe_consume_unlocked(idx, len);
    spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
    return result;
}

int pipe_read(int idx, void *buf, uint32_t max) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_pipe_lock);
    int n = pipe_peek_unlocked(idx, buf, max, 0);
    if (n > 0 && !pipe_consume_unlocked(idx, (uint32_t)n)) n = -1;
    spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
    return n;
}

int pipe_write(int idx, const void *buf, uint32_t len) {
    if (idx < 0 || idx >= PIPE_MAX || (len != 0 && !buf)) return -1;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_pipe_lock);
    pipe_t *p = &g_pipes[idx];
    if (!p->used || p->readers == 0) {
        spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
        return -1;
    }

    uint32_t space = PIPE_BUF_SIZE - 1 -
                     ((p->tail + PIPE_BUF_SIZE - p->head) % PIPE_BUF_SIZE);
    if (space == 0) {
        spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
        return -1;
    }

    uint32_t n = (len < space) ? len : space;
    const uint8_t *src = (const uint8_t *)buf;
    for (uint32_t i = 0; i < n; i++) {
        p->buf[p->tail] = src[i];
        p->tail = (p->tail + 1) % PIPE_BUF_SIZE;
    }
    spinlock_unlock_irqrestore(&g_pipe_lock, irq_state);
    return (int)n;
}
