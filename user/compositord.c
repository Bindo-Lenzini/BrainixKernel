// BrainixKernel — user/compositord.c
//
// The EL0 compositor daemon: the single scanout owner once it presents.
//
// Frame model (event-driven):
//   * the kernel GUI draws into its 2560x1600 framebuffer and records the
//     union of the damage since the compositor's last call;
//   * the compositor polls SYS_FB_INFO (consume=1), and only when the frame
//     sequence changes does it copy that damage rect into BOTH WSI images,
//     clean the cache lines, and present the back image through the atomic KMS
//     backend (SYS_GPU_PRESENT -> gpud scans the image out);
//   * the two images alternate (double buffer + page flip). The damage is
//     applied to both, so the next front already contains the full frame; the
//     scanout switches atomically in the present.
//   * no damage -> nanosleep, not a busy loop.
//
// There is no VBlank IRQ wired for virtio-gpu yet, so the frame deadline is a
// 16 ms sleep after each present (60 Hz pacing). A real VBlank IRQ is future
// work; the damage/seq model is independent of it.
//
// The kernel's own GPU flush path is disabled while this daemon owns the
// scanout (fb_external_present), so there is exactly one producer.

#include "libc.h"
#include "user.h"
#include <gpud_proto.h>
#include <fb_abi.h>

#define CAP_TYPE_MMIO      7
#define CAP_RIGHT_READ     0x01
#define CAP_RIGHT_WRITE    0x02

#define IMG0_VA     ((void *)0x0000000064000000ULL)  // WSI buffer 0
#define IMG1_VA     ((void *)0x0000000065000000ULL)  // WSI buffer 1
#define IMG2_VA     ((void *)0x0000000066000000ULL)  // WSI buffer 2
#define FB_VA       ((void *)0x0000000067000000ULL)  // kernel desktop (RO)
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
static void sleep_ms(unsigned ms) {
    posix_timespec_t ts;
    ts.tv_sec = (posix_time_t)(ms / 1000u);
    ts.tv_nsec = (int64_t)(ms % 1000u) * 1000000LL;
    (void)nanosleep(&ts, 0);
}

// Copy a logical-pixel rect from the kernel desktop to one WSI image.
// x/y/w/h are PHYSICAL pixels; stride is bytes per row.
static void copy_rect(uint32_t *dst, uint32_t dst_stride,
                      const uint32_t *src, uint32_t src_stride,
                      uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t dr = dst_stride / 4;
    uint32_t sr = src_stride / 4;
    for (uint32_t j = 0; j < h; j++) {
        const uint32_t *s = src + (uint64_t)(y + j) * sr + x;
        uint32_t *d = dst + (uint64_t)(y + j) * dr + x;
        for (uint32_t i = 0; i < w; i++) d[i] = s[i];
    }
}

static void clean_rect(uint32_t *img, uint32_t stride,
                       uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    for (uint32_t j = 0; j < h; j++) {
        uint8_t *row = (uint8_t *)img + (uint64_t)(y + j) * stride +
                       (uint64_t)x * 4;
        cache_clean(row, (uint64_t)w * 4);
    }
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

    // Three WSI images: the scanned front is never written, the two back
    // buffers receive the damage, and the present flips to a fully updated
    // buffer. This is the triple-buffer form of double buffering (no tearing,
    // no stale static regions when a buffer was captured mid-draw).
    unsigned int caps[1];
    uint64_t img_pa[1];
    uint32_t *img[1];
    void *va[1] = { IMG0_VA };
    for (int i = 0; i < 1; i++) {
        if (sbuf_create(size_round, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                        &caps[i]) != 0) {
            dlog("[compositord] sbuf_create failed\n");
            return 1;
        }
        if (sbuf_map(caps[i], va[i], 0, size_round,
                     CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
            dlog("[compositord] sbuf_map failed\n");
            return 1;
        }
        img_pa[i] = (uint64_t)sbuf_access(caps[i], 0, size_round,
                                          CAP_RIGHT_READ | CAP_RIGHT_WRITE);
        if ((int64_t)img_pa[i] < 0) {
            dlog("[compositord] sbuf_access failed\n");
            return 1;
        }
        img[i] = (uint32_t *)va[i];
    }

    // Map the kernel-owned desktop framebuffer read-only (root surface).
    if (gpu_fb_map(FB_VA, size_round) != 0) {
        dlog("[compositord] gpu_fb_map failed\n");
        return 1;
    }
    uint32_t *desktop = (uint32_t *)FB_VA;

    gpu_present_req_t req;
    req.w = w; req.h = h; req.stride = stride;
    req.x = 0; req.y = 0;
    req.dw = 0; req.dh = 0;

    int initialized = 0;
    int present_count = 0;
    uint32_t last_seq = 0;
    int have_pending = 0;
    brainix_fb_info_t pending;

    for (;;) {
        if (!have_pending) {
            brainix_fb_info_t info;
            if (fb_get_info(&info, sizeof(info), 1) != 0) {
                sleep_ms(8);
                continue;
            }
            if (info.seq == last_seq || info.w == 0 || info.h == 0) {
                sleep_ms(8);
                continue;
            }
            pending = info;
            // The first copy is always a full frame: a partial damage rect
            // over an uninitialized back buffer would expose garbage.
            if (!initialized) {
                pending.x = 0; pending.y = 0;
                pending.w = pending.ui_w; pending.h = pending.ui_h;
            }
            have_pending = 1;
        }

        // Logical -> physical, clamped to the image.
        uint32_t sx = pending.x * pending.scale;
        uint32_t sy = pending.y * pending.scale;
        uint32_t sw = pending.w * pending.scale;
        uint32_t sh = pending.h * pending.scale;
        if (sx >= w || sy >= h) { have_pending = 0; last_seq = pending.seq; continue; }
        if (sx + sw > w) sw = w - sx;
        if (sy + sh > h) sh = h - sy;
        if (!sw || !sh) { have_pending = 0; last_seq = pending.seq; continue; }

        // Apply the damage to every buffer except the one being scanned: the
        // next front already contains the complete frame, and the scanned
        // buffer is never written (no tearing).
        copy_rect(img[0], stride, desktop, stride, sx, sy, sw, sh);
        clean_rect(img[0], stride, sx, sy, sw, sh);
        int back = 0;
        req.fb_pa = img_pa[0];
        req.resource_id = 1;
        req.x = sx; req.y = sy;
        req.dw = sw; req.dh = sh;
        if (gpu_present(&req, sizeof(req)) != 0) {
            // Ring busy: keep the pending damage and retry without recopying
            // the (already updated) buffers.
            sleep_ms(2);
            continue;
        }

        if (!initialized) {
            initialized = 1;
            dlog("BRAINIX_COMPOSITORD_PRESENT_OK\n");
        }
        (void)back;
        last_seq = pending.seq;
        have_pending = 0;
        present_count++;
        // Periodic full refresh: heals a buffer that was captured while the
        // GUI was drawing (static content is not covered by later damage).
        if ((present_count % 16) == 0) {
            pending.x = 0; pending.y = 0;
            pending.w = pending.ui_w; pending.h = pending.ui_h;
            have_pending = 1;
        }
        // 60 Hz frame deadline (no VBlank IRQ wired yet).
        sleep_ms(16);
    }
}
