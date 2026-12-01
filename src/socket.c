// BrainixKernel — socket.c

#include <stdint.h>
#include "socket.h"
#include "spinlock.h"

typedef struct {
    uint8_t  src_ip[4];
    uint16_t src_port;
    uint16_t len;
    uint8_t  data[SOCK_BUF_SIZE];
} sock_pkt_t;

typedef struct {
    int      used;
    uint16_t refs;
    uint16_t local_port;
    sock_pkt_t rx[SOCK_RX_QUEUE];
    int      rx_head;
    int      rx_tail;
    uint64_t rx_generation;
} socket_t;

static socket_t g_socks[SOCK_MAX];
static spinlock_t g_sock_lock = SPINLOCK_INIT;
static uint64_t g_next_rx_generation = 1;

static uint64_t next_rx_generation(void) {
    uint64_t generation = g_next_rx_generation++;
    if (g_next_rx_generation == 0) g_next_rx_generation = 1;
    return generation;
}

int sock_alloc(uint16_t local_port_be) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_sock_lock);
    for (int i = 0; i < SOCK_MAX; i++) {
        if (!g_socks[i].used) {
            socket_t *socket = &g_socks[i];
            socket->used = 1;
            socket->refs = 1;
            socket->local_port = local_port_be;
            socket->rx_head = 0;
            socket->rx_tail = 0;
            socket->rx_generation = next_rx_generation();
            spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
            return i;
        }
    }
    spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
    return -1;
}

void sock_ref(int idx) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_sock_lock);
    if (idx >= 0 && idx < SOCK_MAX && g_socks[idx].used &&
        g_socks[idx].refs != UINT16_MAX)
        g_socks[idx].refs++;
    spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
}

void sock_free(int idx) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_sock_lock);
    if (idx >= 0 && idx < SOCK_MAX && g_socks[idx].used &&
        g_socks[idx].refs != 0 && --g_socks[idx].refs == 0)
        g_socks[idx].used = 0;
    spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
}

int sock_bind(int idx, uint16_t local_port_be) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_sock_lock);
    int result = 0;
    if (idx < 0 || idx >= SOCK_MAX || !g_socks[idx].used) result = -1;
    else g_socks[idx].local_port = local_port_be;
    spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
    return result;
}

int sock_local_port(int idx, uint16_t *out_port_be) {
    if (!out_port_be) return 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_sock_lock);
    int result = 0;
    if (idx >= 0 && idx < SOCK_MAX && g_socks[idx].used) {
        *out_port_be = g_socks[idx].local_port;
        result = 1;
    }
    spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
    return result;
}

int sock_push_rx_port(uint16_t local_port_be, const uint8_t *src_ip,
                     uint16_t src_port_be, const uint8_t *data,
                     uint16_t len) {
    if (!src_ip || (!data && len != 0)) return 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_sock_lock);
    int result = 0;
    for (int i = 0; i < SOCK_MAX; i++) {
        socket_t *socket = &g_socks[i];
        if (!socket->used || socket->local_port != local_port_be) continue;
        int next = (socket->rx_tail + 1) % SOCK_RX_QUEUE;
        if (next == socket->rx_head) break;

        sock_pkt_t *packet = &socket->rx[socket->rx_tail];
        for (int j = 0; j < 4; j++) packet->src_ip[j] = src_ip[j];
        packet->src_port = src_port_be;
        packet->len = len > SOCK_BUF_SIZE ? SOCK_BUF_SIZE : len;
        for (uint16_t j = 0; j < packet->len; j++) packet->data[j] = data[j];
        socket->rx_tail = next;
        result = 1;
        break;
    }
    spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
    return result;
}

int sock_peek_rx(int idx, void *buf, uint32_t max_len, uint8_t *src_ip,
                 uint16_t *src_port_be, uint64_t *ticket) {
    if (!ticket) return -1;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_sock_lock);
    if (idx < 0 || idx >= SOCK_MAX || !g_socks[idx].used) {
        spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
        return -1;
    }
    socket_t *socket = &g_socks[idx];
    if (socket->rx_head == socket->rx_tail) {
        *ticket = 0;
        spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
        return 0;
    }

    sock_pkt_t *packet = &socket->rx[socket->rx_head];
    uint32_t copy_len = packet->len < max_len ? packet->len : max_len;
    if (copy_len != 0 && !buf) {
        spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
        return -1;
    }
    for (uint32_t i = 0; i < copy_len; i++)
        ((uint8_t *)buf)[i] = packet->data[i];
    if (src_ip)
        for (int i = 0; i < 4; i++) src_ip[i] = packet->src_ip[i];
    if (src_port_be) *src_port_be = packet->src_port;
    *ticket = socket->rx_generation;
    spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
    return (int)copy_len;
}

int sock_consume_rx(int idx, uint64_t ticket, uint32_t len) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_sock_lock);
    if (idx < 0 || idx >= SOCK_MAX || !g_socks[idx].used) {
        spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
        return 0;
    }
    socket_t *socket = &g_socks[idx];
    if (socket->rx_head == socket->rx_tail ||
        socket->rx_generation != ticket ||
        len > socket->rx[socket->rx_head].len) {
        spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
        return 0;
    }
    socket->rx_head = (socket->rx_head + 1) % SOCK_RX_QUEUE;
    socket->rx_generation = next_rx_generation();
    spinlock_unlock_irqrestore(&g_sock_lock, irq_state);
    return 1;
}
