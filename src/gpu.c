// BrainixKernel — gpu.c
//
// Kernel side of the EL0 virtio-gpu driver (gpud). The kernel no longer drives
// the device: it probes PCI at boot to find the virtio-gpu BAR and its virtio
// region offsets, assigns the BAR, allocates the framebuffer, mints a bounded
// CAP_TYPE_MMIO over the BAR for the gpud task, fills a write-once gpud_ctrl_t
// (BAR PA + offsets + kernel-owned framebuffer PA/geometry), and hands it to
// gpud through SYS_GPU_CTRL_GET. gpud maps the BAR, attaches the framebuffer
// backing (the fb pages the kernel owns — resolved through the CAP_TYPE_DMA_BUF
// swapchain capability, see gpud_proto.h), and services flush requests on a
// gpud_ring_t it allocates and registers with SYS_GPU_RING_REGISTER; the kernel
// reaches it through PA_TO_KVA (all physical RAM is mapped in the high half,
// inner-shareable coherent with the user mapping).
//
// The GUI still draws into the kernel-owned framebuffer (g_fb). gpu_flush_rect
/// /gpu_flush cache-clean the dirty rows and post a flush request to the ring;
// gpud issues TRANSFER_TO_HOST_2D + RESOURCE_FLUSH on the device control queue
// (reading the framebuffer through the backing entries it attached) and
// publishes the completion. On gpud reincarnation only the ring swaps — the
// framebuffer is stable.

#include <stdint.h>
#include "gpu.h"
#include "pci.h"
#include "physmem.h"
#include "mmu.h"
#include "vmo.h"
#include "spinlock.h"
#include "kms_display.h"
#include "kms_proto.h"
#include "smmu.h"
#include "task.h"
#include "fb.h"

extern void uart_puts(const char *s);
extern void request_full_redraw(void);
extern void uart_puthex(uint64_t v);
extern void uart_putu(uint64_t v);
extern void panic(const char *msg);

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
// Flush channel (registered by gpud). Guarded by a spinlock so the GUI never
// races a gpud death/restart that changes the ring. A gpud instance owns the
// ring sbuf; on death it is detached here (service_on_task_exit ->
// gpu_ring_clear) before the task's CSpace (and the sbuf) is destroyed on reap,
// so a flush in flight never touches freed memory.
// ---------------------------------------------------------------------------
static spinlock_t g_ring_lock = SPINLOCK_INIT;
static gpud_ring_t *g_ring;       // KVA of the registered ring, or 0

// Write-once control block for the EL0 virtio-gpu driver (gpud). The kernel
// probes PCI and allocates the framebuffer before gpud is created; gpud fetches
// it through SYS_GPU_CTRL_GET.
gpud_ctrl_t g_gpud_ctrl;


// Kernel-owned framebuffer (the GUI draws here; gpud attaches it as backing).
// Formalized as a VMO so the memory type (MAIR attribute) and coherence
// contract (DMA-coherent: cache-clean before present) are part of the object,
// not a bare page pointer. gpud reads the attribute/flags from the control
// block so the device driver knows how to treat the swapchain buffer.
static vmo_t *g_fb_vmo = 0;
static uint32_t *g_fb = 0;
static uint32_t  g_fb_w = 0;
static uint32_t  g_fb_h = 0;

// The KMS backend below submits flushes; the function is defined further down.
static int gpu_submit_flush(int x, int y, int w, int h);

// ---------------------------------------------------------------------------
// Atomic KMS display (Roadmap 2.0). The kernel builds the KMS object graph for
// the virtio-gpu display at boot (kms_display_init) and exposes it to gpud
// through the kms_ctrl_t in the control block. The device backend below wraps
// the existing flush machinery so a KMS present is applied as a device flush;
// gpud will register its own backend (the virtio-gpu atomic apply) later.
// ---------------------------------------------------------------------------
static kms_display_t *g_display = 0;
static kms_ctrl_t g_kms_ctrl;

// The current present damage (set by gpu_flush_rect/gpu_flush before the KMS
// present commit; read by the KMS backend to apply the flush).
static int g_present_x, g_present_y, g_present_w, g_present_h;
static int g_present_valid;
// One-time KMS present smoke exercise (posted when the ring first becomes
// live, so headless CI exercises the GPUD_REQ_KMS path).
static int g_kms_smoke_done;

// KMS device backend (kernel side). test_atomic: the display model is always
// representable (gpud validates hardware). commit_atomic: a PAGE_FLIP present
// is applied as a device flush of the current damage; a modeset/state change
// is accepted (the frame is shown on the next present, so it does not need the
// ring to be live — gpud may not have registered it yet at boot).
static int kms_kern_test(kms_device_t *dev, kms_atomic_t *at) {
    (void)dev; (void)at;
    return 1;
}
static int kms_kern_commit(kms_device_t *dev, kms_atomic_t *at) {
    (void)dev;
    if (!(kms_atomic_flags(at) & KMS_ATOMIC_PAGE_FLIP)) return 1;
    if (g_present_valid && g_present_w > 0 && g_present_h > 0)
        return gpu_submit_flush(g_present_x, g_present_y,
                                g_present_w, g_present_h);
    return gpu_submit_flush(0, 0, (int)g_fb_w, (int)g_fb_h);
}
static const kms_device_ops_t kms_kern_ops = {
    .test_atomic = kms_kern_test,
    .commit_atomic = kms_kern_commit,
};

// Build the KMS display object graph and enable it. Called after the
// framebuffer is allocated and gpud's caps are known. The cursor plane is
// created (virtio-gpu has one) but only usable when the GUI enables the
// hardware cursor (`hwcursor on`); the software cursor remains the default.
int gpu_kms_init(void) {
    if (!g_fb_vmo) return 0;
    g_display = kms_display_init(&kms_kern_ops, 0, g_fb_w, g_fb_h, g_fb_w * 4,
                                 g_fb_vmo, 1);
    if (!g_display) {
        uart_puts("  [kms] display init FAILED\n");
        return 0;
    }
    kms_display_fill_ctrl(g_display, &g_kms_ctrl);
    g_gpud_ctrl.kms = g_kms_ctrl;
    uart_puts("  [kms] display: crtc=");
    uart_putu(g_kms_ctrl.crtc_id);
    uart_puts(" plane=");
    uart_putu(g_kms_ctrl.plane_id);
    uart_puts(" cursor=");
    uart_putu(g_kms_ctrl.cursor_plane_id);
    uart_puts(" conn=");
    uart_putu(g_kms_ctrl.conn_id);
    uart_puts(" fb=");
    uart_putu(g_kms_ctrl.fb_id);
    uart_puts(" mode=");
    uart_putu(g_kms_ctrl.mode_w);
    uart_puts("x");
    uart_putu(g_kms_ctrl.mode_h);
    uart_puts(" caps=");
    uart_putu(g_kms_ctrl.capabilities);
    uart_puts(" (atomic KMS)\n");
    return 1;
}

int gpu_init(uint64_t ecam_base) {
    gpud_ctrl_t *ctrl = &g_gpud_ctrl;
    int b, d, f;
    if (!pci_find_device(ecam_base, 0x1AF4, 0x1050, &b, &d, &f)) {
        uart_puts("  [gpu] virtio-gpu-pci (0x1050) not found\n");
        return 0;
    }
    uart_puts("  [gpu] found virtio-gpu-pci bus=");
    uart_putu((uint64_t)b);
    uart_puts(" dev=");
    uart_putu((uint64_t)d);
    uart_puts(" fn=");
    uart_putu((uint64_t)f);
    uart_puts("\n");

    uint32_t bar4 = pci_cfg_read32(ecam_base, b, d, f, 0x10 + 4 * 4);
    if ((bar4 & ~0xFull) == 0) {
        pci_assign_bar64(ecam_base, b, d, f, 4, 0x10000000ull);
        dsb_sy();
    }

    uint16_t cmd = pci_cfg_read16(ecam_base, b, d, f, 0x04);
    cmd |= 0x2 | 0x4;
    pci_cfg_write16(ecam_base, b, d, f, 0x04, cmd);

    uint64_t bar_pa = pci_bar_base(ecam_base, b, d, f, 4);
    ctrl->bar_pa = bar_pa;
    ctrl->bar_size = 0x4000;   // QEMU virtio-gpu-pci BAR window
    ctrl->common_off = 0;
    ctrl->notify_off = 0;
    ctrl->device_off = 0;
    ctrl->isr_off = 0;
    ctrl->notify_mult = 0;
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

    ctrl->magic = GPUD_CTRL_MAGIC;
    uart_puts("  [gpu] BAR pa=");
    uart_puthex(bar_pa);
    uart_puts(" common=");
    uart_putu(ctrl->common_off);
    uart_puts(" notify=");
    uart_putu(ctrl->notify_off);
    uart_puts("\n");
    return (have_common && have_notify && have_device);
}

uint32_t *gpu_create_framebuffer(uint32_t w, uint32_t h) {
    uint32_t fb_pages, entries_pages;
    if (!gpu_framebuffer_layout(w, h, &fb_pages, &entries_pages)) return 0;
    if (g_fb_vmo) vmo_unref(g_fb_vmo);
    g_fb_vmo = vmo_alloc_contig(fb_pages, VMO_ATTR_NORMAL_WB,
                                VMO_FLAG_DMA_COHERENT | VMO_FLAG_CACHEABLE);
    if (!g_fb_vmo) return 0;
    g_fb = (uint32_t *)PA_TO_KVA(g_fb_vmo->pa);
    g_fb_w = w;
    g_fb_h = h;
    g_gpud_ctrl.fb_pa = g_fb_vmo->pa;
    g_gpud_ctrl.fb_w = w;
    g_gpud_ctrl.fb_h = h;
    g_gpud_ctrl.fb_pages = fb_pages;
    g_gpud_ctrl.fb_buffers = 1;   // single-buffer capability swapchain
    g_gpud_ctrl.fb_attr = g_fb_vmo->attr;   // VMO_ATTR_NORMAL_WB (MAIR idx 0)
    g_gpud_ctrl.fb_flags = g_fb_vmo->flags; // DMA-coherent cacheable
    uart_puts("  [gpu] fb VMO: ");
    uart_puthex(g_fb_vmo->pa);
    uart_puts(" pages=");
    uart_putu((uint64_t)fb_pages);
    uart_puts(" attr=Normal-WB (MAIR idx ");
    uart_putu((uint64_t)g_fb_vmo->attr);
    uart_puts(") DMA-coherent\n");
    return g_fb;
}

int gpu_recover(void) { return 0; }   // recovery is gpud's job (reincarnation)

// ---- Kernel-side EL0 driver wiring ----

static task_t *g_gpud_task;

void gpu_set_driver_task(struct task *t) { g_gpud_task = t; }
struct task *gpu_driver_task(void) { return g_gpud_task; }

// Map the kernel-owned hardware-cursor bitmap into the GPU device's stage-2
// window. gpud attaches it as the virtio-gpu cursor resource backing, so the
// device must be able to DMA-read that page; otherwise the first cursor
// transfer is a stage-2 fault and the SMMU kills gpud. Idempotent, and called
// on every ring registration so a reincarnated gpud gets the window back.
void gpu_map_cursor_smmu(struct task *t) {
    if (!t || !smmu_present()) return;
    uint64_t pa = g_gpud_ctrl.cursor_pa;
    uint64_t len = (uint64_t)g_gpud_ctrl.cursor_w *
                   (uint64_t)g_gpud_ctrl.cursor_h * 4ull;
    if (!pa || !len) return;
    uint64_t base = pa & ~(PAGE_SIZE - 1ull);
    uint64_t end = (pa + len + PAGE_SIZE - 1ull) & ~(PAGE_SIZE - 1ull);
    (void)smmu_dma_add(t, base, end - base);
}

void gpu_ring_register(uint64_t ring_pa) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    g_ring = ring_pa ? (gpud_ring_t *)PA_TO_KVA(ring_pa) : 0;
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    // Smoke exercise: once the ring is live, present the kernel framebuffer
    // through the atomic KMS backend (GPUD_REQ_KMS) so the ring ABI + gpud's
    // KMS present handler are exercised headlessly. fb_pa=0 re-presents the
    // kernel fb (the boot resource), so the scanout target is unchanged.
    if (g_ring) request_full_redraw();
    if (g_ring && g_fb && !g_kms_smoke_done && !fb_external_present()) {
        g_kms_smoke_done = 1;
        gpu_present_fb(0, g_fb_w, g_fb_h, g_fb_w * 4, 1,
                       0, 0, (int)g_fb_w, (int)g_fb_h);
    }
}

void gpu_ring_clear(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    g_ring = 0;
    spinlock_unlock_irqrestore(&g_ring_lock, st);
}

int gpu_ready(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    int r = g_ring != 0;
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return r;
}

int gpud_crash_test(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    gpud_ring_t *r = g_ring;
    if (!r) { spinlock_unlock_irqrestore(&g_ring_lock, st); return 0; }
    r->crash_req = 1;
    cache_clean((void *)&r->crash_req, 4);
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return 1;
}

int gpu_smmu_fault_test(void) {
    if (!g_fb || !g_fb_w || !g_fb_h) return 0;
    // 0x50000000 is kernel RAM but is not one of the GPU stream's stage-2
    // windows, so the device's transfer read must be rejected by the SMMU.
    // Resource id 8 is outside the compositor's 1/2 range, so the fault test
    // cannot collide with a cached WSI resource.
    return gpu_present_fb(0x50000000ull, g_fb_w, g_fb_h, g_fb_w * 4, 8,
                          0, 0, (int)g_fb_w, (int)g_fb_h);
}

// Post one flush request to the ring and return immediately (asynchronous).
// gpud processes the request in the background and presents the framebuffer
// when it gets to it; the GUI task never blocks on the GPU, so mouse moves and
// window drags stay responsive even if gpud is momentarily slow. The
// framebuffer is the single source of truth: whatever is in it when gpud runs
// the transfer is what gets presented, so a newer frame simply supersedes an
// older queued one.
//
// The ring is a single synchronous slot, so if gpud is still working on the
// previous request (resp_idx != req_idx) we cannot overwrite it. In that case
// the caller keeps its dirty region pending and retries next frame; the region
// coalesces, so the eventual flush always presents the latest content.
static int gpu_submit_flush(int x, int y, int w, int h) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    gpud_ring_t *r = g_ring;
    if (!r) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return 0;
    }
    // Invalidate the control line so we read fresh req/resp indices.
    cache_invalidate((void *)&r->magic, 64);
    if (r->resp_idx != r->req_idx) {
        // gpud still busy; keep the damage pending (caller retries next frame).
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return 0;
    }
    uint64_t req = r->req_idx;
    r->type = GPUD_REQ_FLUSH;
    r->x = (uint32_t)x; r->y = (uint32_t)y;
    r->w = (uint32_t)w; r->h = (uint32_t)h;
    r->status = 0xFF;                 // in-flight
    r->req_idx = req + 1;
    cache_clean((void *)&r->magic, 64);
    dsb_sy();
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return 1;
}


// Present a compositor-owned buffer through gpud's atomic KMS backend
// (GPUD_REQ_KMS): gpud scans out the buffer at fb_pa (resource_id caches the
// virtio-gpu resource) and flushes the damage rect. This is the device-side
// present the compositor daemon uses for its WSI images; it is asynchronous
// (single ring slot) and returns 0 if gpud is still busy with a prior request.
int gpu_present_fb(uint64_t fb_pa, uint32_t w, uint32_t h, uint32_t stride,
                   uint32_t resource_id, int x, int y, int dw, int dh) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    gpud_ring_t *r = g_ring;
    if (!r) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return 0;
    }
    cache_invalidate((void *)&r->magic, 64);
    if (r->resp_idx != r->req_idx) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return 0;
    }
    uint64_t req = r->req_idx;
    r->type = GPUD_REQ_KMS;
    r->x = (uint32_t)x; r->y = (uint32_t)y;
    r->w = (uint32_t)dw; r->h = (uint32_t)dh;
    r->kms_fb_pa = fb_pa;
    r->kms_fb_w = w;
    r->kms_fb_h = h;
    r->kms_fb_stride = stride;
    r->kms_resource_id = resource_id;
    r->status = 0xFF;                 // in-flight
    r->req_idx = req + 1;
    cache_clean((void *)&r->magic, 64);
    dsb_sy();
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return 1;
}

// The compositor died or is restarting: give the scanout back to the kernel
// framebuffer and resume the kernel flush path. Safe to call when the
// compositor never owned the scanout.
void gpu_scanout_release(void) {
    if (!fb_external_present()) return;
    fb_set_external_present(0);
    if (g_fb && g_fb_w && g_fb_h)
        (void)gpu_present_fb(0, g_fb_w, g_fb_h, g_fb_w * 4, 1,
                             0, 0, (int)g_fb_w, (int)g_fb_h);
}


int gpu_flush_rect(int x, int y, int w, int h) {
    if (!g_fb) return 0;
    if (!g_ring) return 0;
    // The compositor owns the scanout: the kernel only records damage.
    if (fb_external_present()) return 1;
    if (w <= 0 || h <= 0) return 1;
    int64_t left = x, top = y, width = w, height = h;
    if (left < 0) { width += left; left = 0; }
    if (top < 0) { height += top; top = 0; }
    if (left >= g_fb_w || top >= g_fb_h || width <= 0 || height <= 0) return 1;
    if (left + width > g_fb_w) width = g_fb_w - left;
    if (top + height > g_fb_h) height = g_fb_h - top;
    if (width <= 0 || height <= 0) return 1;

    uint32_t rect_x = (uint32_t)left;
    uint32_t rect_y = (uint32_t)top;
    uint32_t rect_w = (uint32_t)width;
    uint32_t rect_h = (uint32_t)height;

    // Clean the dirty rows so the device (reading through the backing) sees
    // the framebuffer writes before the transfer.
    for (uint32_t i = 0; i < rect_h; i++) {
        uint64_t row_offset =
            ((uint64_t)(rect_y + i) * g_fb_w + rect_x) * 4;
        uint8_t *row = (uint8_t *)g_fb + row_offset;
        cache_clean(row, (uint64_t)rect_w * 4);
    }

    // Route the present through the atomic KMS layer when it is live. The
    // backend (kms_kern_commit) applies the flush from the damage recorded
    // below. On any failure (validation, backend refusal) fall back to the
    // direct flush so the display never stalls.
    if (g_display) {
        g_present_x = (int)rect_x; g_present_y = (int)rect_y;
        g_present_w = (int)rect_w; g_present_h = (int)rect_h;
        g_present_valid = 1;
        if (kms_display_present(g_display, kms_display_fb(g_display)))
            return 1;
    }
    return gpu_submit_flush((int)rect_x, (int)rect_y,
                            (int)rect_w, (int)rect_h);
}

int gpu_flush(void) {
    if (!g_fb) return 0;
    if (!g_ring) return 0;
    if (fb_external_present()) return 1;
    cache_clean(g_fb, (uint64_t)g_gpud_ctrl.fb_pages * 4096);
    if (g_display) {
        g_present_x = 0; g_present_y = 0;
        g_present_w = (int)g_fb_w; g_present_h = (int)g_fb_h;
        g_present_valid = 1;
        if (kms_display_present(g_display, kms_display_fb(g_display)))
            return 1;
    }
    return gpu_submit_flush(0, 0, (int)g_fb_w, (int)g_fb_h);
}

// ---------------------------------------------------------------------------
// Hardware cursor (gated: the kernel only posts cursor requests when the GUI
// enables the hardware cursor with `hwcursor on`; the software cursor drawn
// into the framebuffer remains the default, so VNC and headless CI are
// unaffected).
// ---------------------------------------------------------------------------

// Register the ARGB cursor bitmap the kernel owns. gpud attaches it as the
// virtio-gpu cursor resource backing (zero-copy: the device DMA-reads it).
// Returns 1 on success; the geometry must be non-zero and the bitmap resident.
//
// The image is copied into a dedicated, page-aligned physical allocation: the
// kernel's BSS page is not page-aligned, and mapping kernel memory into a
// device's stage-2 window would hand the device write access to unrelated
// kernel data sharing that page.
static void    *g_cursor_backing;
static uint64_t g_cursor_backing_pages;

int gpu_cursor_setup(const uint32_t *bitmap, int w, int h,
                     int hot_x, int hot_y) {
    if (!bitmap || w <= 0 || h <= 0) return 0;
    if (hot_x < 0) hot_x = 0;
    if (hot_y < 0) hot_y = 0;
    if (hot_x >= w) hot_x = w - 1;
    if (hot_y >= h) hot_y = h - 1;
    uint64_t bytes = (uint64_t)w * (uint64_t)h * 4ull;
    uint64_t pages = (bytes + PAGE_SIZE - 1ull) / PAGE_SIZE;
    if (!pages || pages > 16) return 0;
    if (!g_cursor_backing || g_cursor_backing_pages < pages) {
        void *p = phys_alloc_pages(pages);
        if (!p) return 0;
        g_cursor_backing = p;
        g_cursor_backing_pages = pages;
    }
    uint32_t *dst = (uint32_t *)g_cursor_backing;
    for (uint64_t i = 0; i < bytes / 4ull; i++) dst[i] = bitmap[i];
    g_gpud_ctrl.cursor_pa = KVA_TO_PA(g_cursor_backing);
    g_gpud_ctrl.cursor_w = (uint32_t)w;
    g_gpud_ctrl.cursor_h = (uint32_t)h;
    g_gpud_ctrl.cursor_hot_x = (uint32_t)hot_x;
    g_gpud_ctrl.cursor_hot_y = (uint32_t)hot_y;
    return 1;
}

// Post one hardware-cursor update to the ring and return immediately
// (asynchronous, same single-slot protocol as a flush). Coordinates are
// physical pixels; hide != 0 parks the cursor plane off-screen (used when the
// GUI switches back to the software cursor). Returns 0 if gpud is still busy
// with the previous request (the caller retries next frame; the cursor simply
// lags a frame).
static int gpu_submit_cursor(int x, int y, int hide) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    gpud_ring_t *r = g_ring;
    if (!r) { spinlock_unlock_irqrestore(&g_ring_lock, st); return 0; }
    cache_invalidate((void *)&r->magic, 64);
    if (r->resp_idx != r->req_idx) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return 0;
    }
    if (!hide) {
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (x > (int)g_fb_w) x = (int)g_fb_w;
        if (y > (int)g_fb_h) y = (int)g_fb_h;
    }
    uint64_t req = r->req_idx;
    r->type = GPUD_REQ_CURSOR;
    r->x = (uint32_t)x; r->y = (uint32_t)y;
    r->w = (uint32_t)(hide ? 1 : 0);   // 1 = park off-screen
    r->h = 0;
    r->status = 0xFF;                 // in-flight
    r->req_idx = req + 1;
    cache_clean((void *)&r->magic, 64);
    dsb_sy();
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return 1;
}


int gpu_cursor_move(int x, int y) {
    if (!g_ring) return 0;
    return gpu_submit_cursor(x, y, 0);
}

int gpu_cursor_hide(void) {
    if (!g_ring) return 0;
    return gpu_submit_cursor(0, 0, 1);
}
