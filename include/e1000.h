#ifndef E1000_H
#define E1000_H

#include <stdint.h>

#define E1000_REG_CTRL   0x00000
#define E1000_REG_STATUS 0x00008
#define E1000_REG_RCTL   0x00100
#define E1000_REG_TCTL   0x00400

#define E1000_NUM_RX_DESC 128
#define E1000_NUM_TX_DESC 128

struct e1000_rx_desc {
    uint64_t addr;
    uint16_t length;
    uint16_t csum;
    uint8_t  status;
    uint8_t  errors;
    uint16_t special;
} __attribute__((packed));

int e1000_init(uint8_t *mac_address_out);
void e1000_send_packet(uint8_t *data, uint16_t len);
void e1000_poll_rx(void);

#endif // E1000_H
