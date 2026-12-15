// BrainixKernel — virtio_net.c
//
// Kernel side of the EL0 virtio-net driver (netd). The kernel no longer drives
// the device: it probes PCI at boot to find the virtio-net BAR and its virtio
// region offsets, mints a CAP_TYPE_MMIO over the BAR for the netd task, fills a
// write-once netd_ctrl_t, and maps it into netd's address space. The kernel net
// stack's vnet_send/vnet_recv/vnet_ready now operate on the netd frame channel
// (netd_ring_t) that netd allocates and registers with SYS_NET_RING_REGISTER;
// the kernel reaches it through PA_TO_KVA (all physical RAM is mapped in the
// high half, inner-shareable coherent with the user mapping).

#include <stdint.h>
#include "virtio_net.h"
#include "virtio.h"
#include "pci.h"
#include "mmu.h"
#include "spinlock.h"
#include <netd_proto.h>

extern void uart_puts(const char *s);
extern void uart_puthex(uint64_t v);
extern void uart_putu(uint64_t v);

static inline void dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static void cache_invalidate(void *addr, uint64_t len) {
    uint64_t a = (uint64_t)addr & ~63ull;
    uint64_t end = ((uint64_t)addr + len + 63) & ~63ull;
    while (a < end) { __asm__ volatile("dc ivac, %0" :: "r"(a)); a += 64; }
    dsb_sy();
}
static void cache_clean(void *addr, uint64_t len) {
    uint64_t a = (uint64_t)addr & ~63ull;
    uint64_t end = ((uint64_t)addr + len + 63) & ~63ull;
    while (a < end) { __asm__ volatile("dc cvac, %0" :: "r"(a)); a += 64; }
    dsb_sy();
}

// ---------------------------------------------------------------------------
// Frame channel (registered by netd). Guarded by a spinlock so the net stack
// never races a netd death/restart that changes the ring.
// ---------------------------------------------------------------------------
static spinlock_t g_ring_lock = SPINLOCK_INIT;
static netd_ring_t *g_ring;              // KVA of the registered ring, or 0
static uint8_t      g_mac[VNET_MAC_LEN]; // MAC netd read from the device

void vnet_ring_register(uint64_t ring_pa, const uint8_t mac[6]) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    g_ring = ring_pa ? (netd_ring_t *)PA_TO_KVA(ring_pa) : 0;
    if (mac) for (int i = 0; i < VNET_MAC_LEN; i++) g_mac[i] = mac[i];
    spinlock_unlock_irqrestore(&g_ring_lock, st);
}

void vnet_ring_clear(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    g_ring = 0;
    spinlock_unlock_irqrestore(&g_ring_lock, st);
}

int vnet_ready(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    netd_ring_t *r = g_ring;
    int ready = r && r->state == 1 && r->magic == NETD_RING_MAGIC;
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return ready;
}

int vnet_crash_test(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    netd_ring_t *r = g_ring;
    if (!r) { spinlock_unlock_irqrestore(&g_ring_lock, st); return 0; }
    r->crash_req = 1;
    cache_clean((void *)&r->crash_req, 4);
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return 1;
}

void vnet_get_mac(uint8_t *out) {
    if (!out) return;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    for (int i = 0; i < VNET_MAC_LEN; i++) out[i] = g_mac[i];
    spinlock_unlock_irqrestore(&g_ring_lock, st);
}

int vnet_send(const void *frame, uint32_t len) {
    if (!frame || len == 0 || len > VNET_MAX_FRAME) return 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    netd_ring_t *r = g_ring;
    if (!r || r->state != 1) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return 0;
    }
    uint32_t head = r->tx_head;
    uint32_t tail = r->tx_tail;
    if (head - tail >= NETD_RING_ENTRIES) {
        r->tx_drop++;
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return 0;   // ring full: drop the frame
    }
    netd_frame_t *slot = (netd_frame_t *)&r->tx_data[head % NETD_RING_ENTRIES];
    const uint8_t *src = (const uint8_t *)frame;
    slot->len = (uint16_t)len;
    for (uint32_t i = 0; i < len; i++) slot->data[i] = src[i];
    cache_clean(slot, sizeof(netd_frame_t));
    // Publish the frame before advancing the index.
    r->tx_head = head + 1;
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return 1;
}

int vnet_recv(void *frame, uint32_t max, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!frame || max == 0) return 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    netd_ring_t *r = g_ring;
    if (!r || r->state != 1) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return 0;
    }
    uint32_t tail = r->rx_tail;
    uint32_t head = r->rx_head;
    if (tail == head) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return 0;
    }
    uint32_t slot = tail % NETD_RING_ENTRIES;
    netd_frame_t *f = (netd_frame_t *)&r->rx_data[slot];
    cache_invalidate(f, sizeof(netd_frame_t));
    uint32_t len = f->len;
    // Always consume the slot (advance rx_tail) so a dropped/oversized frame
    // never leaks a ring entry; the producer (netd) only reuses a slot after
    // the kernel advances past it.
    r->rx_tail = tail + 1;
    if (len == 0 || len > max) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return 0;
    }
    const uint8_t *src = f->data;
    uint8_t *dst = (uint8_t *)frame;
    for (uint32_t i = 0; i < len; i++) dst[i] = src[i];
    if (out_len) *out_len = len;
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return 1;
}

// ---------------------------------------------------------------------------
// PCI probe (kernel side, used once at boot to hand the device to netd).
// Finds the virtio-net device, assigns BAR4 if needed, enables the device,
// parses the virtio capabilities, and fills the write-once g_netd_ctrl that
// netd reads through SYS_NET_CTRL_GET. Returns 1 on success.
// ---------------------------------------------------------------------------
int vnet_pci_probe(uint64_t ecam_base) {
    netd_ctrl_t *ctrl = &g_netd_ctrl;
    int b, d, f;
    if (!pci_find_device(ecam_base, 0x1AF4, 0x1041, &b, &d, &f)) {
        uart_puts("  [net] virtio-net-pci (0x1041) not found\n");
        return 0;
    }
    uart_puts("  [net] found virtio-net-pci bus=");
    uart_putu((uint64_t)b);
    uart_puts(" dev=");
    uart_putu((uint64_t)d);
    uart_puts(" fn=");
    uart_putu((uint64_t)f);
    uart_puts("\n");

    uint32_t bar4 = pci_cfg_read32(ecam_base, b, d, f, 0x10 + 4 * 4);
    if ((bar4 & ~0xFull) == 0) {
        pci_assign_bar64(ecam_base, b, d, f, 4, 0x10500000ull);
        dsb_sy();
    }

    // Enable memory + bus master.
    uint16_t cmd = pci_cfg_read16(ecam_base, b, d, f, 0x04);
    cmd |= 0x2 | 0x4;
    pci_cfg_write16(ecam_base, b, d, f, 0x04, cmd);

    uint64_t bar_pa = pci_bar_base(ecam_base, b, d, f, 4);
    ctrl->bar_pa = bar_pa;
    ctrl->bar_size = 0x4000;   // QEMU virtio-net-pci BAR is 16 KiB
    ctrl->common_off = 0;
    ctrl->notify_off = 0;
    ctrl->device_off = 0;
    ctrl->isr_off = 0;
    ctrl->notify_mult = 0;
    // The region offsets are BAR-relative and may legitimately be 0 (QEMU puts
    // the common config at BAR offset 0), so track presence separately.
    int have_common = 0, have_notify = 0, have_device = 0;

    // Parse the virtio caps to get the region offsets within the BAR.
    uint8_t cap_ptr = pci_cfg_read8(ecam_base, b, d, f, 0x34) & 0xFC;
    while (cap_ptr != 0) {
        uint8_t cap_id = pci_cfg_read8(ecam_base, b, d, f, cap_ptr);
        if (cap_id == 0x09) {
            uint8_t cfg_type = pci_cfg_read8(ecam_base, b, d, f, cap_ptr + 3);
            uint8_t bar_idx  = pci_cfg_read8(ecam_base, b, d, f, cap_ptr + 4);
            uint32_t offset  = pci_cfg_read32(ecam_base, b, d, f, cap_ptr + 8);
            if (bar_idx <= 5) {
                if (cfg_type == 1) { ctrl->common_off = offset; have_common = 1; }
                if (cfg_type == 2) {
                    ctrl->notify_off = offset;
                    ctrl->notify_mult = pci_cfg_read32(ecam_base, b, d, f,
                                                       cap_ptr + 16);
                    have_notify = 1;
                }
                if (cfg_type == 3) ctrl->isr_off = offset;
                if (cfg_type == 4) { ctrl->device_off = offset; have_device = 1; }
            }
        }
        cap_ptr = pci_cfg_read8(ecam_base, b, d, f, cap_ptr + 1) & 0xFC;
    }

    ctrl->magic = NETD_CTRL_MAGIC;
    uart_puts("  [net] BAR pa=");
    uart_puthex(bar_pa);
    uart_puts(" common=");
    uart_putu(ctrl->common_off);
    uart_puts(" notify=");
    uart_putu(ctrl->notify_off);
    uart_puts("\n");
    return (have_common && have_notify && have_device);
}
