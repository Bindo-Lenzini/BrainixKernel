// BrainixKernel — user/compositord.c
//
// The EL0 compositor daemon (Roadmap 2.0 priority 3, display-server layer).
// It is the process that owns the display: it composites a frame into a WSI
// dma-buf-backed image and presents it through the atomic KMS backend
// (SYS_GPU_PRESENT -> GPUD_REQ_KMS -> gpud scans the buffer out). The
// host-tested compositor runtime (src/compositor.c) is the reference for the
// frame logic; this daemon is the shell that owns the WSI swapchain image and
// drives the present, and it will composite client surfaces once the client
// transport is wired.
//
// The compositor's root surface is the in-kernel GUI's framebuffer (g_fb): the
// daemon maps it read-only (SYS_GPU_FB_MAP) and composites (copies) it into
// its WSI image each frame, then presents. So the BKOS desktop is displayed
// through the compositor's atomic KMS present channel. When client surfaces
// arrive (over the WL client transport), they will be composited over this
// root surface.
//
// The daemon follows the EL0 device-driver template (gpu_ctrl_get for the KMS
// geometry, a CAP_TYPE_SBUF for the scanout image). The image is a zero-copy
// buffer: gpud's KMS present attaches it as the virtio-gpu scanout resource
// backing, so the device DMA-reads the compositor's frame directly.

#include "libc.h"
#include "user.h"
#include <gpud_proto.h>

#define CAP_TYPE_MMIO      7
#define CAP_RIGHT_READ     0x01
#define CAP_RIGHT_WRITE    0x02

#define IMG_VA      ((void *)0x0000000064000000ULL)  // WSI scanout image
#define FB_VA       ((void *)0x0000000065000000ULL)  // kernel desktop (read-only)
#define PAGE_ROUND(x) (((x) + 0xFFF) & ~0xFFFull)
#define PAGE_SIZE    4096

static void dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }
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

static int g_frame = 0;

// Composite the GUI's desktop (the kernel root surface at FB_VA) into the WSI
// image. The compositor's frame is a copy of the desktop until client surfaces
// are wired (then they are composited over it). The copy is full-frame; the
// desktop is the only surface today.
static void composite_desktop(uint32_t *px, uint32_t w, uint32_t h,
                              uint32_t stride, uint32_t *desktop) {
    (void)w;
    uint32_t row = stride / 4;
    uint32_t n = row * h;
    for (uint32_t i = 0; i < n; i++) px[i] = desktop[i];
    (void)g_frame;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    gpud_ctrl_t ctrl;
    if (gpu_ctrl_get(&ctrl, sizeof(ctrl)) < 0) {
        dlog("[compositord] gpu_ctrl_get failed\n");
        return 1;
    }
    if (ctrl.magic != GPUD_CTRL_MAGIC) {
        dlog("[compositord] bad control block\n");
        return 1;
    }
    uint32_t w = ctrl.kms.mode_w, h = ctrl.kms.mode_h;
    if (!w || !h) {
        dlog("[compositord] no display mode\n");
        return 1;
    }
    uint32_t stride = w * 4;
    uint32_t size = h * stride;
    uint32_t size_round = PAGE_ROUND(size);

    // The WSI scanout image (zero-copy: gpud attaches it as backing).
    unsigned int img_cap = 0;
    if (sbuf_create(size_round, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                    &img_cap) != 0) {
        dlog("[compositord] sbuf_create failed\n");
        return 1;
    }
    if (sbuf_map(img_cap, IMG_VA, 0, size_round,
                 CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
        dlog("[compositord] sbuf_map failed\n");
        return 1;
    }
    uint64_t img_pa = (uint64_t)sbuf_access(img_cap, 0, size_round,
                                            CAP_RIGHT_READ | CAP_RIGHT_WRITE);
    if ((int64_t)img_pa < 0) {
        dlog("[compositord] sbuf_access failed\n");
        return 1;
    }
    uint32_t *px = (uint32_t *)IMG_VA;

    // Map the kernel-owned desktop framebuffer read-only (the compositor's root
    // surface). The mapping is Normal-WB cacheable (same attributes as the fb
    // VMO), so reads are coherent with the in-kernel GUI's writes.
    if (gpu_fb_map(FB_VA, size_round) != 0) {
        dlog("[compositord] gpu_fb_map failed\n");
        return 1;
    }
    uint32_t *desktop = (uint32_t *)FB_VA;

    // The atomic KMS present request (full-frame damage).
    gpu_present_req_t req;
    req.fb_pa = img_pa;
    req.w = w; req.h = h; req.stride = stride;
    req.resource_id = 1;       // this image's cached virtio-gpu resource
    req.x = 0; req.y = 0;
    req.dw = 0; req.dh = 0;    // 0 = full frame

    dlog("[compositord] running (atomic KMS present)\n");
    int presented = 0;
    for (;;) {
        composite_desktop(px, w, h, stride, desktop);
        cache_clean(px, size);
        if (gpu_present(&req, sizeof(req)) == 0 && !presented) {
            presented = 1;
            dlog("BRAINIX_COMPOSITORD_PRESENT_OK\n");
        }
        g_frame++;
        yield();
    }
}
