// BrainixKernel — include/compositor.h
//
// The compositor runtime core: the piece that ties the display stack together.
// It owns a WSI swapchain (pool of dma-buf-backed images), a Wayland-style
// compositor server (client surfaces), and a client buffer registry, and it
// composites committed client surfaces into a WSI image and presents it on the
// KMS display:
//
//   client commits a surface (attach + damage + commit)
//     -> compositor_frame() acquires the next WSI image
//     -> composites every mapped surface's buffer into it (software blit)
//     -> presents the image via an atomic KMS page-flip
//     -> clears the surfaces' dirty flags
//
// The frame-scheduling loop is driven by wl_callback.done (fired by the WL
// server on commit): the client renders the next frame when it receives done.
//
// The compositing logic is pure and host-testable (software blit into the WSI
// image, which host tests back with heap buffers and a mock KMS backend). The
// renderer, input, and transport are the caller's job.
//
// Pure C11, no kernel deps beyond the allocator.

#ifndef BRAINIX_COMPOSITOR_H
#define BRAINIX_COMPOSITOR_H

#include <stdint.h>
#include "dmabuf.h"
#include "wsi.h"
#include "wl.h"
#include "wl_compositor.h"
#include "kms_display.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct compositor compositor_t;

// Create a compositor. `display` is the KMS display the frames are presented
// on (the caller owns it); `w`/`h`/`fourcc`/`stride` are the output geometry.
// `image_count` is the WSI swapchain depth. `alloc`/`alloc_opaque` back the
// WSI images (the kernel allocates VMO-backed dma-bufs; host tests use heap
// buffers). `event_fn`/`event_opaque` is the WL event sink (client events).
compositor_t *compositor_create(kms_display_t *display,
                                uint32_t w, uint32_t h,
                                uint32_t fourcc, uint32_t stride,
                                uint32_t image_count,
                                wsi_alloc_fn alloc, void *alloc_opaque,
                                wl_cs_event_fn event_fn, void *event_opaque);
void compositor_destroy(compositor_t *c);

// The WL server (client surfaces; drive it with wl_cs_dispatch).
wl_cs_server_t *compositor_wl(compositor_t *c);
// The WSI swapchain (for inspection / direct access).
wsi_swapchain_t *compositor_wsi(compositor_t *c);
// The KMS display the compositor presents on.
kms_display_t *compositor_display(compositor_t *c);

// Register a client buffer's backing dma-buf (so surfaces referencing the
// buffer can be composited). The compositor holds a reference on `buf`.
// Returns 1 on success.
int compositor_set_buffer(compositor_t *c, uint32_t buffer_id, dmabuf_t *buf);
// The dma-buf backing a registered buffer, or 0 if none.
dmabuf_t *compositor_buffer(compositor_t *c, uint32_t buffer_id);

// Position a surface (compositor-assigned; default (0,0)). Surfaces are
// stacked in creation order (later surfaces on top).
void compositor_surface_move(compositor_t *c, uint32_t surface_id,
                             int x, int y);

// Render one frame: if any surface is dirty, acquire the next WSI image,
// composite every mapped surface's buffer into it (software blit), present it
// on the KMS display, and clear the dirty flags. Returns 1 if a frame was
// presented, 0 if nothing was dirty (or a present failed).
int compositor_frame(compositor_t *c);

// Introspection.
int      compositor_frame_count(compositor_t *c);
int      compositor_last_image(compositor_t *c);  // WSI image presented last
uint32_t compositor_surface_position(compositor_t *c, uint32_t surface_id,
                                     int *x, int *y);

#ifdef __cplusplus
}
#endif

#endif // BRAINIX_COMPOSITOR_H
