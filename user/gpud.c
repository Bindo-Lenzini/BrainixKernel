// user/gpud.c
//
// EL0 virtio-gpu driver. gpud owns the device: it maps the device BAR through
// its bounded CAP_TYPE_MMIO capability (SYS_DEV_MAP), allocates the control
// queue rings and the command/response/backing-entry buffers in a CAP_TYPE_SBUF
// DMA region it owns, drives the device registers through the mapped BAR,
// attaches the kernel-owned framebuffer as the scanout backing (the fb pages
// the kernel allocated and passed in the write-once gpud_ctrl_t), and services
// flush requests the kernel GUI posts to a registered gpud_ring_t.
//
// The kernel provides a write-once gpud_ctrl_t with the BAR physical base,
// the virtio region offsets, and the kernel-owned framebuffer PA/geometry, so
// gpud needs no PCI probe and no fb allocation. It registers its channel with
// SYS_GPU_RING_REGISTER on every start (including reincarnation), so a
// restarted instance re-attaches a fresh ring and re-attaches the same fb
// backing.
//
// Data path: the kernel cache-cleans the dirty framebuffer rows and posts a
// flush rectangle (x,y,w,h) to the ring; gpud issues TRANSFER_TO_HOST_2D +
// RESOURCE_FLUSH on the control queue (the device reads the framebuffer
// through the backing entries, which point at the kernel-owned fb pages) and
// publishes the completion. Cache maintenance (dc cvac/civac) keeps the DMA
// buffers and the ring coherent with the device and the kernel
// (SCTLR_EL1.UCI is set).

#include "libc.h"
#include "user.h"
#include <gpud_proto.h>

#define CAP_TYPE_MMIO      7
#define CAP_TYPE_DMA_BUF   8
#define CAP_TYPE_SBUF      10
#define CAP_RIGHT_READ     0x01
#define CAP_RIGHT_WRITE    0x02

#define VIRTQ_SIZE         64

#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D      0x0101
#define VIRTIO_GPU_CMD_SET_SCANOUT             0x0103
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH          0x0104
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D     0x0105
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106
#define VIRTIO_GPU_CMD_UPDATE_CURSOR           0x0300
#define VIRTIO_GPU_CMD_MOVE_CURSOR             0x0301

#define VIRTIO_GPU_RESP_OK_NODATA              0x1100
#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM       1
#define VIRTIO_GPU_CTRL_HDR_SIZE               24

#define VSTAT_RESET        0x00
#define VSTAT_ACK          0x01
#define VSTAT_DRIVER       0x03
#define VSTAT_FEATURES_OK  0x0B
#define VSTAT_DRIVER_OK    0x0F

typedef struct __attribute__((packed)) {
    uint32_t type; uint32_t flags;
    uint64_t fence_id; uint32_t ctx_id; uint32_t padding;
} virtio_gpu_ctrl_hdr_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id; uint32_t format;
    uint32_t width; uint32_t height;
} virtio_gpu_resource_create_2d_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id; uint32_t nr_entries;
} virtio_gpu_resource_attach_backing_t;

typedef struct __attribute__((packed)) {
    uint64_t addr; uint32_t length; uint32_t padding;
} virtio_gpu_mem_entry_t;

typedef struct __attribute__((packed)) {
    uint32_t x, y, width, height;
} virtio_gpu_rect_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint32_t scanout_id; uint32_t resource_id;
} virtio_gpu_set_scanout_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint64_t offset; uint32_t resource_id; uint32_t padding;
} virtio_gpu_transfer_to_host_2d_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint32_t resource_id; uint32_t padding;
} virtio_gpu_resource_flush_t;

typedef struct __attribute__((packed)) {
    uint32_t x, y;
} virtio_gpu_cursor_pos_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_cursor_pos_t pos;
    uint32_t resource_id;
    uint32_t hot_x, hot_y;
    uint32_t padding;
} virtio_gpu_update_cursor_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_cursor_pos_t pos;
} virtio_gpu_move_cursor_t;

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
} gpud_io_t;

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
#define DMA_DESC_OFF    0x0000
#define DMA_AVAIL_OFF   0x1000
#define DMA_USED_OFF    0x2000
#define DMA_CMD_OFF     0x3000
#define DMA_RESP_OFF    0x4000
#define DMA_ENTRIES_OFF 0x5000

// Cursor-queue region, placed after the backing entries (its offset is the
// runtime PAGE_ROUND(DMA_ENTRIES_OFF + entries_bytes)). The cursor commands
// are fire-and-forget (no device response), so they run on the dedicated
// cursor queue (index 1) to avoid corrupting the control queue's used-ring
// tracking.
#define CURS_DESC_OFF   0x000
#define CURS_AVAIL_OFF  0x400
#define CURS_USED_OFF   0x800
#define CURS_CMD_OFF    0x1000
#define CURS_RING_SIZE  0x2000

#define BAR_VA      ((void *)0x0000000070000000ULL)
#define DMA_VA      ((void *)0x0000000061000000ULL)
#define RING_VA     ((void *)0x0000000062000000ULL)
#define PAGE_ROUND(x) (((x) + 0xFFF) & ~0xFFFull)
#define PAGE_SIZE    4096

static void dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static void sleep_ms(unsigned ms) {
    posix_timespec_t ts;
    ts.tv_sec = (posix_time_t)(ms / 1000u);
    ts.tv_nsec = (int64_t)(ms % 1000u) * 1000000LL;
    (void)nanosleep(&ts, 0);
}



static void cache_invalidate(void *addr, uint64_t len) {
    // dc civac (clean + invalidate): at EL0 only DC CVAU/CVAC/CIVAC are
    // accessible (gated by SCTLR_EL1.UCI); DC IVAC is privileged.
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
static uint8_t io_read8(gpud_io_t *io, uint32_t off) {
    return *(volatile uint8_t *)(io->common + off);
}
static uint16_t io_read16(gpud_io_t *io, uint32_t off) {
    return *(volatile uint16_t *)(io->common + off);
}
static uint32_t io_read32(gpud_io_t *io, uint32_t off) {
    return *(volatile uint32_t *)(io->common + off);
}
static void io_write8(gpud_io_t *io, uint32_t off, uint8_t v) {
    *(volatile uint8_t *)(io->common + off) = v; dsb_sy();
}
static void io_write16(gpud_io_t *io, uint32_t off, uint16_t v) {
    *(volatile uint16_t *)(io->common + off) = v; dsb_sy();
}
static void io_write32(gpud_io_t *io, uint32_t off, uint32_t v) {
    *(volatile uint32_t *)(io->common + off) = v; dsb_sy();
}
static void queue_notify(gpud_io_t *io, vq_t *vq) {
    volatile uint16_t *notify = (volatile uint16_t *)(io->notify +
        (uint64_t)vq->notify_off * io->notify_mult);
    *notify = vq->queue_index;
    dsb_sy();
}

static vq_t vq;
static vq_t vq_cur;   // cursor queue (index 1), fire-and-forget commands
static gpud_io_t io;
static uint8_t *g_cmd_buf = 0, *g_resp_buf = 0, *g_entries = 0;
static uint8_t *g_dma = 0;
static uint64_t g_dma_pa = 0;
static uint32_t g_resource_id = 1;
static uint32_t g_cursor_resource_id = 2;
static uint16_t g_last_used = 0;
static gpud_ctrl_t g_ctrl;
static uint64_t g_fb_pa = 0;   // framebuffer PA resolved from the swapchain cap
static uint8_t *g_cur_cmd = 0; // cursor command buffer (DMA region)
static uint64_t g_curs_off = 0;// cursor-queue region offset in the DMA region
static int g_cur_ready = 0;    // cursor queue + resource set up successfully

static int wait_response(uint32_t resp_len) {
    uint64_t timeout = 20000000;
    uint16_t used_idx = g_last_used;
    while (timeout > 0) {
        cache_invalidate(vq.used, sizeof(vq_used_t));
        used_idx = vq.used->idx;
        if (used_idx != g_last_used) break;
        timeout--;
    }
    if (timeout == 0) {
        dlog("[gpud] command timeout\n");
        return 0;
    }
    uint16_t slot = (uint16_t)((uint16_t)(used_idx - 1) % vq.queue_size);
    uint32_t id = vq.used->ring[slot].id;
    uint32_t len = vq.used->ring[slot].len;
    uint16_t pending = (uint16_t)(used_idx - g_last_used);
    if (vq.queue_size < 3 || vq.queue_size > 64 ||
        pending != 1 || id != 0 ||
        resp_len < VIRTIO_GPU_CTRL_HDR_SIZE || len != VIRTIO_GPU_CTRL_HDR_SIZE) {
        dlog("[gpud] invalid command completion\n");
        return 0;
    }
    g_last_used = used_idx;
    cache_invalidate(g_resp_buf, resp_len);
    return 1;
}

static int send2(void *cmd, uint32_t cmd_len, uint32_t resp_len) {
    if (!cmd || cmd_len == 0 || cmd_len > PAGE_SIZE ||
        resp_len < VIRTIO_GPU_CTRL_HDR_SIZE || resp_len > PAGE_SIZE)
        return 0;

    cache_clean(cmd, cmd_len);
    vq.desc[0].addr  = g_dma_pa + DMA_CMD_OFF;
    vq.desc[0].len   = cmd_len;
    vq.desc[0].flags = 0x01;        // NEXT
    vq.desc[0].next  = 1;
    vq.desc[1].addr  = g_dma_pa + DMA_RESP_OFF;
    vq.desc[1].len   = resp_len;
    vq.desc[1].flags = 0x02;        // WRITE
    vq.desc[1].next  = 0;
    cache_clean(vq.desc, sizeof(vq_desc_t) * vq.queue_size);

    uint16_t aidx = vq.avail->idx;
    vq.avail->ring[aidx % vq.queue_size] = 0;
    dsb_sy();
    vq.avail->idx = aidx + 1;
    cache_clean(vq.avail, sizeof(vq_avail_t));
    queue_notify(&io, &vq);
    return wait_response(resp_len);
}

static int send3(void *cmd, uint32_t cmd_len,
                 void *payload, uint32_t payload_len, uint32_t resp_len) {
    if (!cmd || !payload || cmd_len == 0 || cmd_len > PAGE_SIZE ||
        payload_len == 0 || vq.queue_size < 3 ||
        resp_len < VIRTIO_GPU_CTRL_HDR_SIZE || resp_len > PAGE_SIZE)
        return 0;

    cache_clean(cmd, cmd_len);
    cache_clean(payload, payload_len);
    vq.desc[0].addr  = g_dma_pa + DMA_CMD_OFF;
    vq.desc[0].len   = cmd_len;
    vq.desc[0].flags = 0x01;
    vq.desc[0].next  = 1;
    vq.desc[1].addr  = g_dma_pa + DMA_ENTRIES_OFF;
    vq.desc[1].len   = payload_len;
    vq.desc[1].flags = 0x01;
    vq.desc[1].next  = 2;
    vq.desc[2].addr  = g_dma_pa + DMA_RESP_OFF;
    vq.desc[2].len   = resp_len;
    vq.desc[2].flags = 0x02;
    vq.desc[2].next  = 0;
    cache_clean(vq.desc, sizeof(vq_desc_t) * vq.queue_size);

    uint16_t aidx = vq.avail->idx;
    vq.avail->ring[aidx % vq.queue_size] = 0;
    dsb_sy();
    vq.avail->idx = aidx + 1;
    cache_clean(vq.avail, sizeof(vq_avail_t));
    queue_notify(&io, &vq);
    return wait_response(resp_len);
}

static int resp_ok(void) {
    virtio_gpu_ctrl_hdr_t *hdr = (virtio_gpu_ctrl_hdr_t *)g_resp_buf;
    return hdr->type == VIRTIO_GPU_RESP_OK_NODATA;
}

static int gpu_attach_resource(void) {
    uint32_t w = g_ctrl.fb_w, h = g_ctrl.fb_h;
    uint32_t fb_pages = g_ctrl.fb_pages;

    virtio_gpu_resource_create_2d_t *rc =
        (virtio_gpu_resource_create_2d_t *)g_cmd_buf;
    for (int i = 0; i < 4096; i++) g_cmd_buf[i] = 0;
    rc->hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
    rc->resource_id = g_resource_id;
    rc->format = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
    rc->width = w; rc->height = h;
    if (!send2(rc, sizeof(*rc), 24) || !resp_ok()) {
        dlog("[gpud] RESOURCE_CREATE_2D failed\n");
        return 0;
    }

    virtio_gpu_resource_attach_backing_t *ab =
        (virtio_gpu_resource_attach_backing_t *)g_cmd_buf;
    for (int i = 0; i < 4096; i++) g_cmd_buf[i] = 0;
    ab->hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
    ab->resource_id = g_resource_id;
    ab->nr_entries = fb_pages;
    virtio_gpu_mem_entry_t *me = (virtio_gpu_mem_entry_t *)g_entries;
    for (uint32_t i = 0; i < fb_pages; i++) {
        me[i].addr = g_fb_pa + (uint64_t)i * 4096;
        me[i].length = 4096;
        me[i].padding = 0;
    }
    if (!send3(ab, sizeof(*ab), g_entries, fb_pages * 16, 24) || !resp_ok()) {
        dlog("[gpud] ATTACH_BACKING failed\n");
        return 0;
    }

    virtio_gpu_set_scanout_t *ss =
        (virtio_gpu_set_scanout_t *)g_cmd_buf;
    for (int i = 0; i < 4096; i++) g_cmd_buf[i] = 0;
    ss->hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
    ss->r.x = 0; ss->r.y = 0; ss->r.width = w; ss->r.height = h;
    ss->scanout_id = 0;
    ss->resource_id = g_resource_id;
    if (!send2(ss, sizeof(*ss), 24) || !resp_ok()) {
        dlog("[gpud] SET_SCANOUT failed\n");
        return 0;
    }
    dlog("[gpud] resource attached, scanout set\n");
    return 1;
}

static int gpu_flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    virtio_gpu_transfer_to_host_2d_t *tr =
        (virtio_gpu_transfer_to_host_2d_t *)g_cmd_buf;
    for (int i = 0; i < 4096; i++) g_cmd_buf[i] = 0;
    tr->hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    tr->r.x = x; tr->r.y = y; tr->r.width = w; tr->r.height = h;
    tr->offset = ((uint64_t)y * g_ctrl.fb_w + x) * 4;
    tr->resource_id = g_resource_id;
    if (!send2(tr, sizeof(*tr), 24) || !resp_ok()) return 0;

    virtio_gpu_resource_flush_t *fl =
        (virtio_gpu_resource_flush_t *)g_cmd_buf;
    for (int i = 0; i < 4096; i++) g_cmd_buf[i] = 0;
    fl->hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
    fl->r.x = x; fl->r.y = y; fl->r.width = w; fl->r.height = h;
    fl->resource_id = g_resource_id;
    if (!send2(fl, sizeof(*fl), 24) || !resp_ok()) return 0;
    return 1;
}

// ---------------------------------------------------------------------------
// Atomic KMS present (GPUD_REQ_KMS): scan out a compositor-owned buffer. The
// compositor assigns a resource id per WSI image (1..N) and reuses it across
// frames; gpud keeps a (resource_id -> device resource, fb_pa) cache so the
// resource is created once and re-scanned out on later presents. The boot
// framebuffer (g_resource_id) is reused when fb_pa is 0 or the kernel fb.
// ---------------------------------------------------------------------------
#define KMS_MAX_RESOURCES 8
typedef struct {
    uint64_t fb_pa;
    uint32_t w, h, stride;
    uint32_t dev_resource_id;   // 0 = not created yet
} kms_resource_t;
static kms_resource_t g_kms_res[KMS_MAX_RESOURCES];

// Create the virtio-gpu resource for one KMS image (id 3 + (resid-1)) backed
// by fb_pa, and cache it. Returns 0 on failure.
static int kms_create_resource(uint32_t resid, uint64_t fb_pa,
                               uint32_t w, uint32_t h, uint32_t stride) {
    if (resid == 0 || resid > KMS_MAX_RESOURCES) return 0;
    uint32_t dev_rid = 3 + (resid - 1);
    virtio_gpu_resource_create_2d_t *rc =
        (virtio_gpu_resource_create_2d_t *)g_cmd_buf;
    for (int i = 0; i < 4096; i++) g_cmd_buf[i] = 0;
    rc->hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
    rc->resource_id = dev_rid;
    rc->format = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
    rc->width = w; rc->height = h;
    if (!send2(rc, sizeof(*rc), 24) || !resp_ok()) return 0;

    uint32_t pages = (h * stride + 4095) / 4096;
    if (pages == 0 || pages > 4096) return 0;
    virtio_gpu_resource_attach_backing_t *ab =
        (virtio_gpu_resource_attach_backing_t *)g_cmd_buf;
    for (int i = 0; i < 4096; i++) g_cmd_buf[i] = 0;
    ab->hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
    ab->resource_id = dev_rid;
    ab->nr_entries = pages;
    virtio_gpu_mem_entry_t *me = (virtio_gpu_mem_entry_t *)g_entries;
    for (uint32_t i = 0; i < pages; i++) {
        me[i].addr = fb_pa + (uint64_t)i * 4096;
        me[i].length = 4096;
        me[i].padding = 0;
    }
    if (!send3(ab, sizeof(*ab), g_entries, pages * 16, 24) || !resp_ok())
        return 0;

    kms_resource_t *kr = &g_kms_res[resid - 1];
    kr->fb_pa = fb_pa; kr->w = w; kr->h = h; kr->stride = stride;
    kr->dev_resource_id = dev_rid;
    return 1;
}

static int kms_set_scanout(uint32_t dev_rid, uint32_t w, uint32_t h) {
    virtio_gpu_set_scanout_t *ss = (virtio_gpu_set_scanout_t *)g_cmd_buf;
    for (int i = 0; i < 4096; i++) g_cmd_buf[i] = 0;
    ss->hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
    ss->r.x = 0; ss->r.y = 0; ss->r.width = w; ss->r.height = h;
    ss->scanout_id = 0;
    ss->resource_id = dev_rid;
    if (!send2(ss, sizeof(*ss), 24) || !resp_ok()) return 0;
    return 1;
}

static int kms_flush_rect(uint32_t dev_rid, uint32_t stride,
                          uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    virtio_gpu_transfer_to_host_2d_t *tr =
        (virtio_gpu_transfer_to_host_2d_t *)g_cmd_buf;
    for (int i = 0; i < 4096; i++) g_cmd_buf[i] = 0;
    tr->hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    tr->r.x = x; tr->r.y = y; tr->r.width = w; tr->r.height = h;
    tr->offset = ((uint64_t)y * stride + x) * 4;
    tr->resource_id = dev_rid;
    if (!send2(tr, sizeof(*tr), 24) || !resp_ok()) return 0;

    virtio_gpu_resource_flush_t *fl =
        (virtio_gpu_resource_flush_t *)g_cmd_buf;
    for (int i = 0; i < 4096; i++) g_cmd_buf[i] = 0;
    fl->hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
    fl->r.x = x; fl->r.y = y; fl->r.width = w; fl->r.height = h;
    fl->resource_id = dev_rid;
    if (!send2(fl, sizeof(*fl), 24) || !resp_ok()) return 0;
    return 1;
}

static int gpu_kms_present(uint32_t resid, uint64_t fb_pa, uint32_t w,
                           uint32_t h, uint32_t stride,
                           uint32_t x, uint32_t y, uint32_t dw, uint32_t dh) {
    uint32_t dev_rid;
    if (fb_pa == 0 || fb_pa == g_ctrl.fb_pa) {
        // The kernel framebuffer: reuse the boot resource.
        dev_rid = g_resource_id;
        w = g_ctrl.fb_w; h = g_ctrl.fb_h;
    } else {
        if (resid == 0 || resid > KMS_MAX_RESOURCES) return 0;
        kms_resource_t *kr = &g_kms_res[resid - 1];
        if (kr->dev_resource_id == 0 || kr->fb_pa != fb_pa) {
            if (!kms_create_resource(resid, fb_pa, w, h, stride)) return 0;
        }
        dev_rid = kr->dev_resource_id;
    }
    if (!kms_set_scanout(dev_rid, w, h)) return 0;
    if (dw == 0 || dh == 0) { dw = w; dh = h; }   // default: full frame
    if (!kms_flush_rect(dev_rid, stride ? stride : w * 4, x, y, dw, dh))
        return 0;
    return 1;
}

// ---------------------------------------------------------------------------
// Hardware cursor (gated: the kernel only sends GPUD_REQ_CURSOR when the GUI
// enables the hardware cursor with `hwcursor on`). The cursor commands are
// fire-and-forget (no device response), so they are posted to the dedicated
// cursor queue (index 1) and never touch the control queue's used-ring
// tracking. The cursor resource is created/attached/transferred on the control
// queue (with responses) and then driven by UPDATE_CURSOR on the cursor queue.
// ---------------------------------------------------------------------------

// Fire-and-forget command on the cursor queue. The command buffer is a small
// 8-slot ring so consecutive cursor updates cannot overwrite a command the
// device has not yet read (commands are consumed in queue order).
static void send_cursor_nf(void *cmd, uint32_t cmd_len) {
    if (!cmd || cmd_len == 0 || cmd_len > 64 || !g_cur_cmd) return;
    static uint32_t slot = 0;
    slot = (slot + 1) & 7;
    uint8_t *dst = g_cur_cmd + slot * 64;
    for (uint32_t i = 0; i < cmd_len; i++) dst[i] = ((uint8_t *)cmd)[i];
    cache_clean(dst, 64);
    vq_cur.desc[0].addr  = g_dma_pa + (uint64_t)(dst - g_dma);
    vq_cur.desc[0].len   = cmd_len;
    vq_cur.desc[0].flags = 0;   // no NEXT, no WRITE (no response)
    vq_cur.desc[0].next  = 0;
    cache_clean(vq_cur.desc, sizeof(vq_desc_t) * vq_cur.queue_size);
    uint16_t aidx = vq_cur.avail->idx;
    vq_cur.avail->ring[aidx % vq_cur.queue_size] = 0;
    dsb_sy();
    vq_cur.avail->idx = aidx + 1;
    cache_clean(vq_cur.avail, sizeof(vq_avail_t));
    queue_notify(&io, &vq_cur);
}

// Position the hardware cursor (UPDATE_CURSOR also (re)binds the resource and
// hotspot). hide != 0 parks the plane off-screen so the software cursor can
// take over without a stale hardware cursor ghost.
static void cursor_update(uint32_t x, uint32_t y, int hide) {
    virtio_gpu_update_cursor_t u;
    for (int i = 0; i < (int)sizeof(u); i++) ((uint8_t *)&u)[i] = 0;
    u.hdr.type = VIRTIO_GPU_CMD_UPDATE_CURSOR;
    u.pos.x = hide ? 0xFFFFFFu : x;
    u.pos.y = hide ? 0xFFFFFFu : y;
    u.resource_id = g_cursor_resource_id;
    u.hot_x = g_ctrl.cursor_hot_x;
    u.hot_y = g_ctrl.cursor_hot_y;
    send_cursor_nf(&u, sizeof(u));
}

// Create + attach + transfer the cursor resource backing (control queue).
static int gpu_cursor_resource_setup(void) {
    uint32_t w = g_ctrl.cursor_w, h = g_ctrl.cursor_h;
    if (!w || !h || !g_ctrl.cursor_pa) return 0;
    uint32_t pages = ((uint32_t)w * h * 4 + 4095) / 4096;
    if (pages == 0) pages = 1;

    virtio_gpu_resource_create_2d_t *rc =
        (virtio_gpu_resource_create_2d_t *)g_cmd_buf;
    for (int i = 0; i < 4096; i++) g_cmd_buf[i] = 0;
    rc->hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
    rc->resource_id = g_cursor_resource_id;
    rc->format = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
    rc->width = w; rc->height = h;
    if (!send2(rc, sizeof(*rc), 24) || !resp_ok()) return 0;

    virtio_gpu_resource_attach_backing_t *ab =
        (virtio_gpu_resource_attach_backing_t *)g_cmd_buf;
    for (int i = 0; i < 4096; i++) g_cmd_buf[i] = 0;
    ab->hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
    ab->resource_id = g_cursor_resource_id;
    ab->nr_entries = pages;
    virtio_gpu_mem_entry_t *me = (virtio_gpu_mem_entry_t *)g_entries;
    for (uint32_t i = 0; i < pages; i++) {
        me[i].addr = g_ctrl.cursor_pa + (uint64_t)i * 4096;
        me[i].length = 4096;
        me[i].padding = 0;
    }
    if (!send3(ab, sizeof(*ab), g_entries, pages * 16, 24) || !resp_ok())
        return 0;

    virtio_gpu_transfer_to_host_2d_t *tr =
        (virtio_gpu_transfer_to_host_2d_t *)g_cmd_buf;
    for (int i = 0; i < 4096; i++) g_cmd_buf[i] = 0;
    tr->hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    tr->r.x = 0; tr->r.y = 0; tr->r.width = w; tr->r.height = h;
    tr->offset = 0;
    tr->resource_id = g_cursor_resource_id;
    if (!send2(tr, sizeof(*tr), 24) || !resp_ok()) return 0;
    return 1;
}

// Set up the dedicated cursor queue (index 1). Cursor commands are fire-and-
// forget, so they must not share the control queue's response tracking.
static int setup_cursor_queue(void) {
    vq_cur.queue_index = 1;
    vq_cur.queue_size = VIRTQ_SIZE;
    vq_cur.desc  = (vq_desc_t  *)(g_dma + g_curs_off + CURS_DESC_OFF);
    vq_cur.avail = (vq_avail_t *)(g_dma + g_curs_off + CURS_AVAIL_OFF);
    vq_cur.used  = (vq_used_t  *)(g_dma + g_curs_off + CURS_USED_OFF);
    vq_cur.desc_phys  = g_dma_pa + g_curs_off + CURS_DESC_OFF;
    vq_cur.avail_phys = g_dma_pa + g_curs_off + CURS_AVAIL_OFF;
    vq_cur.used_phys  = g_dma_pa + g_curs_off + CURS_USED_OFF;
    for (int i = 0; i < VIRTQ_SIZE; i++) {
        vq_cur.desc[i].addr = 0; vq_cur.desc[i].len = 0;
        vq_cur.desc[i].flags = 0; vq_cur.desc[i].next = 0;
    }
    vq_cur.avail->flags = 0; vq_cur.avail->idx = 0;
    vq_cur.used->flags = 0; vq_cur.used->idx = 0;

    io_write16(&io, C_Q_SELECT, 1);
    uint16_t cur_max = io_read16(&io, C_Q_SIZE);
    if (cur_max == 0) { dlog("[gpud] cursor queue max 0\n"); return 0; }
    if (cur_max < vq_cur.queue_size) vq_cur.queue_size = cur_max;
    if (vq_cur.queue_size < 3) { dlog("[gpud] cursor queue too small\n"); return 0; }
    io_write16(&io, C_Q_SIZE, vq_cur.queue_size);
    io_write16(&io, C_Q_MSIX, 0);
    io_write32(&io, C_Q_DESC,    (uint32_t)vq_cur.desc_phys);
    io_write32(&io, C_Q_DESC+4,  (uint32_t)(vq_cur.desc_phys >> 32));
    io_write32(&io, C_Q_DRIVER,  (uint32_t)vq_cur.avail_phys);
    io_write32(&io, C_Q_DRIVER+4,(uint32_t)(vq_cur.avail_phys >> 32));
    io_write32(&io, C_Q_DEVICE,  (uint32_t)vq_cur.used_phys);
    io_write32(&io, C_Q_DEVICE+4,(uint32_t)(vq_cur.used_phys >> 32));
    vq_cur.notify_off = io_read16(&io, C_Q_NOFF);
    io_write16(&io, C_Q_ENABLE, 1);
    cache_invalidate(vq_cur.used, sizeof(vq_used_t));
    return 1;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;

    if (gpu_ctrl_get(&g_ctrl, sizeof(g_ctrl)) != (long)sizeof(g_ctrl)) {
        dlog("[gpud] gpu_ctrl_get failed\n");
        return 1;
    }
    if (g_ctrl.magic != GPUD_CTRL_MAGIC || !g_ctrl.fb_pa ||
        g_ctrl.fb_w == 0 || g_ctrl.fb_h == 0 || g_ctrl.fb_buffers == 0) {
        dlog("[gpud] bad control block\n");
        return 1;
    }
    dlog("[gpud] fb VMO: ");
    dlog(g_ctrl.fb_attr == 0 ? "Normal-WB" :
         g_ctrl.fb_attr == 1 ? "Device-nGnRnE" : "Normal-NC");
    dlog((g_ctrl.fb_flags & 1) ? " DMA-coherent" : "");
    dlog((g_ctrl.fb_flags & 2) ? " cacheable\n" : "\n");

    // Capability-mediated zero-copy swapchain: the framebuffer is a bounded
    // CAP_TYPE_DMA_BUF the kernel minted into our CSpace. Resolve its physical
    // address with SYS_CAP_PA (the capability is the only authority — the
    // control block's fb_pa is a boot-time record, not the backing source), so
    // the scanout backing is capability-derived rather than a trusted raw
    // address.
    int fb_cap = (int)cap_find_n(CAP_TYPE_DMA_BUF, 0);
    if (fb_cap < 0) {
        dlog("[gpud] no swapchain CAP_TYPE_DMA_BUF\n");
        return 1;
    }
    int64_t fb_pa = cap_pa((unsigned)fb_cap, 0,
                           (uint64_t)g_ctrl.fb_pages * 4096,
                           CAP_RIGHT_READ | CAP_RIGHT_WRITE);
    if (fb_pa < 0 || (uint64_t)fb_pa != g_ctrl.fb_pa) {
        dlog("[gpud] swapchain cap PA resolution failed\n");
        return 1;
    }
    g_fb_pa = (uint64_t)fb_pa;

    int cap = (int)cap_find(CAP_TYPE_MMIO);
    if (cap < 0) { dlog("[gpud] no CAP_TYPE_MMIO\n"); return 1; }
    if (dev_map((unsigned)cap, BAR_VA, 0, g_ctrl.bar_size,
                CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
        dlog("[gpud] dev_map BAR failed\n"); return 1;
    }
    io.common  = (uint8_t *)BAR_VA + g_ctrl.common_off;
    io.notify  = (uint8_t *)BAR_VA + g_ctrl.notify_off;
    io.isr     = (uint8_t *)BAR_VA + g_ctrl.isr_off;
    io.device  = (uint8_t *)BAR_VA + g_ctrl.device_off;
    io.notify_mult = g_ctrl.notify_mult;

    // DMA region: rings + cmd/resp + backing entries (fb_pages * 16 rounded to
    // a page) + the cursor-queue rings/cmd buffer.
    uint64_t entries_bytes = PAGE_ROUND((uint64_t)g_ctrl.fb_pages * 16);
    g_curs_off = PAGE_ROUND(DMA_ENTRIES_OFF + entries_bytes);
    uint64_t dma_size = PAGE_ROUND(g_curs_off + CURS_RING_SIZE);
    unsigned int dma_cap = 0;
    if (sbuf_create(dma_size, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                    &dma_cap) != 0) {
        dlog("[gpud] sbuf_create DMA failed\n"); return 1;
    }
    if (sbuf_map(dma_cap, DMA_VA, 0, dma_size,
                 CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
        dlog("[gpud] sbuf_map DMA failed\n"); return 1;
    }
    g_dma_pa = (uint64_t)sbuf_access(dma_cap, 0, dma_size,
                                     CAP_RIGHT_READ | CAP_RIGHT_WRITE);
    if ((int64_t)g_dma_pa < 0) {
        dlog("[gpud] sbuf_access DMA failed\n"); return 1;
    }
    g_dma = (uint8_t *)DMA_VA;
    g_cmd_buf  = g_dma + DMA_CMD_OFF;
    g_resp_buf = g_dma + DMA_RESP_OFF;
    g_entries  = g_dma + DMA_ENTRIES_OFF;
    g_cur_cmd  = g_dma + g_curs_off + CURS_CMD_OFF;
    for (int i = 0; i < 4096; i++) { g_cmd_buf[i] = 0; g_resp_buf[i] = 0; }

    // Reset + acknowledge device.
    io_write8(&io, 0x14, VSTAT_RESET);
    io_write8(&io, 0x14, VSTAT_ACK);
    io_write8(&io, 0x14, VSTAT_DRIVER);

    io_write32(&io, 0x00, 0);
    uint64_t dev_feat = io_read32(&io, 0x04);
    io_write32(&io, 0x00, 1);
    dev_feat |= ((uint64_t)io_read32(&io, 0x04) << 32);
    if (!(dev_feat & VIRTIO_F_VERSION_1)) {
        dlog("[gpud] VERSION_1 not offered\n"); return 1;
    }
    uint64_t accept = (VIRTIO_F_VERSION_1 |
                       VIRTIO_F_ACCESS_PLATFORM) & dev_feat;
    io_write32(&io, 0x08, 0);
    io_write32(&io, 0x0c, (uint32_t)accept);
    io_write32(&io, 0x08, 1);
    io_write32(&io, 0x0c, (uint32_t)(accept >> 32));
    io_write8(&io, 0x14, VSTAT_FEATURES_OK);
    if ((io_read8(&io, 0x14) & 0x08) == 0) {
        dlog("[gpud] FEATURES_OK not set\n"); return 1;
    }

    // Set up the control queue.
    vq.queue_index = 0;
    vq.queue_size = VIRTQ_SIZE;
    vq.desc  = (vq_desc_t  *)(g_dma + DMA_DESC_OFF);
    vq.avail = (vq_avail_t *)(g_dma + DMA_AVAIL_OFF);
    vq.used  = (vq_used_t  *)(g_dma + DMA_USED_OFF);
    vq.desc_phys  = g_dma_pa + DMA_DESC_OFF;
    vq.avail_phys = g_dma_pa + DMA_AVAIL_OFF;
    vq.used_phys  = g_dma_pa + DMA_USED_OFF;
    for (int i = 0; i < VIRTQ_SIZE; i++) {
        vq.desc[i].addr = 0; vq.desc[i].len = 0;
        vq.desc[i].flags = 0; vq.desc[i].next = 0;
    }
    vq.avail->flags = 0; vq.avail->idx = 0;
    vq.used->flags = 0; vq.used->idx = 0;

    io_write16(&io, C_Q_SELECT, 0);
    uint16_t max_size = io_read16(&io, C_Q_SIZE);
    if (max_size == 0) { dlog("[gpud] queue max 0\n"); return 1; }
    if (max_size < vq.queue_size) vq.queue_size = max_size;
    if (vq.queue_size < 3) { dlog("[gpud] queue too small\n"); return 1; }

    io_write16(&io, C_Q_SIZE, vq.queue_size);
    io_write16(&io, C_Q_MSIX, 0);
    io_write32(&io, C_Q_DESC,    (uint32_t)vq.desc_phys);
    io_write32(&io, C_Q_DESC+4,  (uint32_t)(vq.desc_phys >> 32));
    io_write32(&io, C_Q_DRIVER,  (uint32_t)vq.avail_phys);
    io_write32(&io, C_Q_DRIVER+4,(uint32_t)(vq.avail_phys >> 32));
    io_write32(&io, C_Q_DEVICE,  (uint32_t)vq.used_phys);
    io_write32(&io, C_Q_DEVICE+4,(uint32_t)(vq.used_phys >> 32));
    vq.notify_off = io_read16(&io, C_Q_NOFF);
    io_write16(&io, C_Q_ENABLE, 1);

    io_write8(&io, 0x14, VSTAT_DRIVER_OK);
    if ((io_read8(&io, 0x14) & 0x04) == 0) {
        dlog("[gpud] DRIVER_OK not set\n"); return 1;
    }
    cache_invalidate(vq.used, sizeof(vq_used_t));
    g_last_used = vq.used->idx;

    if (!gpu_attach_resource()) {
        dlog("[gpud] attach failed\n"); return 1;
    }

    // Create and register the flush channel.
    unsigned int ring_cap = 0;
    if (sbuf_create(PAGE_ROUND(sizeof(gpud_ring_t)),
                    CAP_RIGHT_READ | CAP_RIGHT_WRITE, &ring_cap) != 0) {
        dlog("[gpud] sbuf_create ring failed\n"); return 1;
    }
    if (sbuf_map(ring_cap, RING_VA, 0, PAGE_ROUND(sizeof(gpud_ring_t)),
                 CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
        dlog("[gpud] sbuf_map ring failed\n"); return 1;
    }
    int64_t ring_pa = sbuf_access(ring_cap, 0, PAGE_ROUND(sizeof(gpud_ring_t)),
                                  CAP_RIGHT_READ | CAP_RIGHT_WRITE);
    if (ring_pa < 0) { dlog("[gpud] sbuf_access ring failed\n"); return 1; }
    gpud_ring_t *ring = (gpud_ring_t *)RING_VA;
    ring->magic = GPUD_RING_MAGIC;
    ring->state = 0;
    ring->req_idx = ring->resp_idx = 0;
    ring->type = 0; ring->x = ring->y = ring->w = ring->h = 0;
    ring->status = 0; ring->crash_req = 0;
    cache_clean(ring, sizeof(gpud_ring_t));

    if (gpu_ring_register((unsigned long)ring_pa) != 0) {
        dlog("[gpud] gpu_ring_register failed\n"); return 1;
    }

    // Hardware cursor (gated, off by default in the kernel): set up the
    // dedicated cursor queue and the cursor resource backing so the GUI can
    // move the virtio-gpu cursor plane with `hwcursor on`. Non-fatal: if the
    // device has no cursor queue or the resource setup fails, gpud keeps
    // running with the software cursor (cursor requests report IOERR).
    if (setup_cursor_queue() && gpu_cursor_resource_setup()) {
        g_cur_ready = 1;
        cursor_update(0, 0, 1);   // park off-screen until the GUI enables it
        dlog("[gpud] hardware cursor ready (queue 1)\n");
    } else {
        g_cur_ready = 0;
        dlog("[gpud] hardware cursor unavailable (software cursor)\n");
    }

    ring->state = 1;
    cache_clean(ring, sizeof(gpud_ring_t));
    dlog("BRAINIX_GPUD_RUNNING\n");

    int logged_flush = 0;
    int logged_kms = 0;
    for (;;) {
        cache_invalidate(ring, sizeof(gpud_ring_t));
        // Supervisor crash test: when the kernel arms crash_req, self-fault to
        // prove a faulting EL0 driver is isolated and restarted with the same
        // bounded authority (the reincarnation cycle).
        if (ring->crash_req) {
            volatile int *bad = (int *)0x1000;   // unmapped user address
            *bad = 1;
            return 1;                            // unreachable if isolated
        }
        uint64_t req = ring->req_idx;
        uint64_t resp = ring->resp_idx;
        if (req == resp) { sleep_ms(1); continue; }
        uint32_t status = 0;
        if (ring->type == GPUD_REQ_CURSOR) {
            if (!g_cur_ready) {
                status = 1;   // IOERR: hardware cursor not available
            } else {
                uint32_t cx = ring->x, cy = ring->y;
                int hide = ring->w != 0;
                cursor_update(cx, cy, hide);
            }
        } else if (ring->type == GPUD_REQ_KMS) {
            if (!gpu_kms_present(ring->kms_resource_id, ring->kms_fb_pa,
                                 ring->kms_fb_w, ring->kms_fb_h,
                                 ring->kms_fb_stride,
                                 ring->x, ring->y, ring->w, ring->h)) {
                status = 1;
            } else if (!logged_kms) {
                dlog("BRAINIX_GPUD_KMS_OK\n");
                logged_kms = 1;
            }
        } else if (ring->type != GPUD_REQ_FLUSH) {
            status = 1;   // IOERR
        } else {
            uint32_t x = ring->x, y = ring->y, w = ring->w, h = ring->h;
            if (!gpu_flush_rect(x, y, w, h)) {
                status = 1;
                if (!logged_flush) { dlog("BRAINIX_GPUD_FLUSH_FAIL\n"); logged_flush = 1; }
            } else if (!logged_flush) {
                dlog("BRAINIX_GPUD_FLUSH_OK\n");
                logged_flush = 1;
            }
        }
        ring->status = status;
        ring->resp_idx = resp + 1;
        cache_clean(ring, sizeof(gpud_ring_t));
    }
}
