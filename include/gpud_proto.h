// BrainixKernel — include/gpud_proto.h
//
// Shared protocol between the kernel and the EL0 virtio-gpu driver (gpud).
// This is the ABI the kernel GPU/framebuffer layer and the user-space driver
// agree on:
//
//  - gpud_ctrl_t: a write-once device control block the kernel fills (probe +
//    framebuffer allocation) and gpud fetches with SYS_GPU_CTRL_GET on every
//    start. It tells the driver where the virtio-gpu BAR lives and the virtio
//    region offsets inside it, and where the kernel-owned framebuffer is (its
//    physical base + dimensions). gpud maps the BAR through its bounded
//    CAP_TYPE_MMIO capability and drives the device without re-parsing PCI.
//
//  - gpud_ring_t: the kernel<->gpud flush channel, owned by gpud (a CAP_TYPE_SBUF
//    it creates), mapped into both sides. It is a single synchronous slot: the
//    kernel posts a flush rectangle (x,y,w,h) after cache-cleaning the dirty
//    framebuffer rows, gpud issues TRANSFER_TO_HOST_2D + RESOURCE_FLUSH on the
//    device control queue (reading the framebuffer through the backing entries
//    it attached, which point at the kernel-owned fb pages) and publishes the
//    completion (resp_idx). req_idx/resp_idx follow the virtio-style ordering
//    with cache clean/invalidate at the producer/consumer boundary.
//
// The framebuffer stays kernel-owned (allocated once at boot): only the ring
// and the device control queue are gpud-owned, so a restarted instance
// re-attaches a fresh ring and re-attaches the same fb backing without the
// kernel remapping its framebuffer.

#ifndef BRAINIX_GPUD_PROTO_H
#define BRAINIX_GPUD_PROTO_H

#include <stdint.h>
#include "kms_proto.h"

#define GPUD_CTRL_MAGIC    0x47505544u            // "GPUD"
#define GPUD_RING_MAGIC    0x47505552u            // "GPUR"

// Device control block (kernel -> gpud, write-once, fetched via
// SYS_GPU_CTRL_GET). All offsets are byte offsets within the virtio-gpu BAR;
// bar_pa is the BAR's physical base.
//
// The framebuffer is a capability-mediated zero-copy swapchain buffer: the
// kernel owns the pages, mints a bounded CAP_TYPE_DMA_BUF into gpud's CSpace
// (alongside the BAR CAP_TYPE_MMIO), and gpud derives the backing physical
// address from that capability with SYS_CAP_PA rather than trusting a raw
// address. Present stays zero-copy: the device DMA-reads the guest pages
// directly through the backing entries. fb_buffers is the swapchain buffer
// count (1 today; the protocol is shaped so a front/back pair can be added).
typedef struct {
    uint32_t magic;         // GPUD_CTRL_MAGIC
    uint32_t bar_size;      // BAR window size (bytes)
    uint64_t bar_pa;        // virtio-gpu BAR physical base
    uint64_t common_off;    // common cfg region offset in BAR
    uint64_t notify_off;    // notify region offset in BAR
    uint64_t device_off;    // device cfg region offset in BAR
    uint64_t isr_off;       // isr status region offset in BAR
    uint32_t notify_mult;   // notify region stride multiplier
    uint32_t reserved;
    uint64_t fb_pa;         // swapchain buffer physical base (boot-time record)
    uint32_t fb_w;          // framebuffer width (pixels)
    uint32_t fb_h;          // framebuffer height (pixels)
    uint32_t fb_pages;      // framebuffer page count
    uint32_t fb_buffers;    // swapchain buffer count (1 = single-buffer)
    uint32_t fb_attr;       // VMO MAIR attribute index (VMO_ATTR_*)
    uint32_t fb_flags;      // VMO flags (VMO_FLAG_DMA_COHERENT | CACHEABLE)
    uint32_t fb_reserved;
    uint64_t cursor_pa;     // hardware-cursor ARGB bitmap physical base
    uint32_t cursor_w;      // cursor bitmap width (pixels)
    uint32_t cursor_h;      // cursor bitmap height (pixels)
    uint32_t cursor_hot_x;  // cursor hotspot x (pixels)
    uint32_t cursor_hot_y;  // cursor hotspot y (pixels)
    kms_ctrl_t kms;         // atomic KMS display object graph (see kms_proto.h)
} gpud_ctrl_t;

// Flush request/response channel (gpud -> kernel registration). Single
// synchronous slot: the kernel posts one flush rectangle, gpud performs the
// virtio-gpu transfer + flush and publishes the completion.
#define GPUD_REQ_FLUSH   1
// Hardware cursor: the kernel posts the cursor position (x,y) and gpud moves
// the virtio-gpu cursor plane to it. Only used when the GUI's hardware cursor
// is enabled (ksh `hwcursor on`); the software cursor (drawn into the
// framebuffer) remains the default, so VNC and headless CI are unaffected.
#define GPUD_REQ_CURSOR  2
// Atomic KMS present (the compositor's device backend): scan out a
// compositor-owned buffer (kms_fb_pa, kms_fb_w/h, kms_fb_stride) with the
// damage rect (x,y,w,h). kms_resource_id is a compositor-assigned id (1..N)
// so gpud can cache one virtio-gpu resource per swapchain image instead of
// recreating it every present. The compositor allocates a resource id per WSI
// image and reuses it across frames; gpud keeps the (resource_id -> device
// resource, fb_pa) cache. Setting kms_fb_pa = 0 re-presents the kernel-owned
// framebuffer (the boot resource).
#define GPUD_REQ_KMS      3

// Ring control fields, padded to a whole number of 64-byte cache lines so the
// kernel's bounded wait (which invalidates only the first line) never touches
// the request data.
typedef struct {
    volatile uint32_t magic;     // GPUD_RING_MAGIC
    volatile uint32_t state;     // 0 = init, 1 = ready, 2 = error
    volatile uint64_t req_idx;   // kernel submits (producer)
    volatile uint64_t resp_idx;  // gpud completes (producer)
    volatile uint32_t type;      // GPUD_REQ_FLUSH / GPUD_REQ_CURSOR / GPUD_REQ_KMS
    volatile uint32_t x, y, w, h;// flush rect (pixels) or cursor pos (x,y) or
                                 // KMS present damage (x,y,w,h)
    volatile uint32_t status;    // 0 OK, 1 IOERR, 0xFF in-flight
    volatile uint32_t crash_req; // 1 = supervisor crash test: gpud self-faults
    // GPUD_REQ_KMS payload: the compositor's scanout buffer.
    volatile uint64_t kms_fb_pa;       // image physical base (0 = kernel fb)
    volatile uint32_t kms_fb_w;        // image width (pixels)
    volatile uint32_t kms_fb_h;        // image height (pixels)
    volatile uint32_t kms_fb_stride;   // image bytes per row
    volatile uint32_t kms_resource_id; // compositor-assigned id (1..N)
    uint8_t pad[52];             // pad to 128 bytes (two cache lines)
} gpud_ring_t;

// The compositor daemon's present request (SYS_GPU_PRESENT). The kernel reads
// it from the caller and posts a GPUD_REQ_KMS to gpud's ring, which scans out
// the buffer at fb_pa (resource_id caches the virtio-gpu resource) and flushes
// the damage rect (x,y,dw,dh). fb_pa = 0 re-presents the kernel framebuffer.
typedef struct {
    uint64_t fb_pa;         // compositor image physical base (0 = kernel fb)
    uint32_t w;             // image width (pixels)
    uint32_t h;             // image height (pixels)
    uint32_t stride;        // image bytes per row
    uint32_t resource_id;   // compositor-assigned resource id (1..N)
    int32_t  x, y;          // damage origin (pixels)
    int32_t  dw, dh;        // damage size (pixels; 0 = full frame)
} gpu_present_req_t;

#endif // BRAINIX_GPUD_PROTO_H
