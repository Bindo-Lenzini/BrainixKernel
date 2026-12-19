// BrainixKernel — gpu.h
#ifndef BRAINIX_GPU_H
#define BRAINIX_GPU_H

#include <stdint.h>
#include "virtio.h"
#include "gpud_proto.h"

struct task;

#define VIRTIO_GPU_CTRL_HDR_SIZE 24u

static inline int virtio_gpu_completion_valid(uint16_t last_used,
                                              uint16_t used_idx,
                                              uint16_t queue_size,
                                              uint32_t id, uint32_t len,
                                              uint32_t response_capacity) {
    uint16_t pending = (uint16_t)(used_idx - last_used);
    return queue_size >= 3 && queue_size <= 64 && pending == 1 &&
           id == 0 && response_capacity >= VIRTIO_GPU_CTRL_HDR_SIZE &&
           len == VIRTIO_GPU_CTRL_HDR_SIZE;
}

static inline int gpu_framebuffer_layout(uint32_t width, uint32_t height,
                                         uint32_t *framebuffer_pages,
                                         uint32_t *entries_pages) {
    if (!width || !height || !framebuffer_pages || !entries_pages)
        return 0;
    if (width > INT32_MAX || height > INT32_MAX) return 0;
    uint64_t pixels = (uint64_t)width * height;
    if (pixels > UINT64_MAX / 4) return 0;
    uint64_t bytes = pixels * 4;
    if (bytes > UINT64_MAX - 4095) return 0;
    uint64_t fb_pages = (bytes + 4095) / 4096;
    if (fb_pages == 0 || fb_pages > UINT32_MAX / 16) return 0;
    uint64_t entries_bytes = fb_pages * 16;
    uint64_t backing_pages = (entries_bytes + 4095) / 4096;
    if (backing_pages == 0 || backing_pages > UINT32_MAX) return 0;
    *framebuffer_pages = (uint32_t)fb_pages;
    *entries_pages = (uint32_t)backing_pages;
    return 1;
}

int gpu_init(uint64_t ecam_base);
uint32_t *gpu_create_framebuffer(uint32_t w, uint32_t h);

// Build the atomic KMS display object graph (Roadmap 2.0) after the
// framebuffer is allocated. Exposes the KMS objects to gpud via the control
// block's kms_ctrl_t. Returns 1 on success.
int gpu_kms_init(void);

int gpu_recover(void);

// Present a compositor-owned buffer through gpud's atomic KMS backend
// (GPUD_REQ_KMS): gpud scans out the buffer at fb_pa (resource_id caches the
// virtio-gpu resource) and flushes the damage rect. Asynchronous (single ring
// slot); returns 0 if gpud is busy with a prior request. This is the device
// present the EL0 compositor daemon uses for its WSI images.
// Give the scanout back to the kernel framebuffer (compositor exit/restart).
void gpu_scanout_release(void);

int gpu_present_fb(uint64_t fb_pa, uint32_t w, uint32_t h, uint32_t stride,
                   uint32_t resource_id, int x, int y, int dw, int dh);

// Полный flush. Частичный, к сожалению, QEMU обрабатывает неверно.
int gpu_flush(void);
int gpu_flush_rect(int x, int y, int w, int h);

// Hardware cursor (gated): the GUI enables it with `hwcursor on`; the software
// cursor drawn into the framebuffer remains the default, so VNC and headless
// CI are unaffected. gpu_cursor_setup registers the kernel-owned ARGB bitmap
// (gpud attaches it as the virtio-gpu cursor resource backing); gpu_cursor_move
// posts a position update (physical pixels) to the shared ring.
int  gpu_cursor_setup(const uint32_t *bitmap, int w, int h,
                      int hot_x, int hot_y);
int  gpu_cursor_move(int x, int y);
int  gpu_cursor_hide(void);

// ---- Kernel-side EL0 driver wiring (see gpu.c) ----
// gpu_ring_register / gpu_ring_clear attach/detach the flush channel gpud
// registered (SYS_GPU_RING_REGISTER) / that died. gpu_ready reports whether a
// live ring is attached (gpu_flush/gpu_flush_rect are no-ops until then). The
// framebuffer stays kernel-owned; only the ring swaps on reincarnation.
void     gpu_ring_register(uint64_t ring_pa);
// Map the kernel-owned hardware-cursor bitmap into `t`'s device stream.
void     gpu_map_cursor_smmu(struct task *t);
void     gpu_ring_clear(void);
int      gpu_ready(void);
// The task that currently owns the registered flush ring (gpud). The SMMU
// present path maps a compositor WSI image into this task's device stream.
struct task *gpu_driver_task(void);
void     gpu_set_driver_task(struct task *t);

// Supervisor crash test: arm gpud to self-fault on its next loop iteration
// (crash_req=1 on the registered ring). Returns 1 if armed, 0 if no ring.
int      gpud_crash_test(void);

// SMMU fault-injection test: queue a KMS present whose backing address is
// outside every stage-2 window the GPU stream owns. gpud programs the device
// with it, the device's DMA is rejected by the SMMU, and the fault path kills
// and reincarnates gpud. Returns 1 if the request was queued, 0 if the ring is
// missing/busy. Test-only, like gpud_crash_test.
int      gpu_smmu_fault_test(void);

// The write-once gpud device control block (BAR physical base + virtio region
// offsets + kernel-owned framebuffer PA/geometry), filled by gpu_init and
// gpu_create_framebuffer, copied to gpud by SYS_GPU_CTRL_GET.
extern gpud_ctrl_t g_gpud_ctrl;

#endif