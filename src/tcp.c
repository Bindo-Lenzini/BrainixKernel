// BrainixKernel — tcp.c

#include <stdint.h>
#include "tcp.h"
#include "spinlock.h"

typedef struct {
    int      used;
    uint16_t refs;
    int      state;
    uint8_t  local_ip[4];
    uint16_t local_port;
    uint8_t  remote_ip[4];
    uint16_t remote_port;
    uint32_t seq;
    uint32_t ack;
    uint32_t syn_seq;
    uint32_t retransmit_at;
    int      retransmit_cnt;
    uint8_t  rx_buf[TCP_RX_BUF_SIZE];
    uint32_t rx_len;
    uint64_t rx_generation;
    uint64_t incarnation;
    int      tx_busy;
    int      peer_closed;
} tcp_conn_t;

typedef struct {
    uint8_t src_ip[4];
    uint16_t src_port;
    uint8_t dst_ip[4];
    uint16_t dst_port;
    uint32_t seq;
    uint32_t ack;
    uint8_t flags;
    const void *payload;
    uint32_t payload_len;
} tcp_tx_t;

extern void uart_puts(const char *s);
extern int net_send_tcp(const uint8_t src_ip[4], uint16_t src_port,
                        const uint8_t dst_ip[4], uint16_t dst_port,
                        uint32_t seq, uint32_t ack, uint8_t flags,
                        const void *payload, uint32_t payload_len);

static tcp_conn_t g_conns[TCP_MAX];
static spinlock_t g_tcp_lock = SPINLOCK_INIT;
static uint32_t g_isn = 100000;
static uint32_t g_now = 0;
static uint64_t g_next_rx_generation = 1;
static uint64_t g_next_incarnation = 1;

static uint64_t next_rx_generation(void) {
    uint64_t generation = g_next_rx_generation++;
    if (g_next_rx_generation == 0) g_next_rx_generation = 1;
    return generation;
}

static tcp_conn_t *tcp_get_unlocked(int idx) {
    if (idx < 0 || idx >= TCP_MAX || !g_conns[idx].used) return 0;
    return &g_conns[idx];
}

static void tcp_prepare_tx(const tcp_conn_t *c, uint32_t seq, uint32_t ack,
                           uint8_t flags, const void *payload,
                           uint32_t payload_len, tcp_tx_t *tx) {
    for (int i = 0; i < 4; i++) {
        tx->src_ip[i] = c->local_ip[i];
        tx->dst_ip[i] = c->remote_ip[i];
    }
    tx->src_port = c->local_port;
    tx->dst_port = c->remote_port;
    tx->seq = seq;
    tx->ack = ack;
    tx->flags = flags;
    tx->payload = payload;
    tx->payload_len = payload_len;
}

static int tcp_emit(const tcp_tx_t *tx) {
    return net_send_tcp(tx->src_ip, tx->src_port, tx->dst_ip, tx->dst_port,
                        tx->seq, tx->ack, tx->flags, tx->payload,
                        tx->payload_len);
}

static int tcp_consume_data_unlocked(tcp_conn_t *c, uint32_t len) {
    if (!c || len > c->rx_len) return 0;
    uint32_t remaining = c->rx_len - len;
    for (uint32_t i = 0; i < remaining; i++)
        c->rx_buf[i] = c->rx_buf[i + len];
    c->rx_len = remaining;
    if (len != 0) c->rx_generation = next_rx_generation();
    return 1;
}

int tcp_alloc(void) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    for (int i = 0; i < TCP_MAX; i++) {
        if (!g_conns[i].used) {
            tcp_conn_t *c = &g_conns[i];
            for (uint32_t k = 0; k < sizeof(*c); k++)
                ((uint8_t *)c)[k] = 0;
            c->used = 1;
            c->refs = 1;
            c->state = TCP_CLOSED;
            c->rx_generation = next_rx_generation();
            c->incarnation = g_next_incarnation++;
            if (g_next_incarnation == 0) g_next_incarnation = 1;
            spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
            return i;
        }
    }
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    return -1;
}

void tcp_ref(int idx) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    if (c && c->refs != UINT16_MAX) c->refs++;
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
}

void tcp_free(int idx) {
    tcp_tx_t tx;
    int send_fin = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    if (c && c->refs != 0 && --c->refs == 0) {
        if (c->state == TCP_ESTABLISHED) {
            tcp_prepare_tx(c, c->seq, c->ack, TCP_FIN | TCP_ACK, 0, 0,
                           &tx);
            c->seq++;
            c->state = TCP_FIN_WAIT;
            send_fin = 1;
        }
        c->used = 0;
    }
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    if (send_fin) tcp_emit(&tx);
}

int tcp_set_local_port(int idx, uint16_t port) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    if (c) c->local_port = port;
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    return c != 0;
}

int tcp_connect_start(int idx, const uint8_t local_ip[4],
                      uint16_t local_port, const uint8_t remote_ip[4],
                      uint16_t remote_port) {
    if (!local_ip || !remote_ip) return 0;
    tcp_tx_t tx;
    uint64_t incarnation;
    uint32_t syn_seq;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    if (!c || c->state != TCP_CLOSED) {
        spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
        return 0;
    }
    for (int i = 0; i < 4; i++) {
        c->local_ip[i] = local_ip[i];
        c->remote_ip[i] = remote_ip[i];
    }
    c->local_port = local_port;
    c->remote_port = remote_port;
    c->syn_seq = g_isn;
    g_isn += 64000;
    c->seq = c->syn_seq;
    c->ack = 0;
    c->state = TCP_SYN_SENT;
    c->retransmit_at = g_now + 60;
    c->retransmit_cnt = 0;
    incarnation = c->incarnation;
    syn_seq = c->syn_seq;
    tcp_prepare_tx(c, c->seq, 0, TCP_SYN, 0, 0, &tx);
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);

    if (tcp_emit(&tx)) return 1;
    irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    c = tcp_get_unlocked(idx);
    if (c && c->incarnation == incarnation &&
        c->state == TCP_SYN_SENT && c->syn_seq == syn_seq) {
        c->state = TCP_CLOSED;
        c->retransmit_at = 0;
    }
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    return 0;
}

int tcp_connection_state(int idx) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    int state = c ? c->state : -1;
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    return state;
}

int tcp_peer_closed(int idx) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    int closed = c ? c->peer_closed : 0;
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    return closed;
}

uint32_t tcp_rx_available(int idx) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    uint32_t available = c ? c->rx_len : 0;
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    return available;
}

void tcp_discard_rx(int idx) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    if (c && c->rx_len != 0) {
        c->rx_len = 0;
        c->rx_generation = next_rx_generation();
    }
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
}

int tcp_send_data(int idx, const void *buf, uint32_t len) {
    if (len != 0 && !buf) return 0;
    tcp_tx_t tx;
    uint64_t incarnation;
    uint32_t seq;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    if (!c || c->state != TCP_ESTABLISHED || len == 0 || c->tx_busy) {
        spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
        return 0;
    }
    if (len > 1400) len = 1400;
    seq = c->seq;
    incarnation = c->incarnation;
    c->tx_busy = 1;
    tcp_prepare_tx(c, seq, c->ack, TCP_PSH | TCP_ACK, buf, len, &tx);
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);

    int result = tcp_emit(&tx);
    irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    c = tcp_get_unlocked(idx);
    if (c && c->incarnation == incarnation) {
        if (result) c->seq = seq + len;
        c->tx_busy = 0;
    }
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    return result ? (int)len : 0;
}

uint32_t tcp_peek_data(int idx, void *buf, uint32_t max, uint64_t *ticket) {
    if (!ticket) return 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    if (!c || c->rx_len == 0 || max == 0) {
        *ticket = 0;
        spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
        return 0;
    }
    uint32_t len = c->rx_len < max ? c->rx_len : max;
    if (!buf) {
        *ticket = 0;
        spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
        return 0;
    }
    for (uint32_t i = 0; i < len; i++) ((uint8_t *)buf)[i] = c->rx_buf[i];
    *ticket = c->rx_generation;
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    return len;
}

int tcp_consume_data(int idx, uint64_t ticket, uint32_t len) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    int result = c && ticket != 0 && c->rx_generation == ticket
        ? tcp_consume_data_unlocked(c, len) : 0;
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    return result;
}

uint32_t tcp_recv_data(int idx, void *buf, uint32_t max) {
    if (!buf && max != 0) return 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    if (!c || c->rx_len == 0 || max == 0) {
        spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
        return 0;
    }
    uint32_t len = c->rx_len < max ? c->rx_len : max;
    for (uint32_t i = 0; i < len; i++) ((uint8_t *)buf)[i] = c->rx_buf[i];
    tcp_consume_data_unlocked(c, len);
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    return len;
}

int tcp_remote_endpoint(int idx, uint8_t ip[4], uint16_t *port) {
    if (!ip || !port) return 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    if (c) {
        for (int i = 0; i < 4; i++) ip[i] = c->remote_ip[i];
        *port = c->remote_port;
    }
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    return c != 0;
}

void tcp_close(int idx) {
    tcp_tx_t tx;
    int send_fin = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = tcp_get_unlocked(idx);
    if (c && c->state == TCP_ESTABLISHED) {
        tcp_prepare_tx(c, c->seq, c->ack, TCP_FIN | TCP_ACK, 0, 0, &tx);
        c->seq++;
        c->state = TCP_FIN_WAIT;
        send_fin = 1;
    }
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    if (send_fin) tcp_emit(&tx);
}

int tcp_handle_ipv4(const uint8_t *iph, uint32_t ip_total_len) {
    if (!iph || ip_total_len < 20) return 0;

    uint32_t ihl = (iph[0] & 0x0F) * 4;
    if (ihl < 20 || ihl + 20 > ip_total_len) return 0;

    const uint8_t *tcph = iph + ihl;
    uint16_t src_port = ((uint16_t)tcph[0] << 8) | tcph[1];
    uint32_t seq = ((uint32_t)tcph[4] << 24) | ((uint32_t)tcph[5] << 16) |
                   ((uint32_t)tcph[6] << 8) | (uint32_t)tcph[7];
    uint32_t ack = ((uint32_t)tcph[8] << 24) | ((uint32_t)tcph[9] << 16) |
                   ((uint32_t)tcph[10] << 8) | (uint32_t)tcph[11];
    uint8_t data_off = (tcph[12] >> 4) * 4;
    if (data_off < 20 || ihl + data_off > ip_total_len) return 0;

    uint8_t flags = tcph[13];
    uint32_t payload_len = ip_total_len > ihl + data_off
        ? ip_total_len - ihl - data_off : 0;
    const uint8_t *payload = tcph + data_off;
    const uint8_t *remote_ip = iph + 12;

    tcp_tx_t reply;
    int send_reply = 0;
    int established = 0;
    int handled = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    for (int i = 0; i < TCP_MAX; i++) {
        tcp_conn_t *c = &g_conns[i];
        if (!c->used || c->remote_port != src_port ||
            c->remote_ip[0] != remote_ip[0] ||
            c->remote_ip[1] != remote_ip[1] ||
            c->remote_ip[2] != remote_ip[2] ||
            c->remote_ip[3] != remote_ip[3]) continue;

        if (c->state == TCP_SYN_SENT) {
            if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
                c->ack = seq + 1;
                c->seq = c->syn_seq + 1;
                c->retransmit_at = 0;
                c->state = TCP_ESTABLISHED;
                tcp_prepare_tx(c, c->seq, c->ack, TCP_ACK, 0, 0, &reply);
                send_reply = 1;
                established = 1;
            } else if (flags & TCP_RST) {
                c->state = TCP_CLOSED;
            }
            handled = 1;
            break;
        }

        if (c->state == TCP_ESTABLISHED) {
            if (payload_len > 0 && seq == c->ack) {
                uint32_t space = TCP_RX_BUF_SIZE - c->rx_len;
                uint32_t copy_len = payload_len < space ? payload_len : space;
                for (uint32_t k = 0; k < copy_len; k++)
                    c->rx_buf[c->rx_len + k] = payload[k];
                c->rx_len += copy_len;
                c->ack += payload_len;
                send_reply = 1;
            } else if (payload_len > 0) {
                send_reply = 1;
            }

            if (flags & TCP_FIN) {
                c->ack += 1;
                c->peer_closed = 1;
                send_reply = 1;
            }
            if (flags & TCP_RST) {
                c->state = TCP_CLOSED;
                c->peer_closed = 1;
            }
            if (send_reply)
                tcp_prepare_tx(c, c->seq, c->ack, TCP_ACK, 0, 0, &reply);
            handled = 1;
            break;
        }

        if (c->state == TCP_FIN_WAIT) {
            if ((flags & TCP_ACK) && ack == c->seq)
                c->state = TCP_CLOSED;
            handled = 1;
            break;
        }
    }

    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    if (send_reply) tcp_emit(&reply);
    if (established) uart_puts("[tcp] ESTABLISHED\n");
    return handled;
}

void tcp_tick(uint32_t now_ticks) {
    tcp_tx_t retries[TCP_MAX];
    int retry_count = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_tcp_lock);
    g_now = now_ticks;
    for (int i = 0; i < TCP_MAX; i++) {
        tcp_conn_t *c = &g_conns[i];
        if (!c->used) continue;

        if (c->state == TCP_SYN_SENT && c->retransmit_at != 0 &&
            now_ticks >= c->retransmit_at) {
            if (c->retransmit_cnt >= 5) {
                c->state = TCP_CLOSED;
                continue;
            }
            c->retransmit_cnt++;
            c->retransmit_at = now_ticks + 60 * (1 << c->retransmit_cnt);
            tcp_prepare_tx(c, c->syn_seq, 0, TCP_SYN, 0, 0,
                           &retries[retry_count++]);
        }
    }
    spinlock_unlock_irqrestore(&g_tcp_lock, irq_state);
    for (int i = 0; i < retry_count; i++) tcp_emit(&retries[i]);
}
