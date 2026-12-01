// BrainixKernel — tcp.h
#ifndef BRAINIX_TCP_H
#define BRAINIX_TCP_H

#include <stdint.h>

#define TCP_MAX         4
#define TCP_RX_BUF_SIZE 8192

#define TCP_CLOSED      0
#define TCP_SYN_SENT    1
#define TCP_ESTABLISHED 2
#define TCP_FIN_WAIT    3
#define TCP_TIME_WAIT   4

#define TCP_FIN         0x01
#define TCP_SYN         0x02
#define TCP_RST         0x04
#define TCP_PSH         0x08
#define TCP_ACK         0x10

int  tcp_alloc(void);
void tcp_ref(int idx);
void tcp_free(int idx);
int  tcp_set_local_port(int idx, uint16_t port);
int  tcp_connect_start(int idx, const uint8_t local_ip[4],
                       uint16_t local_port, const uint8_t remote_ip[4],
                       uint16_t remote_port);
int  tcp_connection_state(int idx);
int  tcp_peer_closed(int idx);
uint32_t tcp_rx_available(int idx);
void tcp_discard_rx(int idx);
int  tcp_send_data(int idx, const void *buf, uint32_t len);
uint32_t tcp_peek_data(int idx, void *buf, uint32_t max,
                       uint64_t *ticket);
int  tcp_consume_data(int idx, uint64_t ticket, uint32_t len);
uint32_t tcp_recv_data(int idx, void *buf, uint32_t max);
int  tcp_remote_endpoint(int idx, uint8_t ip[4], uint16_t *port);
void tcp_close(int idx);

int  tcp_handle_ipv4(const uint8_t *iph, uint32_t ip_total_len);
void tcp_tick(uint32_t now_ticks);

#endif
