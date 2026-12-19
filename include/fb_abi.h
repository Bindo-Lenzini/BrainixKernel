// BrainixKernel — fb_abi.h
//
// Framebuffer/damage ABI shared by the kernel and the EL0 compositor.
//
// The kernel GUI draws into a 2560x1600 physical framebuffer through a
// 1280x800 logical UI (FB_SCALE = 2). The compositor is the only scanout
// owner once it presents; it needs to know what changed since it last copied
// the desktop, without polling the whole frame.
//
// SYS_FB_INFO returns the current frame sequence and the union of the damage
// recorded since the previous consuming call (or since boot). The geometry is
// reported in both logical (UI) and physical (framebuffer) pixels.

#ifndef BRAINIX_FB_ABI_H
#define BRAINIX_FB_ABI_H

#include <stdint.h>

#define BRAINIX_FB_INFO_VERSION 1

typedef struct brainix_fb_info {
    uint32_t version;   // BRAINIX_FB_INFO_VERSION
    uint32_t seq;       // increments for every frame that produced damage
    uint32_t x, y;      // pending damage, LOGICAL pixels
    uint32_t w, h;      // 0 when there is nothing pending
    uint32_t ui_w;      // logical width  (1280)
    uint32_t ui_h;      // logical height (800)
    uint32_t fb_w;      // physical width  (2560)
    uint32_t fb_h;      // physical height (1600)
    uint32_t scale;     // physical pixels per logical pixel (2)
    uint32_t reserved[3];
} brainix_fb_info_t;

#endif // BRAINIX_FB_ABI_H
