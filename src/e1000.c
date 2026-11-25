#include "e1000.h"
#include "et.h"
// #include "pci.h"      
// #include "mm.h"       
#include <string.h>

static volatile uint32_t *e1000_mmio = NULL;
static struct e1000_rx_desc *rx_descs[E1000_NUM_RX_DESC];
static uint8_t *rx_buffers[E1000_NUM_RX_DESC];
static uint16_t rx_cur = 0;

static inline void e1000_write_reg(uint32_t reg, uint32_t val) {
    e1000_mmio[reg / 4] = val;
}

static inline uint32_t e1000_read_reg(uint32_t reg) {
    return e1000_mmio[reg / 4];
}

int e1000_init(uint8_t *mac_address_out) {
    // 1. Поиск PCI устройства (Vendor: 0x8086, Device: 0x100E)
    // pci_find_device(...)
    
    // 2. Маппинг BAR0 в виртуальную память ядра
    // e1000_mmio = (uint32_t*)mmio_map(bar0_phys_addr, bar0_size);
    
    // 3. Включение Bus Master (бит 2 в Command Register PCI)
    // pci_enable_bus_mastering(...);

    // 4. Инициализация RX Ring 
    for (int i = 0; i < E1000_NUM_RX_DESC; i++) {
        // rx_buffers[i] = mm_alloc_phys_pages(1); 
        // rx_descs[i]->addr = (uint64_t)virt_to_phys(rx_buffers[i]);
        // rx_descs[i]->status = 0;
    }

    // Отдаем адрес кольца карте
    // e1000_write_reg(E1000_REG_RDBAL, (uint32_t)virt_to_phys(rx_descs));
    // e1000_write_reg(E1000_REG_RDLEN, E1000_NUM_RX_DESC * sizeof(struct e1000_rx_desc));
    // e1000_write_reg(E1000_REG_RDH, 0);
    // e1000_write_reg(E1000_REG_RDT, E1000_NUM_RX_DESC - 1);

    // 5. Включаем прием (RCTL) и передачу (TCTL)
    // e1000_write_reg(E1000_REG_RCTL, 0x04008002); 
    
    return 0; 
}

void e1000_poll_rx(void) {
    while (1) {
        struct e1000_rx_desc *desc = rx_descs[rx_cur];

        if ((desc->status & 0x01) == 0) {
            break; 
        }

        et_receive_packet(rx_buffers[rx_cur], desc->length);

        desc->status = 0;
        e1000_write_reg(E1000_REG_RDT, rx_cur);
        rx_cur = (rx_cur + 1) % E1000_NUM_RX_DESC;
    }
}
