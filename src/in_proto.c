#pragma clang diagnostic ignored "-Wunused-parameter"
#include "protosw.h"
#include "socket.h"
#include "tcp.h"
#include "udp.h"
#include "task.h"
#include "net.h"

/* Forward declarations */
int proto_tcp_close(void *ctx);
int proto_udp_close(void *ctx);


/* Внешние функции, которые мы используем */
extern ipv4_t net_get_ip(void);
extern int net_send_udp(ipv4_t dst_ip, uint16_t src_port, uint16_t dst_port, const void *data, uint32_t len);
extern void tcp_tick(uint32_t);

/* ================= TCP ОБЕРТКИ ================= */

int proto_tcp_attach(void *ctx) { return tcp_alloc(); }
void proto_tcp_detach(void *ctx) { proto_tcp_close(ctx); }

int proto_tcp_bind(void *ctx, struct sockaddr *sa) {
    struct sockaddr_in *sin = (struct sockaddr_in *)sa;
    task_fd_t *f = (task_fd_t *)ctx;
    return tcp_set_local_port(f->tcp_idx, sin->sin_port) ? 0 : -1;
}

int proto_tcp_connect(void *ctx, struct sockaddr *sa) {
    struct sockaddr_in *sin = (struct sockaddr_in *)sa;
    task_fd_t *f = (task_fd_t *)ctx;
    ipv4_t my_ip = net_get_ip();
    uint8_t *a = (uint8_t *)&sin->sin_addr;
    uint8_t local_ip[4] = {my_ip.b[0], my_ip.b[1], my_ip.b[2], my_ip.b[3]};
    uint8_t remote_ip[4] = {a[0], a[1], a[2], a[3]};
    if (!tcp_connect_start(f->tcp_idx, local_ip,
                           (uint16_t)(40002 + f->tcp_idx),
                           remote_ip, sin->sin_port)) return -1;
    static uint32_t fake_tick = 0;
    for (int i = 0; i < 5000; i++) {
        tcp_tick(++fake_tick);
        int state = tcp_connection_state(f->tcp_idx);
        if (state == TCP_ESTABLISHED) return 0;
        if (state == TCP_CLOSED) return -1;
        for (volatile int k = 0; k < 100000; k++) {}
    }
    return -1;
}

int proto_tcp_listen(void *ctx, int backlog) { return 0; }

int proto_tcp_send(void *ctx, const void *data, int len, struct sockaddr *to) {
    task_fd_t *f = (task_fd_t *)ctx;
    return tcp_send_data(f->tcp_idx, data, (uint32_t)len);
}

int proto_tcp_recv(void *ctx, void *buf, int max_len, struct sockaddr *from,
                   uint64_t *ticket) {
    task_fd_t *f = (task_fd_t *)ctx;
    uint32_t copy_len = tcp_peek_data(f->tcp_idx, buf, (uint32_t)max_len,
                                      ticket);
    if (copy_len == 0) return 0;

    struct sockaddr_in *sin = (struct sockaddr_in *)from;
    uint8_t remote_ip[4];
    uint16_t remote_port;
    if (sin && tcp_remote_endpoint(f->tcp_idx, remote_ip, &remote_port)) {
        sin->sin_port = remote_port;
        uint8_t *a = (uint8_t *)&sin->sin_addr;
        a[0] = remote_ip[0]; a[1] = remote_ip[1];
        a[2] = remote_ip[2]; a[3] = remote_ip[3];
    }
    return (int)copy_len;
}

int proto_tcp_consume(void *ctx, uint32_t len, uint64_t ticket) {
    task_fd_t *f = (task_fd_t *)ctx;
    return tcp_consume_data(f->tcp_idx, ticket, len);
}

int proto_tcp_close(void *ctx) {
    task_fd_t *f = (task_fd_t *)ctx;
    tcp_free(f->tcp_idx);
    return 0;
}

void proto_tcp_input(void *pkt, int len) { tcp_handle_ipv4((const uint8_t *)pkt, len); }

/* ================= UDP ОБЕРТКИ ================= */

int proto_udp_attach(void *ctx) { return sock_alloc(0); }
void proto_udp_detach(void *ctx) { proto_udp_close(ctx); }

int proto_udp_bind(void *ctx, struct sockaddr *sa) {
    struct sockaddr_in *sin = (struct sockaddr_in *)sa;
    task_fd_t *f = (task_fd_t *)ctx;
    return sock_bind(f->sock_idx, sin->sin_port);
}

int proto_udp_connect(void *ctx, struct sockaddr *sa) { return 0; }
int proto_udp_listen(void *ctx, int backlog) { return 0; }

int proto_udp_send(void *ctx, const void *data, int len, struct sockaddr *to) {
    struct sockaddr_in *sin = (struct sockaddr_in *)to;
    task_fd_t *f = (task_fd_t *)ctx;
    uint16_t local_port;
    if (!sock_local_port(f->sock_idx, &local_port) || local_port == 0)
        return -1;
    
    ipv4_t dst_ip;
    uint8_t *a = (uint8_t *)&sin->sin_addr;
    dst_ip.b[0] = a[0]; dst_ip.b[1] = a[1]; dst_ip.b[2] = a[2]; dst_ip.b[3] = a[3];
    
    if (!net_send_udp(dst_ip, local_port, sin->sin_port, data,
                      (uint32_t)len)) return -1;
    return len;
}

int proto_udp_recv(void *ctx, void *buf, int max_len, struct sockaddr *from,
                   uint64_t *ticket) {
    task_fd_t *f = (task_fd_t *)ctx;
    uint8_t src_ip[4];
    uint16_t src_port;
    int copy_len = sock_peek_rx(f->sock_idx, buf, (uint32_t)max_len,
                                src_ip, &src_port, ticket);
    if (copy_len < 0) return -1;
    
    struct sockaddr_in *sin = (struct sockaddr_in *)from;
    if (sin && ticket && *ticket != 0) {
        sin->sin_port = src_port;
        uint8_t *a = (uint8_t *)&sin->sin_addr;
        a[0] = src_ip[0]; a[1] = src_ip[1];
        a[2] = src_ip[2]; a[3] = src_ip[3];
    }
    return copy_len;
}

int proto_udp_consume(void *ctx, uint32_t len, uint64_t ticket) {
    task_fd_t *f = (task_fd_t *)ctx;
    return sock_consume_rx(f->sock_idx, ticket, len);
}

int proto_udp_close(void *ctx) {
    task_fd_t *f = (task_fd_t *)ctx;
    sock_free(f->sock_idx);
    return 0;
}

void proto_udp_input(void *pkt, int len) { udp_handle_ipv4((const uint8_t *)pkt, len); }

/* ================= ТАБЛИЦА ================= */
static struct protosw inetsw[] = {
    {
        .pr_type = SOCK_STREAM, .pr_protocol = IPPROTO_TCP, .pr_flags = PR_CONNREQUIRED,
        .pr_attach = proto_tcp_attach, .pr_detach = proto_tcp_detach,
        .pr_bind = proto_tcp_bind, .pr_connect = proto_tcp_connect, .pr_listen = proto_tcp_listen,
        .pr_send = proto_tcp_send, .pr_recv = proto_tcp_recv, .pr_close = proto_tcp_close,
        .pr_consume = proto_tcp_consume,
        .pr_input = proto_tcp_input,
    },
    {
        .pr_type = SOCK_DGRAM, .pr_protocol = IPPROTO_UDP, .pr_flags = PR_ATOMIC | PR_ADDR,
        .pr_attach = proto_udp_attach, .pr_detach = proto_udp_detach,
        .pr_bind = proto_udp_bind, .pr_connect = proto_udp_connect, .pr_listen = proto_udp_listen,
        .pr_send = proto_udp_send, .pr_recv = proto_udp_recv, .pr_close = proto_udp_close,
        .pr_consume = proto_udp_consume,
        .pr_input = proto_udp_input,
    }
};

static struct domain inetdomain = {
    .dom_family = AF_INET, .dom_name = "internet", .dom_init = 0,
    .dom_protosw_count = sizeof(inetsw) / sizeof(struct protosw),
    .dom_protosw = inetsw, .dom_next = 0
};

void inetdomain_register(void) { domain_add(&inetdomain); }
