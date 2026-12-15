// BrainixKernel — include/blkd_proto.h
//
// Shared protocol between the kernel and the EL0 virtio-blk driver (blkd).
// This is the ABI the kernel block layer (bkfs) and the user-space driver agree
// on:
//
//  - blkd_ctrl_t: a write-once device control block the kernel fills (probe)
//    and blkd fetches with SYS_BLK_CTRL_GET on every start. It tells the driver
//    where the virtio-blk BAR lives and where the virtio region offsets sit
//    inside it, so blkd can map the BAR through its CAP_TYPE_MMIO capability
//    and drive the device without re-parsing PCI itself.
//
//  - blkd_ring_t: the kernel<->blkd request/response channel, owned by blkd (a
//    CAP_TYPE_SBUF it creates), mapped into both sides. It is a single
//    synchronous slot: the kernel posts one 512-byte sector request (req_idx),
//    blkd performs the virtio-blk I/O and publishes the completion (resp_idx).
//    req_idx/resp_idx follow the virtio-style avail/used ordering with cache
//    clean/invalidate at the producer/consumer boundary (ARM inner-shareable
//    coherent). The control fields sit on one 64-byte cache line; data on the
//    next, so the kernel's bounded wait invalidates only the control line.
//
// blkd registers its ring with the kernel through SYS_BLK_RING_REGISTER, which
// also hands the device capacity the driver read from the device config, so a
// restarted instance re-registers a fresh ring and the kernel learns the
// geometry without changing the supervisor.

#ifndef BRAINIX_BLKD_PROTO_H
#define BRAINIX_BLKD_PROTO_H

#include <stdint.h>

#define BLKD_CTRL_MAGIC    0x424C4B44u            // "BLKD"

// Device control block (kernel -> blkd, write-once, fetched via
// SYS_BLK_CTRL_GET). All offsets are byte offsets within the virtio-blk BAR;
// bar_pa is the BAR's physical base.
typedef struct {
    uint32_t magic;         // BLKD_CTRL_MAGIC
    uint32_t bar_size;      // BAR window size (bytes)
    uint64_t bar_pa;        // virtio-blk BAR physical base
    uint64_t common_off;    // virtio common cfg region offset in BAR
    uint64_t notify_off;    // notify region offset in BAR
    uint64_t device_off;    // device cfg region offset in BAR
    uint64_t isr_off;       // isr status region offset in BAR
    uint32_t notify_mult;   // notify region stride multiplier
    uint32_t reserved;
} blkd_ctrl_t;

// Request/response channel (blkd -> kernel registration).
#define BLK_SECTOR_SIZE  512
#define BLKD_RING_MAGIC  0x424C4B52u            // "BLKR"

#define BLK_REQ_READ   0
#define BLK_REQ_WRITE  1

// Ring control fields, padded to exactly one 64-byte cache line so the
// kernel's bounded wait (which invalidates only this line) never touches the
// data.
typedef struct {
    volatile uint32_t magic;     // BLKD_RING_MAGIC
    volatile uint32_t state;     // 0 = init, 1 = ready, 2 = error
    volatile uint64_t req_idx;   // kernel submits (producer)
    volatile uint64_t resp_idx;  // blkd completes (producer)
    volatile uint32_t type;      // BLK_REQ_READ / BLK_REQ_WRITE
    volatile uint32_t sector;    // 512-byte sector number
    volatile uint32_t status;    // 0 OK, 1 IOERR, 2 UNSUPP; 0xFF in-flight
    volatile uint32_t crash_req; // 1 = supervisor crash test: blkd self-faults
    uint8_t pad[20];             // pad to 64 bytes (one cache line)
} blkd_ring_ctrl_t;

typedef struct {
    blkd_ring_ctrl_t ctrl;               // 64 bytes (one cache line)
    uint8_t          data[BLK_SECTOR_SIZE];   // 512 bytes, cache-line aligned
} blkd_ring_t;

#endif // BRAINIX_BLKD_PROTO_H
