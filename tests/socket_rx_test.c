#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "socket.h"

static int check(int condition, const char *description) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", description);
        return 0;
    }
    printf("PASS: %s\n", description);
    return 1;
}

int main(void) {
    int failures = 0;
    int idx = sock_alloc(9000);
    const uint8_t src_ip[4] = {192, 0, 2, 1};
    uint8_t received_ip[4] = {0};
    uint8_t output[8] = {0};
    uint16_t src_port = 0;
    uint64_t ticket = 0;

    failures += !check(idx >= 0, "UDP socket allocation");
    if (idx < 0) return 1;

    failures += !check(sock_push_rx_port(9000, src_ip, 1234,
                                         (const uint8_t *)"hello", 5),
                       "incoming datagram queued");
    failures += !check(sock_peek_rx(idx, output, sizeof(output), received_ip,
                                    &src_port, &ticket) == 5 &&
                       memcmp(output, "hello", 5) == 0 && ticket != 0 &&
                       src_port == 1234 &&
                       memcmp(received_ip, src_ip, sizeof(src_ip)) == 0 &&
                       sock_peek_rx(idx, output, sizeof(output), 0, 0,
                                    &ticket) == 5,
                       "peeking preserves datagram until commit");
    failures += !check(sock_peek_rx(idx, 0, sizeof(output), 0, 0,
                                    &ticket) == -1 &&
                       sock_peek_rx(idx, output, sizeof(output), 0, 0,
                                    &ticket) == 5,
                       "invalid destination does not dequeue datagram");
    failures += !check(sock_consume_rx(idx, ticket, 5) &&
                       sock_consume_rx(idx, ticket, 5) == 0,
                       "consume removes exactly one queued datagram");

    failures += !check(sock_push_rx_port(9000, src_ip, 1235, 0, 0) &&
                       sock_peek_rx(idx, 0, sizeof(output), 0, 0,
                                    &ticket) == 0 &&
                       ticket != 0 && sock_consume_rx(idx, ticket, 0),
                       "zero-length datagrams remain consumable");

    uint64_t old_ticket = 0;
    uint64_t new_ticket = 0;
    failures += !check(sock_push_rx_port(9000, src_ip, 1236,
                                         (const uint8_t *)"old", 3) &&
                       sock_peek_rx(idx, output, sizeof(output), 0, 0,
                                    &old_ticket) == 3 &&
                       sock_consume_rx(idx, old_ticket, 3) &&
                       sock_push_rx_port(9000, src_ip, 1237,
                                         (const uint8_t *)"new", 3) &&
                       !sock_consume_rx(idx, old_ticket, 3) &&
                       sock_peek_rx(idx, output, sizeof(output), 0, 0,
                                    &new_ticket) == 3 &&
                       new_ticket != old_ticket &&
                       memcmp(output, "new", 3) == 0 &&
                       sock_consume_rx(idx, new_ticket, 3),
                       "stale receiver ticket cannot consume a later datagram");

    sock_free(idx);
    return failures != 0;
}
