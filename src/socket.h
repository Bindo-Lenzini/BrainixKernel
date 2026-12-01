// BrainixKernel — socket.h
// Примитивная абстракция UDP-сокета. Привязка к fd делается в syscall.c.

#ifndef BRAINIX_SOCKET_H
#define BRAINIX_SOCKET_H

#include <stdint.h>

#define SOCK_MAX        8
#define SOCK_RX_QUEUE   8
#define SOCK_BUF_SIZE   2048
#define SOCK_MAX_PACKET 1472   // безопасный UDP payload

int  sock_alloc(uint16_t local_port_be);
void sock_ref(int idx);
void sock_free(int idx);
int  sock_bind(int idx, uint16_t local_port_be);
int  sock_local_port(int idx, uint16_t *out_port_be);

// Положить входящий пакет в очередь. Возвращает 1 при успехе.
int  sock_push_rx_port(uint16_t local_port_be, const uint8_t *src_ip,
                       uint16_t src_port_be, const uint8_t *data,
                       uint16_t len);
int  sock_peek_rx(int idx, void *buf, uint32_t max_len, uint8_t *src_ip,
                  uint16_t *src_port_be, uint64_t *ticket);
int  sock_consume_rx(int idx, uint64_t ticket, uint32_t len);

#endif
