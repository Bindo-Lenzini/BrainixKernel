// BrainixKernel — virtio_net.h
#ifndef BRAINIX_VIRTIO_NET_H
#define BRAINIX_VIRTIO_NET_H

#include <stdint.h>
#include <netd_proto.h>

#define VNET_MAC_LEN       6
#define VNET_MAX_FRAME     1514
#define VNET_RX_BUFS       64      // было 32, теперь == queue_size
#define VNET_MAX_QUEUES    3       // RX, TX, control
#define VNET_RX_HDR_SIZE   12
#define VNET_RX_BUF_SIZE   2048

static inline uint16_t vnet_used_pending(uint16_t last, uint16_t current) {
    return (uint16_t)(current - last);
}

static inline int vnet_rx_completion_valid(uint16_t pending,
                                           uint16_t queue_size,
                                           uint32_t id, uint32_t len,
                                           int in_flight, int seen) {
    return queue_size != 0 && queue_size <= VNET_RX_BUFS &&
           pending != 0 && pending <= queue_size &&
           id < queue_size && in_flight && !seen &&
           len <= VNET_RX_BUF_SIZE;
}

static inline int vnet_rx_frame_length_valid(uint32_t len,
                                              uint32_t max_frame) {
    return len > VNET_RX_HDR_SIZE &&
           len - VNET_RX_HDR_SIZE <= max_frame;
}

int  vnet_ready(void);
void vnet_get_mac(uint8_t *out);
int  vnet_send(const void *frame, uint32_t len);
int  vnet_recv(void *frame, uint32_t max, uint32_t *out_len);

// Kernel-side EL0 driver wiring (see virtio_net.c):
// - vnet_pci_probe finds the virtio-net device, assigns/parses its BAR, and
//   fills the write-once netd_ctrl_t (g_netd_ctrl) the EL0 netd driver reads
//   through SYS_NET_CTRL_GET (called once at boot, before netd is created).
// - vnet_ring_register / vnet_ring_clear attach/detach the frame channel the
//   netd driver registered (SYS_NET_RING_REGISTER) / that died.
int vnet_pci_probe(uint64_t ecam_base);
void vnet_ring_register(uint64_t ring_pa, const uint8_t mac[6]);
void vnet_ring_clear(void);
// Supervisor crash test: arm netd to self-fault on its next loop iteration
// (crash_req=1 on the registered ring). Returns 1 if armed, 0 if no ring.
int vnet_crash_test(void);

// The write-once netd device control block (BAR physical base + virtio region
// offsets), filled by vnet_pci_probe and copied to netd by SYS_NET_CTRL_GET.
extern netd_ctrl_t g_netd_ctrl;

#endif
