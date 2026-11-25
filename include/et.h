#ifndef ET_H
#define ET_H

#include <stdint.h>
#include <stddef.h>

#define ETH_ALEN 6
#define ETH_HLEN 14

struct eth_hdr {
    uint8_t  dst_mac[ETH_ALEN];
    uint8_t  src_mac[ETH_ALEN];
    uint16_t ethertype;
} __attribute__((packed));

#define ETH_P_IP  0x0800
#define ETH_P_ARP 0x0806

void et_receive_packet(uint8_t *packet, size_t len);
void et_send_packet(uint8_t *dst_mac, uint16_t ethertype, uint8_t *payload, size_t payload_len);

#endif // ET_H
