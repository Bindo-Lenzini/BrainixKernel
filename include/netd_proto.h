// BrainixKernel — include/netd_proto.h
//
// Shared protocol between the kernel and the EL0 virtio-net driver (netd).
// This is the ABI the kernel net stack and the user-space driver agree on:
//
//  - netd_ctrl_t: a write-once device control block the kernel fills (probe)
//    and netd fetches with SYS_NET_CTRL_GET on every start. It tells the driver
//    where the virtio-net BAR lives and where the virtio region offsets sit
//    inside it, so netd can map the BAR through its CAP_TYPE_MMIO capability
//    and drive the device without re-parsing PCI itself.
//
//  - netd_ring_t: the kernel<->netd frame channel, owned by netd (a CAP_TYPE_SBUF
//    it creates), mapped into both sides. netd posts received frames to the RX
//    ring (producer) and drains TX frames the kernel posts (consumer); the
//    kernel is the opposite producer/consumer. Head/tail indices follow the
//    virtio-style avail/used ordering with cache clean/invalidate at the
//    producer/consumer boundary (ARM inner-shareable coherent).
//
// netd registers its ring with the kernel through SYS_NET_RING_REGISTER, which
// also hands the MAC the driver read from the device config, so a restarted
// instance re-registers a fresh ring and the kernel learns it without changing
// the supervisor.

#ifndef BRAINIX_NETD_PROTO_H
#define BRAINIX_NETD_PROTO_H

#include <stdint.h>

#define NETD_CTRL_MAGIC    0x4E455444u            // "NETD"

// Device control block (kernel -> netd, write-once, fetched via
// SYS_NET_CTRL_GET). All offsets are byte offsets within the virtio-net BAR;
// bar_pa is the BAR's physical base.
typedef struct {
    uint32_t magic;         // NETD_CTRL_MAGIC
    uint32_t bar_size;      // BAR window size (bytes)
    uint64_t bar_pa;        // virtio-net BAR physical base
    uint64_t common_off;    // virtio common cfg region offset in BAR
    uint64_t notify_off;    // notify region offset in BAR
    uint64_t device_off;    // device cfg region offset in BAR
    uint64_t isr_off;       // isr status region offset in BAR
    uint32_t notify_mult;   // notify region stride multiplier
    uint32_t reserved;
} netd_ctrl_t;

// Frame channel (netd -> kernel registration). One producer/consumer pair for
// TX (kernel -> netd) and one for RX (netd -> kernel). Each slot carries the
// frame length followed by the frame bytes.
#define NETD_RING_ENTRIES  16
#define NETD_RING_FRAME    1600
#define NETD_RING_MAGIC    0x4E455452u            // "NETR"

typedef struct {
    uint16_t len;                       // frame byte length (<= NETD_RING_FRAME)
    uint8_t  data[NETD_RING_FRAME];
} netd_frame_t;

typedef struct {
    volatile uint32_t magic;    // NETD_RING_MAGIC
    volatile uint32_t state;    // 0 = init, 1 = ready, 2 = error
    volatile uint32_t tx_head;  // kernel posts TX (producer)
    volatile uint32_t tx_tail;  // netd consumes TX (consumer)
    volatile uint32_t rx_head;  // netd posts RX (producer)
    volatile uint32_t rx_tail;  // kernel consumes RX (consumer)
    volatile uint32_t tx_drop;  // kernel dropped (ring full)
    volatile uint32_t rx_drop;  // netd dropped (ring full)
    volatile uint32_t crash_req;// 1 = supervisor crash test: netd self-faults
    netd_frame_t tx_data[NETD_RING_ENTRIES];
    netd_frame_t rx_data[NETD_RING_ENTRIES];
} netd_ring_t;

#endif // BRAINIX_NETD_PROTO_H
