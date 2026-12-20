// user/netd.c
//
// EL0 virtio-net driver (pilot for the user-space device-driver goal). netd
// owns the virtio-net device: it maps the device BAR through its bounded
// CAP_TYPE_MMIO capability (SYS_DEV_MAP), allocates the virtqueue rings and
// RX/TX buffers in a CAP_TYPE_SBUF DMA region it owns, drives the device
// registers through the mapped BAR, and exchanges Ethernet frames with the
// kernel net stack over a registered netd_ring_t frame channel.
//
// The kernel provides a write-once netd_ctrl_t (mapped at NETD_CTRL_VA) with
// the BAR physical base and the virtio region offsets, so netd needs no PCI
// probe. It registers its frame channel with SYS_NET_RING_REGISTER on every
// start (including reincarnation), so a restarted instance re-attaches a fresh
// ring and the kernel net stack resumes.
//
// Data path: netd drains TX frames the kernel posts to the ring and sends them
// on the device; it polls the device RX queue and posts received frames to the
// ring for the kernel. Cache maintenance (dc cvac/civac) keeps the DMA buffers
// and the ring coherent with the device and the kernel (SCTLR_EL1.UCI is set).

#include "libc.h"
#include "user.h"
#include <netd_proto.h>

#define CAP_TYPE_MMIO      7
#define CAP_TYPE_SBUF      10
#define CAP_RIGHT_READ     0x01
#define CAP_RIGHT_WRITE    0x02

#define VNET_MAC_LEN       6
#define VNET_MAX_FRAME     1514
#define VNET_RX_BUFS       64
#define VNET_RX_HDR_SIZE   12
#define VNET_RX_BUF_SIZE   2048
#define VIRTQ_SIZE         64

// virtio-net modern header.
typedef struct __attribute__((packed)) {
    uint8_t  flags, gso_type;
    uint16_t hdr_len, gso_size, csum_start, csum_offset, num_buffers;
} vnet_hdr_t;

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
} netd_io_t;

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
#define DMA_RX_DESC_OFF   0x0000
#define DMA_RX_AVAIL_OFF  0x1000
#define DMA_RX_USED_OFF   0x2000
#define DMA_TX_DESC_OFF   0x3000
#define DMA_TX_AVAIL_OFF  0x4000
#define DMA_TX_USED_OFF   0x5000
#define DMA_RXBUF_OFF     0x6000
#define DMA_RXBUF_TOTAL   (VNET_RX_BUFS * VNET_RX_BUF_SIZE)
#define DMA_TXBUF_OFF     (DMA_RXBUF_OFF + DMA_RXBUF_TOTAL)
#define DMA_TOTAL         (DMA_TXBUF_OFF + VNET_RX_BUF_SIZE)

#define BAR_VA      ((void *)0x0000000070000000ULL)
#define DMA_VA      ((void *)0x0000000061000000ULL)
#define RING_VA     ((void *)0x0000000062000000ULL)
#define DMA_CAP     0  // filled by sbuf_create
#define RING_CAP    0
// sbuf_create/sbuf_map require page-aligned lengths (sbuf_create rounds up
// internally, sbuf_map maps a page-aligned window), so round the DMA region and
// the frame ring up to a whole page.
#define PAGE_ROUND(x) (((x) + 0xFFF) & ~0xFFFull)
#define DMA_SIZE     PAGE_ROUND(DMA_TOTAL)
#define RING_SIZE    PAGE_ROUND(sizeof(netd_ring_t))

static void dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static void sleep_ms(unsigned ms) {
    posix_timespec_t ts;
    ts.tv_sec = (posix_time_t)(ms / 1000u);
    ts.tv_nsec = (int64_t)(ms % 1000u) * 1000000LL;
    (void)nanosleep(&ts, 0);
}



static void cache_invalidate(void *addr, uint64_t len) {
    // Use dc civac (clean + invalidate), not dc ivac: at EL0 only DC CVAU,
    // DC CVAC and DC CIVAC are accessible (gated by SCTLR_EL1.UCI); DC IVAC is
    // privileged. For DMA-in RX buffers the CPU never dirties the lines, so
    // clean+invalidate is functionally identical to a bare invalidate here.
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
static uint8_t io_read8(netd_io_t *io, uint32_t off) {
    return *(volatile uint8_t *)(io->common + off);
}
static uint16_t io_read16(netd_io_t *io, uint32_t off) {
    return *(volatile uint16_t *)(io->common + off);
}
static uint32_t io_read32(netd_io_t *io, uint32_t off) {
    return *(volatile uint32_t *)(io->common + off);
}
static void io_write8(netd_io_t *io, uint32_t off, uint8_t v) {
    *(volatile uint8_t *)(io->common + off) = v; dsb_sy();
}
static void io_write16(netd_io_t *io, uint32_t off, uint16_t v) {
    *(volatile uint16_t *)(io->common + off) = v; dsb_sy();
}
static void io_write32(netd_io_t *io, uint32_t off, uint32_t v) {
    *(volatile uint32_t *)(io->common + off) = v; dsb_sy();
}
static void queue_notify(netd_io_t *io, vq_t *vq) {
    volatile uint16_t *notify = (volatile uint16_t *)(io->notify +
        (uint64_t)vq->notify_off * io->notify_mult);
    *notify = vq->queue_index;
    dsb_sy();
}

static int setup_queue(netd_io_t *io, int qidx, vq_t *vq,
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

// --- RX queue management ---
static uint8_t *g_rx_bufs[VNET_RX_BUFS];
static uint8_t  g_rx_in_flight[VNET_RX_BUFS];
static uint16_t g_rx_count;
static uint8_t *g_tx_buf;
static vq_t g_rxq, g_txq;

static void rx_push_avail(uint16_t id) {
    uint16_t aidx = g_rxq.avail->idx;
    g_rxq.avail->ring[aidx % g_rxq.queue_size] = id;
    dsb_sy();
    g_rxq.avail->idx = aidx + 1;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;

    // Fetch the write-once device control block (BAR physical base + virtio
    // region offsets). Called on every start (including reincarnation) so a
    // restarted instance re-learns the device geometry.
    netd_ctrl_t ctrl;
    if (net_ctrl_get(&ctrl, sizeof(ctrl)) != (long)sizeof(ctrl)) {
        dlog("[netd] net_ctrl_get failed\n");
        return 1;
    }
    if (ctrl.magic != NETD_CTRL_MAGIC) {
        dlog("[netd] bad control block\n");
        return 1;
    }

    int cap = (int)cap_find(CAP_TYPE_MMIO);
    if (cap < 0) { dlog("[netd] no CAP_TYPE_MMIO\n"); return 1; }

    // Map the virtio-net BAR through the capability.
    if (dev_map((unsigned)cap, BAR_VA, 0, ctrl.bar_size,
                CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
        dlog("[netd] dev_map BAR failed\n"); return 1;
    }
    netd_io_t io;
    io.common  = (uint8_t *)BAR_VA + ctrl.common_off;
    io.notify  = (uint8_t *)BAR_VA + ctrl.notify_off;
    io.isr     = (uint8_t *)BAR_VA + ctrl.isr_off;
    io.device  = (uint8_t *)BAR_VA + ctrl.device_off;
    io.notify_mult = ctrl.notify_mult;

    // Allocate the DMA region (rings + buffers) as a CAP_TYPE_SBUF.
    unsigned int dma_cap = 0;
    if (sbuf_create(DMA_SIZE, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                    &dma_cap) != 0) {
        dlog("[netd] sbuf_create DMA failed\n"); return 1;
    }
    if (sbuf_map(dma_cap, DMA_VA, 0, DMA_SIZE,
                 CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
        dlog("[netd] sbuf_map DMA failed\n"); return 1;
    }
    int64_t dma_pa = sbuf_access(dma_cap, 0, DMA_SIZE,
                                 CAP_RIGHT_READ | CAP_RIGHT_WRITE);
    if (dma_pa < 0) { dlog("[netd] sbuf_access DMA failed\n"); return 1; }
    uint8_t *dma = (uint8_t *)DMA_VA;

    // Reset + acknowledge device (virtio modern common config registers).
    // STATUS is a u8 at 0x14; features are 64-bit words selected by the
    // *SELECT registers (device 0x00, driver 0x08) and read/written at 0x04/0x0c.
    // This mirrors the working kernel driver's virtio_transport_init/set_features.
    io_write8(&io, 0x14, 0);            // reset
    io_write8(&io, 0x14, 0x01);         // ACKNOWLEDGE
    io_write8(&io, 0x14, 0x03);         // ACKNOWLEDGE | DRIVER

    io_write32(&io, 0x00, 0);           // device_feature_select = 0
    uint64_t dev_feat = io_read32(&io, 0x04);
    io_write32(&io, 0x00, 1);           // device_feature_select = 1
    dev_feat |= ((uint64_t)io_read32(&io, 0x04) << 32);
    if (!(dev_feat & VIRTIO_F_VERSION_1)) {
        dlog("[netd] VERSION_1 not offered\n"); return 1;
    }
    uint64_t wanted = VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM |
                     (1ull << 5);   // VERSION_1 | ACCESS_PLATFORM | MAC
    uint64_t accept = wanted & dev_feat;
    io_write32(&io, 0x08, 0);           // driver_feature_select = 0
    io_write32(&io, 0x0c, (uint32_t)accept);
    io_write32(&io, 0x08, 1);           // driver_feature_select = 1
    io_write32(&io, 0x0c, (uint32_t)(accept >> 32));
    io_write8(&io, 0x14, 0x0b);         // ACK | DRIVER | FEATURES_OK
    if ((io_read8(&io, 0x14) & 0x08) == 0) {
        dlog("[netd] FEATURES_OK not set\n"); return 1;
    }

    if (!setup_queue(&io, 0, &g_rxq, dma, (uint64_t)dma_pa,
                     DMA_RX_DESC_OFF, DMA_RX_AVAIL_OFF, DMA_RX_USED_OFF)) {
        dlog("[netd] RX queue setup failed\n"); return 1;
    }
    if (!setup_queue(&io, 1, &g_txq, dma, (uint64_t)dma_pa,
                     DMA_TX_DESC_OFF, DMA_TX_AVAIL_OFF, DMA_TX_USED_OFF)) {
        dlog("[netd] TX queue setup failed\n"); return 1;
    }

    // Activate: DRIVER_OK.
    io_write8(&io, 0x14, 0x0f);         // ACK|DRIVER|FEATURES_OK|DRIVER_OK
    if ((io_read8(&io, 0x14) & 0x04) == 0) {
        dlog("[netd] DRIVER_OK not set\n"); return 1;
    }

    // MAC from device config.
    uint8_t mac[VNET_MAC_LEN];
    for (int i = 0; i < VNET_MAC_LEN; i++) mac[i] = io.device[i];

    // Post all RX buffers.
    uint32_t n_rx = g_rxq.queue_size;
    if (n_rx > VNET_RX_BUFS) n_rx = VNET_RX_BUFS;
    g_rx_count = (uint16_t)n_rx;
    for (uint32_t i = 0; i < n_rx; i++) {
        g_rx_bufs[i] = dma + DMA_RXBUF_OFF + i * VNET_RX_BUF_SIZE;
        for (uint32_t k = 0; k < VNET_RX_BUF_SIZE; k++)
            g_rx_bufs[i][k] = 0;
        g_rxq.desc[i].addr = (uint64_t)dma_pa + DMA_RXBUF_OFF + i * VNET_RX_BUF_SIZE;
        g_rxq.desc[i].len = VNET_RX_BUF_SIZE;
        g_rxq.desc[i].flags = 2;
        g_rxq.desc[i].next = 0;
        g_rx_in_flight[i] = 1;
        rx_push_avail((uint16_t)i);
    }
    g_tx_buf = dma + DMA_TXBUF_OFF;
    cache_clean(dma + DMA_RX_DESC_OFF, 0x1000);
    cache_clean(dma + DMA_RX_AVAIL_OFF, 0x1000);
    cache_clean(dma + DMA_RXBUF_OFF, DMA_RXBUF_TOTAL);
    dsb_sy();
    queue_notify(&io, &g_rxq);

    // Register the frame channel with the kernel.
    unsigned int ring_cap = 0;
    if (sbuf_create(RING_SIZE, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                    &ring_cap) != 0) {
        dlog("[netd] sbuf_create ring failed\n"); return 1;
    }
    if (sbuf_map(ring_cap, RING_VA, 0, RING_SIZE,
                 CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
        dlog("[netd] sbuf_map ring failed\n"); return 1;
    }
    int64_t ring_pa = sbuf_access(ring_cap, 0, RING_SIZE,
                                  CAP_RIGHT_READ | CAP_RIGHT_WRITE);
    if (ring_pa < 0) { dlog("[netd] sbuf_access ring failed\n"); return 1; }
    netd_ring_t *ring = (netd_ring_t *)RING_VA;
    ring->magic = NETD_RING_MAGIC;
    ring->state = 0;
    ring->tx_head = ring->tx_tail = 0;
    ring->rx_head = ring->rx_tail = 0;
    ring->tx_drop = ring->rx_drop = 0;
    ring->crash_req = 0;
    cache_clean(ring, sizeof(netd_ring_t));
    if (net_ring_register((unsigned long)ring_pa, mac) != 0) {
        dlog("[netd] net_ring_register failed\n"); return 1;
    }
    ring->state = 1;
    cache_clean((void *)&ring->state, 4);

    dlog("BRAINIX_NETD_RUNNING mac=");
    {
        char buf[20]; int n = 0;
        for (int i = 0; i < VNET_MAC_LEN; i++) {
            if (i) buf[n++] = ':';
            buf[n++] = "0123456789abcdef"[(mac[i] >> 4) & 0xF];
            buf[n++] = "0123456789abcdef"[mac[i] & 0xF];
        }
        buf[n++] = '\n';
        dev_log(buf, (unsigned long)n);
    }

    uint16_t rx_last_used = g_rxq.used->idx;
    uint16_t tx_last_used = g_txq.used->idx;
    int tx_inflight = 0;   // a TX descriptor is posted and not yet consumed
    for (;;) {
        // Supervisor crash test: when the kernel arms crash_req, self-fault to
        // prove a faulting EL0 driver is isolated and restarted with the same
        // bounded authority (the reincarnation cycle).
        cache_invalidate((void *)&ring->crash_req, 4);
        if (ring->crash_req) {
            volatile int *bad = (int *)0x1000;   // unmapped user address
            *bad = 1;
            return 1;                            // unreachable if isolated
        }
        int did_work = 0;
        // Drain TX: kernel posted a frame, send it on the device. The single TX
        // buffer is only reused after the device has consumed the previous
        // descriptor (bounded wait, mirroring the kernel driver's busy-wait).
        uint32_t tx_tail = ring->tx_tail;
        while (ring->tx_head != tx_tail) {
            uint32_t slot = tx_tail % NETD_RING_ENTRIES;
            const netd_frame_t *f = (const netd_frame_t *)&ring->tx_data[slot];
            cache_invalidate((void *)f, sizeof(netd_frame_t));
            uint32_t len = f->len;
            if (len == 0 || len > VNET_MAX_FRAME) { tx_tail++; continue; }

            // Wait for the previous TX to complete before reusing g_tx_buf
            // (skipped on the first TX, when nothing is in flight).
            if (tx_inflight) {
                uint64_t spin = 0;
                while (spin < 20000000) {
                    cache_invalidate((void *)((uint8_t *)dma + DMA_TX_USED_OFF), 0x1000);
                    if (g_txq.used->idx != tx_last_used) break;
                    spin++;
                }
                tx_last_used = g_txq.used->idx;
                tx_inflight = 0;
            }

            const uint8_t *src = f->data;
            vnet_hdr_t *hdr = (vnet_hdr_t *)g_tx_buf;
            for (int i = 0; i < (int)VNET_RX_HDR_SIZE; i++) ((uint8_t *)hdr)[i] = 0;
            hdr->num_buffers = 0;
            uint8_t *dst = g_tx_buf + VNET_RX_HDR_SIZE;
            for (uint32_t i = 0; i < len; i++) dst[i] = src[i];
            uint32_t total = VNET_RX_HDR_SIZE + len;
            cache_clean(g_tx_buf, total);
            g_txq.desc[0].addr = (uint64_t)dma_pa + DMA_TXBUF_OFF;
            g_txq.desc[0].len = total;
            g_txq.desc[0].flags = 0;
            g_txq.desc[0].next = 0;
            cache_clean((void *)((uint8_t *)dma + DMA_TX_DESC_OFF), 0x1000);
            uint16_t aidx = g_txq.avail->idx;
            g_txq.avail->ring[aidx % g_txq.queue_size] = 0;
            dsb_sy();
            g_txq.avail->idx = aidx + 1;
            cache_clean((void *)((uint8_t *)dma + DMA_TX_AVAIL_OFF), 0x1000);
            queue_notify(&io, &g_txq);
            tx_inflight = 1;   // the device is consuming the posted descriptor
            did_work = 1;
            // Advance the ring consumer.
            tx_tail++;
        }
        ring->tx_tail = tx_tail;

        // Poll RX: a frame arrived, post it to the ring.
        cache_invalidate((void *)((uint8_t *)dma + DMA_RX_USED_OFF), 0x1000);
        uint16_t cur = g_rxq.used->idx;
        while (rx_last_used != cur) {
            uint16_t slot = (uint16_t)(rx_last_used % g_rxq.queue_size);
            uint32_t id = g_rxq.used->ring[slot].id;
            uint32_t len = g_rxq.used->ring[slot].len;
            rx_last_used++;
            did_work = 1;
            // Device error: a completion for a buffer we never posted, or a
            // double completion for a buffer the device already returned.
            if (id >= g_rx_count || !g_rx_in_flight[id]) continue;
            g_rx_in_flight[id] = 0;   // the device returned this buffer
            uint32_t data_len = 0;
            int valid = (len >= VNET_RX_HDR_SIZE) &&
                        (len - VNET_RX_HDR_SIZE <= VNET_MAX_FRAME);
            if (valid) {
                uint8_t *buf = g_rx_bufs[id];
                cache_invalidate(buf, VNET_RX_BUF_SIZE);
                data_len = len - VNET_RX_HDR_SIZE;
                uint32_t rh = ring->rx_head;
                if (rh - ring->rx_tail < NETD_RING_ENTRIES) {
                    netd_frame_t *rdst =
                        (netd_frame_t *)&ring->rx_data[rh % NETD_RING_ENTRIES];
                    rdst->len = (uint16_t)data_len;
                    for (uint32_t i = 0; i < data_len; i++)
                        rdst->data[i] = buf[VNET_RX_HDR_SIZE + i];
                    cache_clean(rdst, sizeof(netd_frame_t));
                    ring->rx_head = rh + 1;
                } else {
                    ring->rx_drop++;
                }
            }
            // Always recycle the descriptor (valid or not) so the queue never
            // leaks a buffer.
            g_rxq.desc[id].addr =
                (uint64_t)dma_pa + DMA_RXBUF_OFF + id * VNET_RX_BUF_SIZE;
            g_rxq.desc[id].len = VNET_RX_BUF_SIZE;
            g_rxq.desc[id].flags = 2;
            g_rxq.desc[id].next = 0;
            cache_clean((void *)((uint8_t *)dma + DMA_RX_DESC_OFF), 0x1000);
            rx_push_avail((uint16_t)id);
            g_rx_in_flight[id] = 1;
            cache_clean((void *)((uint8_t *)dma + DMA_RX_AVAIL_OFF), 0x1000);
            queue_notify(&io, &g_rxq);
        }
        if (did_work) yield();
        else          sleep_ms(1);
    }
    return 0;
}
