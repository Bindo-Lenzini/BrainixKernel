// user/blkd.c
//
// EL0 virtio-blk driver. blkd owns the device: it maps the device BAR through
// its bounded CAP_TYPE_MMIO capability (SYS_DEV_MAP), allocates the virtqueue
// ring and the request header/data/status buffers in a CAP_TYPE_SBUF DMA region
// it owns, drives the device registers through the mapped BAR, and services
// 512-byte sector requests the kernel block layer (bkfs) posts to a registered
// blkd_ring_t request/response channel.
//
// The kernel provides a write-once blkd_ctrl_t with the BAR physical base and
// the virtio region offsets, so blkd needs no PCI probe. It registers its
// channel with SYS_BLK_RING_REGISTER on every start (including reincarnation),
// so a restarted instance re-attaches a fresh ring and the kernel block layer
// resumes.
//
// Data path: the kernel posts one sector request (type/sector/data) to the ring
// control line; blkd performs the virtio-blk I/O using its own DMA buffers and
// publishes the status (and the read data) back. Cache maintenance (dc
// cvac/civac) keeps the DMA buffers and the ring coherent with the device and
// the kernel (SCTLR_EL1.UCI is set).

#include "libc.h"
#include "user.h"
#include <blkd_proto.h>

#define CAP_TYPE_MMIO      7
#define CAP_TYPE_SBUF      10
#define CAP_RIGHT_READ     0x01
#define CAP_RIGHT_WRITE    0x02

#define VIRTQ_SIZE         64

#define VIRTIO_BLK_STATUS_OK      0
#define VIRTIO_BLK_STATUS_IOERR   1
#define VIRTIO_BLK_STATUS_UNSUPP  2

// virtio-blk request header (16 bytes, followed by the 512-byte data buffer and
// a 1-byte status, chained as three virtqueue descriptors).
typedef struct __attribute__((packed)) {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} blk_req_t;

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} vq_desc_t;
typedef struct __attribute__((packed)) {
    uint16_t flags, idx;
    uint16_t ring[VIRTQ_SIZE];
    uint16_t used_event;
} vq_avail_t;
typedef struct __attribute__((packed)) {
    uint16_t flags, idx;
    struct __attribute__((packed)) { uint32_t id, len; } ring[VIRTQ_SIZE];
    uint16_t avail_event;
} vq_used_t;

typedef struct {
    uint16_t queue_index, queue_size, notify_off;
    vq_desc_t *desc;
    vq_avail_t *avail;
    vq_used_t  *used;
    uint64_t desc_phys, avail_phys, used_phys;
} vq_t;

typedef struct {
    volatile uint8_t *common, *notify, *isr, *device;
    uint32_t notify_mult;
} blkd_io_t;

// Common virtio config registers (offsets within the common region).
#define C_Q_SELECT   0x16
#define C_Q_SIZE     0x18
#define C_Q_MSIX     0x1A
#define C_Q_ENABLE   0x1C
#define C_Q_NOFF     0x1E
#define C_Q_DESC     0x20
#define C_Q_DRIVER   0x28
#define C_Q_DEVICE   0x30

#define VIRTIO_F_VERSION_1 (1ull << 32)
// The device is behind an SMMU: it must be told the driver uses IOVAs. The
// stage-2 tables are identity IPA==PA, so the existing PA-based rings work.
#define VIRTIO_F_ACCESS_PLATFORM (1ull << 33)

// DMA region layout (all offsets page-aligned).
#define DMA_DESC_OFF   0x0000
#define DMA_AVAIL_OFF  0x1000
#define DMA_USED_OFF   0x2000
#define DMA_HDR_OFF    0x3000
#define DMA_DAT_OFF    0x4000
#define DMA_STS_OFF    0x5000
#define DMA_TOTAL      0x6000

#define BAR_VA      ((void *)0x0000000070000000ULL)
#define DMA_VA      ((void *)0x0000000061000000ULL)
#define RING_VA     ((void *)0x0000000062000000ULL)
// sbuf_create/sbuf_map require page-aligned lengths (sbuf_create rounds up
// internally, sbuf_map maps a page-aligned window), so round the DMA region and
// the request channel up to a whole page.
#define PAGE_ROUND(x) (((x) + 0xFFF) & ~0xFFFull)
#define DMA_SIZE     PAGE_ROUND(DMA_TOTAL)
#define RING_SIZE    PAGE_ROUND(sizeof(blkd_ring_t))

static void dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }


static void cache_invalidate(void *addr, uint64_t len) {
    // dc civac (clean + invalidate): at EL0 only DC CVAU/CVAC/CIVAC are
    // accessible (gated by SCTLR_EL1.UCI); DC IVAC is privileged. For DMA-in
    // buffers the CPU never dirties the lines, so clean+invalidate is
    // functionally identical to a bare invalidate here.
    uint64_t a = (uint64_t)addr & ~63ull;
    uint64_t end = ((uint64_t)addr + len + 63) & ~63ull;
    while (a < end) { __asm__ volatile("dc civac, %0" :: "r"(a)); a += 64; }
    dsb_sy();
}
static void cache_clean(void *addr, uint64_t len) {
    uint64_t a = (uint64_t)addr & ~63ull;
    uint64_t end = ((uint64_t)addr + len + 63) & ~63ull;
    while (a < end) { __asm__ volatile("dc cvac, %0" :: "r"(a)); a += 64; }
    dsb_sy();
}

static void dlog(const char *s) {
    unsigned long n = 0;
    while (s[n] && n < 256) n++;
    dev_log(s, n);
}

// MMIO accessors over the mapped BAR (device memory).
static uint8_t io_read8(blkd_io_t *io, uint32_t off) {
    return *(volatile uint8_t *)(io->common + off);
}
static uint16_t io_read16(blkd_io_t *io, uint32_t off) {
    return *(volatile uint16_t *)(io->common + off);
}
static uint32_t io_read32(blkd_io_t *io, uint32_t off) {
    return *(volatile uint32_t *)(io->common + off);
}
static void io_write8(blkd_io_t *io, uint32_t off, uint8_t v) {
    *(volatile uint8_t *)(io->common + off) = v; dsb_sy();
}
static void io_write16(blkd_io_t *io, uint32_t off, uint16_t v) {
    *(volatile uint16_t *)(io->common + off) = v; dsb_sy();
}
static void io_write32(blkd_io_t *io, uint32_t off, uint32_t v) {
    *(volatile uint32_t *)(io->common + off) = v; dsb_sy();
}
static void queue_notify(blkd_io_t *io, vq_t *vq) {
    volatile uint16_t *notify = (volatile uint16_t *)(io->notify +
        (uint64_t)vq->notify_off * io->notify_mult);
    *notify = vq->queue_index;
    dsb_sy();
}

static vq_t vq;

static int setup_queue(blkd_io_t *io, int qidx, vq_t *vq,
                       uint8_t *dma, uint64_t dma_pa,
                       uint32_t desc_off, uint32_t avail_off,
                       uint32_t used_off) {
    vq->queue_index = (uint16_t)qidx;
    vq->queue_size = VIRTQ_SIZE;
    vq->desc  = (vq_desc_t  *)(dma + desc_off);
    vq->avail = (vq_avail_t *)(dma + avail_off);
    vq->used  = (vq_used_t  *)(dma + used_off);
    vq->desc_phys  = dma_pa + desc_off;
    vq->avail_phys = dma_pa + avail_off;
    vq->used_phys  = dma_pa + used_off;
    for (int i = 0; i < VIRTQ_SIZE; i++) {
        vq->desc[i].addr = 0; vq->desc[i].len = 0;
        vq->desc[i].flags = 0; vq->desc[i].next = 0;
    }
    vq->avail->flags = 0; vq->avail->idx = 0;
    vq->used->flags = 0; vq->used->idx = 0;

    io_write16(io, C_Q_SELECT, (uint16_t)qidx);
    uint16_t max_size = io_read16(io, C_Q_SIZE);
    if (max_size == 0) return 0;
    if (max_size < vq->queue_size) vq->queue_size = max_size;

    io_write16(io, C_Q_SIZE, vq->queue_size);
    io_write16(io, C_Q_MSIX, 0);
    io_write32(io, C_Q_DESC,    (uint32_t)vq->desc_phys);
    io_write32(io, C_Q_DESC+4,  (uint32_t)(vq->desc_phys >> 32));
    io_write32(io, C_Q_DRIVER,  (uint32_t)vq->avail_phys);
    io_write32(io, C_Q_DRIVER+4,(uint32_t)(vq->avail_phys >> 32));
    io_write32(io, C_Q_DEVICE,  (uint32_t)vq->used_phys);
    io_write32(io, C_Q_DEVICE+4,(uint32_t)(vq->used_phys >> 32));

    vq->notify_off = io_read16(io, C_Q_NOFF);
    io_write16(io, C_Q_ENABLE, 1);
    return 1;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;

    // Fetch the write-once device control block (BAR physical base + virtio
    // region offsets). Called on every start (including reincarnation) so a
    // restarted instance re-learns the device geometry.
    blkd_ctrl_t ctrl;
    if (blk_ctrl_get(&ctrl, sizeof(ctrl)) != (long)sizeof(ctrl)) {
        dlog("[blkd] blk_ctrl_get failed\n");
        return 1;
    }
    if (ctrl.magic != BLKD_CTRL_MAGIC) {
        dlog("[blkd] bad control block\n");
        return 1;
    }

    int cap = (int)cap_find(CAP_TYPE_MMIO);
    if (cap < 0) { dlog("[blkd] no CAP_TYPE_MMIO\n"); return 1; }

    // Map the virtio-blk BAR through the capability.
    if (dev_map((unsigned)cap, BAR_VA, 0, ctrl.bar_size,
                CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
        dlog("[blkd] dev_map BAR failed\n"); return 1;
    }
    blkd_io_t io;
    io.common  = (uint8_t *)BAR_VA + ctrl.common_off;
    io.notify  = (uint8_t *)BAR_VA + ctrl.notify_off;
    io.isr     = (uint8_t *)BAR_VA + ctrl.isr_off;
    io.device  = (uint8_t *)BAR_VA + ctrl.device_off;
    io.notify_mult = ctrl.notify_mult;

    // Allocate the DMA region (rings + hdr/data/status buffers) as a CAP_TYPE_SBUF.
    unsigned int dma_cap = 0;
    if (sbuf_create(DMA_SIZE, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                    &dma_cap) != 0) {
        dlog("[blkd] sbuf_create DMA failed\n"); return 1;
    }
    if (sbuf_map(dma_cap, DMA_VA, 0, DMA_SIZE,
                 CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
        dlog("[blkd] sbuf_map DMA failed\n"); return 1;
    }
    int64_t dma_pa = sbuf_access(dma_cap, 0, DMA_SIZE,
                                 CAP_RIGHT_READ | CAP_RIGHT_WRITE);
    if (dma_pa < 0) { dlog("[blkd] sbuf_access DMA failed\n"); return 1; }
    uint8_t *dma = (uint8_t *)DMA_VA;

    // Reset + acknowledge device (virtio modern common config registers).
    // Mirrors the kernel driver's virtio_transport_init/set_features.
    io_write8(&io, 0x14, 0);            // reset
    io_write8(&io, 0x14, 0x01);         // ACKNOWLEDGE
    io_write8(&io, 0x14, 0x03);         // ACKNOWLEDGE | DRIVER

    io_write32(&io, 0x00, 0);           // device_feature_select = 0
    uint64_t dev_feat = io_read32(&io, 0x04);
    io_write32(&io, 0x00, 1);           // device_feature_select = 1
    dev_feat |= ((uint64_t)io_read32(&io, 0x04) << 32);
    if (!(dev_feat & VIRTIO_F_VERSION_1)) {
        dlog("[blkd] VERSION_1 not offered\n"); return 1;
    }
    uint64_t wanted = VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM;
    uint64_t accept = wanted & dev_feat;
    io_write32(&io, 0x08, 0);           // driver_feature_select = 0
    io_write32(&io, 0x0c, (uint32_t)accept);
    io_write32(&io, 0x08, 1);           // driver_feature_select = 1
    io_write32(&io, 0x0c, (uint32_t)(accept >> 32));
    io_write8(&io, 0x14, 0x0b);         // ACK | DRIVER | FEATURES_OK
    if ((io_read8(&io, 0x14) & 0x08) == 0) {
        dlog("[blkd] FEATURES_OK not set\n"); return 1;
    }

    if (!setup_queue(&io, 0, &vq, dma, (uint64_t)dma_pa,
                     DMA_DESC_OFF, DMA_AVAIL_OFF, DMA_USED_OFF)) {
        dlog("[blkd] queue setup failed\n"); return 1;
    }

    // Activate: DRIVER_OK.
    io_write8(&io, 0x14, 0x0f);         // ACK|DRIVER|FEATURES_OK|DRIVER_OK
    if ((io_read8(&io, 0x14) & 0x04) == 0) {
        dlog("[blkd] DRIVER_OK not set\n"); return 1;
    }

    // Capacity from device config (uint64 at offset 0).
    uint64_t capacity = ((uint64_t)io_read32(&io, 4) << 32) | io_read32(&io, 0);
    if (capacity == 0) {
        dlog("[blkd] zero capacity\n"); return 1;
    }

    // Register the request/response channel with the kernel.
    unsigned int ring_cap = 0;
    if (sbuf_create(RING_SIZE, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                    &ring_cap) != 0) {
        dlog("[blkd] sbuf_create ring failed\n"); return 1;
    }
    if (sbuf_map(ring_cap, RING_VA, 0, RING_SIZE,
                 CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
        dlog("[blkd] sbuf_map ring failed\n"); return 1;
    }
    int64_t ring_pa = sbuf_access(ring_cap, 0, RING_SIZE,
                                  CAP_RIGHT_READ | CAP_RIGHT_WRITE);
    if (ring_pa < 0) { dlog("[blkd] sbuf_access ring failed\n"); return 1; }
    blkd_ring_t *ring = (blkd_ring_t *)RING_VA;
    ring->ctrl.magic = BLKD_RING_MAGIC;
    ring->ctrl.state = 0;
    ring->ctrl.req_idx = ring->ctrl.resp_idx = 0;
    ring->ctrl.type = 0; ring->ctrl.sector = 0;
    ring->ctrl.status = 0; ring->ctrl.crash_req = 0;
    cache_clean(ring, sizeof(blkd_ring_t));
    if (blk_ring_register((unsigned long)ring_pa, capacity) != 0) {
        dlog("[blkd] blk_ring_register failed\n"); return 1;
    }
    ring->ctrl.state = 1;
    cache_clean((void *)&ring->ctrl.state, 4);

    dlog("BRAINIX_BLKD_RUNNING\n");

    uint16_t last_used = vq.used->idx;
    for (;;) {
        // Supervisor crash test: when the kernel arms crash_req on our ring,
        // self-fault to prove a faulting EL0 driver is isolated and restarted
        // with the same bounded authority (the reincarnation cycle).
        cache_invalidate(&ring->ctrl, sizeof(blkd_ring_ctrl_t));
        if (ring->ctrl.crash_req) {
            volatile int *bad = (int *)0x1000;   // unmapped user address
            *bad = 1;
            return 1;                            // unreachable if isolated
        }

        // Wait for a request: the kernel posts type/sector/data and publishes
        // req_idx; blkd completes it by publishing resp_idx.
        cache_invalidate(&ring->ctrl, sizeof(blkd_ring_ctrl_t));
        uint64_t req = ring->ctrl.req_idx;
        uint64_t resp = ring->ctrl.resp_idx;

        // NOTE: event-driven SYS_BLK_WAIT is implemented but not enabled:
        // the kernel block layer still waits with a bounded spin, and a
        // blocking blkd can miss that bound (20M dsb iterations < 16 ms tick).
        // Enabling it requires the block layer to sleep/block instead of
        // spinning; see docs/AUDIT-2026-12-19.md.
        if (req == resp) { yield(); continue; }

        uint32_t type = ring->ctrl.type;
        uint32_t sector = ring->ctrl.sector;
        int is_write = (type == BLK_REQ_WRITE);
        uint32_t status;
        if (type != BLK_REQ_READ && type != BLK_REQ_WRITE) {
            status = VIRTIO_BLK_STATUS_IOERR;
        } else {
            blk_req_t *hdr = (blk_req_t *)(dma + DMA_HDR_OFF);
            uint8_t  *dat_buf = (uint8_t *)(dma + DMA_DAT_OFF);
            uint8_t  *sts_buf = (uint8_t *)(dma + DMA_STS_OFF);

            if (is_write) {
                cache_invalidate(ring->data, BLK_SECTOR_SIZE);
                const uint8_t *src = ring->data;
                for (int i = 0; i < BLK_SECTOR_SIZE; i++) dat_buf[i] = src[i];
            }

            hdr->type = type; hdr->reserved = 0; hdr->sector = sector;
            *sts_buf = 0xFF;

            cache_clean((void *)hdr, 16);
            if (is_write) cache_clean(dat_buf, BLK_SECTOR_SIZE);
            cache_clean((void *)sts_buf, 1);

            vq.desc[0].addr = (uint64_t)dma_pa + DMA_HDR_OFF; vq.desc[0].len = 16;
            vq.desc[0].flags = 1;                            vq.desc[0].next = 1;
            vq.desc[1].addr = (uint64_t)dma_pa + DMA_DAT_OFF; vq.desc[1].len = BLK_SECTOR_SIZE;
            vq.desc[1].flags = 1 | (is_write ? 0 : 2);       vq.desc[1].next = 2;
            vq.desc[2].addr = (uint64_t)dma_pa + DMA_STS_OFF; vq.desc[2].len = 1;
            vq.desc[2].flags = 2;                            vq.desc[2].next = 0;
            cache_clean((void *)((uint8_t *)dma + DMA_DESC_OFF),
                        sizeof(vq_desc_t) * 3);

            uint16_t aidx = vq.avail->idx;
            vq.avail->ring[aidx % vq.queue_size] = 0;
            dsb_sy();
            vq.avail->idx = aidx + 1;
            cache_clean((void *)((uint8_t *)dma + DMA_AVAIL_OFF),
                        sizeof(vq_avail_t));
            queue_notify(&io, &vq);

            // Bounded wait for the device completion.
            uint64_t t = 20000000;
            uint16_t used_idx = last_used;
            while (t > 0) {
                cache_invalidate((void *)((uint8_t *)dma + DMA_USED_OFF),
                                 sizeof(vq_used_t));
                used_idx = vq.used->idx;
                if (used_idx != last_used) break;
                t--;
            }
            status = VIRTIO_BLK_STATUS_IOERR;
            if (t > 0) {
                uint16_t slot = (uint16_t)((uint16_t)(used_idx - 1) %
                                           vq.queue_size);
                uint32_t used_id = vq.used->ring[slot].id;
                uint32_t used_len = vq.used->ring[slot].len;
                cache_invalidate((void *)sts_buf, 1);
                status = *sts_buf;
                uint32_t expected_len = is_write ? 1 : (BLK_SECTOR_SIZE + 1);
                if (!(used_id == 0 && used_len >= 1 && used_len <= expected_len &&
                      status <= VIRTIO_BLK_STATUS_UNSUPP)) {
                    status = VIRTIO_BLK_STATUS_IOERR;
                }
            }
            last_used = used_idx;

            if (!is_write && status == VIRTIO_BLK_STATUS_OK) {
                cache_invalidate(dat_buf, BLK_SECTOR_SIZE);
                uint8_t *dst = ring->data;
                for (int i = 0; i < BLK_SECTOR_SIZE; i++) dst[i] = dat_buf[i];
                cache_clean(ring->data, BLK_SECTOR_SIZE);
            }
        }

        // Publish the completion (control line).
        ring->ctrl.status = status;
        ring->ctrl.resp_idx = req;
        cache_clean(&ring->ctrl, sizeof(blkd_ring_ctrl_t));
    }
    return 0;
}
