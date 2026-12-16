// BrainixKernel — include/kms_display.h
//
// Kernel-side display model (src/kms_display.c). Builds the KMS object graph
// for the virtio-gpu display and exposes high-level present/cursor operations
// that go through the atomic KMS core. See src/kms_display.c for details.

#ifndef BRAINIX_KMS_DISPLAY_H
#define BRAINIX_KMS_DISPLAY_H

#include <stdint.h>
#include "kms.h"
#include "kms_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct kms_display kms_display_t;

// Build the display graph (CRTC, primary plane, optional cursor plane,
// connector, boot framebuffer) and enable it with one atomic commit. `ops` is
// the device backend (gpud, or a kernel-side present wrapper); `fb_backing` is
// the opaque backing handle for the boot framebuffer (the kernel's fb VMO).
// Returns 0 on failure. The object ids match the fixed KMS_ID_* ids.
kms_display_t *kms_display_init(const kms_device_ops_t *ops, void *opaque,
                                uint32_t mode_w, uint32_t mode_h,
                                uint32_t fb_stride, void *fb_backing,
                                int with_cursor_plane);
void           kms_display_destroy(kms_display_t *d);

// Accessors.
kms_device_t *kms_display_device(kms_display_t *d);
uint32_t      kms_display_crtc(kms_display_t *d);
uint32_t      kms_display_plane(kms_display_t *d);
uint32_t      kms_display_cursor_plane(kms_display_t *d);
uint32_t      kms_display_connector(kms_display_t *d);
uint32_t      kms_display_fb(kms_display_t *d);
uint32_t      kms_display_mode_w(kms_display_t *d);
uint32_t      kms_display_mode_h(kms_display_t *d);
uint32_t      kms_display_caps(kms_display_t *d);

// Present a frame: flip the primary plane to `fb_id` (atomic commit, PAGE_FLIP).
// Returns 1 on success.
int  kms_display_present(kms_display_t *d, uint32_t fb_id);
// Move the hardware cursor to (x,y) physical pixels, or hide it (hide != 0).
// Returns 1 on success (0 if the display has no cursor plane).
int  kms_display_cursor(kms_display_t *d, uint32_t x, uint32_t y, int hide);

// Fill the write-once KMS control block (kernel -> gpud).
int  kms_display_fill_ctrl(kms_display_t *d, kms_ctrl_t *ctrl);

#ifdef __cplusplus
}
#endif

#endif // BRAINIX_KMS_DISPLAY_H
