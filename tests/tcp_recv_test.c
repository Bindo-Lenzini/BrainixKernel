#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "tcp.h"

void uart_puts(const char *text) {
    (void)text;
}

void uart_putu(uint64_t value) {
    (void)value;
}

int net_send_tcp(const uint8_t src_ip[4], uint16_t src_port,
                 const uint8_t dst_ip[4], uint16_t dst_port,
                 uint32_t seq, uint32_t ack, uint8_t flags,
                 const void *payload, uint32_t payload_len) {
    (void)src_ip;
    (void)src_port;
    (void)dst_ip;
    (void)dst_port;
    (void)seq;
    (void)ack;
    (void)flags;
    (void)payload;
    (void)payload_len;
    return 1;
}

static int check(int condition, const char *description) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", description);
        return 0;
    }
    printf("PASS: %s\n", description);
    return 1;
}

static uint32_t make_tcp_packet(uint8_t *packet, const uint8_t src_ip[4],
                                const uint8_t dst_ip[4], uint16_t src_port,
                                uint16_t dst_port, uint32_t seq,
                                uint32_t ack, uint8_t flags,
                                const void *payload, uint32_t payload_len) {
    uint32_t total_len = 40 + payload_len;
    memset(packet, 0, total_len);
    packet[0] = 0x45;
    packet[2] = (uint8_t)(total_len >> 8);
    packet[3] = (uint8_t)total_len;
    for (int i = 0; i < 4; i++) {
        packet[12 + i] = src_ip[i];
        packet[16 + i] = dst_ip[i];
    }
    uint8_t *tcp = packet + 20;
    tcp[0] = (uint8_t)(src_port >> 8);
    tcp[1] = (uint8_t)src_port;
    tcp[2] = (uint8_t)(dst_port >> 8);
    tcp[3] = (uint8_t)dst_port;
    tcp[4] = (uint8_t)(seq >> 24);
    tcp[5] = (uint8_t)(seq >> 16);
    tcp[6] = (uint8_t)(seq >> 8);
    tcp[7] = (uint8_t)seq;
    tcp[8] = (uint8_t)(ack >> 24);
    tcp[9] = (uint8_t)(ack >> 16);
    tcp[10] = (uint8_t)(ack >> 8);
    tcp[11] = (uint8_t)ack;
    tcp[12] = 0x50;
    tcp[13] = flags;
    if (payload_len) memcpy(tcp + 20, payload, payload_len);
    return total_len;
}

int main(void) {
    int failures = 0;
    int idx = tcp_alloc();
    uint8_t output[8] = {0};
    uint8_t local_ip[4] = {10, 0, 0, 1};
    uint8_t remote_ip[4] = {10, 0, 0, 2};
    uint8_t packet[128];

    failures += !check(idx >= 0, "TCP connection allocation");
    if (idx < 0) return 1;

    failures += !check(tcp_connect_start(idx, local_ip, 1234, remote_ip,
                                         5678),
                       "TCP connection begins with a synchronized SYN");
    uint32_t packet_len = make_tcp_packet(packet, remote_ip, local_ip,
                                          5678, 1234, 2000, 0,
                                          TCP_SYN | TCP_ACK, 0, 0);
    failures += !check(tcp_handle_ipv4(packet, packet_len) &&
                       tcp_connection_state(idx) == TCP_ESTABLISHED,
                       "TCP handshake updates connection state");

    packet_len = make_tcp_packet(packet, remote_ip, local_ip, 5678, 1234,
                                 2001, 0, TCP_ACK, "hello", 5);
    failures &= check(tcp_handle_ipv4(packet, packet_len),
                      "TCP input queues established-stream data");
    uint64_t ticket = 0;
    uint32_t peeked = tcp_peek_data(idx, output, sizeof(output), &ticket);
    failures += !check(peeked == 5 && memcmp(output, "hello", 5) == 0 &&
                       tcp_rx_available(idx) == 5 && ticket != 0,
                       "peek copies queued data without consuming it");
    failures += !check(!tcp_consume_data(idx, ticket, 6) &&
                       tcp_rx_available(idx) == 5,
                       "consume rejects lengths beyond queued data");
    failures += !check(tcp_consume_data(idx, ticket, 2) &&
                       tcp_rx_available(idx) == 3,
                       "consume removes only the committed prefix");

    memset(output, 0, sizeof(output));
    uint32_t received = tcp_recv_data(idx, output, sizeof(output));
    failures += !check(received == 3 && memcmp(output, "llo", 3) == 0 &&
                       tcp_rx_available(idx) == 0,
                       "legacy receive remains peek plus consume");

    packet_len = make_tcp_packet(packet, remote_ip, local_ip, 5678, 1234,
                                 2006, 0, TCP_ACK, "old", 3);
    int stale_ticket_safe = tcp_handle_ipv4(packet, packet_len);
    uint64_t old_ticket = 0;
    stale_ticket_safe &= tcp_peek_data(idx, output, sizeof(output),
                                       &old_ticket) == 3;
    stale_ticket_safe &= tcp_consume_data(idx, old_ticket, 3);
    packet_len = make_tcp_packet(packet, remote_ip, local_ip, 5678, 1234,
                                 2009, 0, TCP_ACK, "new", 3);
    stale_ticket_safe &= tcp_handle_ipv4(packet, packet_len);
    stale_ticket_safe &= !tcp_consume_data(idx, old_ticket, 3);
    uint64_t new_ticket = 0;
    stale_ticket_safe &= tcp_peek_data(idx, output, sizeof(output),
                                       &new_ticket) == 3;
    stale_ticket_safe &= new_ticket != old_ticket &&
                         memcmp(output, "new", 3) == 0 &&
                         tcp_consume_data(idx, new_ticket, 3);
    failures += !check(stale_ticket_safe,
                       "stale TCP reader ticket cannot consume later stream bytes");

    tcp_free(idx);
    return failures != 0;
}
