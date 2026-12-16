// BrainixKernel — include/wsi.h
//
// From-scratch Vulkan-style WSI (Window System Integration) swapchain. A
// swapchain is a set of N dma-buf-backed images. The compositor acquires the
// next image, renders into its CPU address (a software renderer, or later a
// GPU), then presents it: the image's dma-buf is imported as a KMS framebuffer
// and scanned out by the atomic KMS layer. This is the producer side of the
// dma-buf path (the KMS layer is the consumer).
//
// The backing allocator is pluggable (the kernel allocates VMO-backed dma-bufs;
// host tests allocate heap buffers), so the swapchain is host-testable.
//
// Pure C11, no kernel deps beyond the allocator + kms.

#ifndef BRAINIX_WSI_H
#define BRAINIX_WSI_H

#include <stdint.h>
#include "dmabuf.h"
#include "kms.h"
#include "kms_display.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wsi_swapchain wsi_swapchain_t;

// Allocate one swapchain image's backing. Returns a dma-buf (the image's
// buffer) or 0 on failure. `index` is the image index (0..count-1); w/h/fourcc/
// stride are the swapchain geometry.
typedef dmabuf_t *(*wsi_alloc_fn)(void *opaque, uint32_t index,
                                  uint32_t w, uint32_t h,
                                  uint32_t fourcc, uint32_t stride);

// Create a swapchain of `count` images, each w x h / fourcc / stride, using
// `alloc` to back each image. `dev` is the KMS device the present path uses to
// import an image's dma-buf as a framebuffer. Returns 0 on failure.
wsi_swapchain_t *wsi_create(kms_device_t *dev, uint32_t w, uint32_t h,
                            uint32_t fourcc, uint32_t stride, uint32_t count,
                            wsi_alloc_fn alloc, void *alloc_opaque);
void             wsi_destroy(wsi_swapchain_t *sc);

// Acquire the next free image to render into. Returns the image index (>=0) or
// -1 if none is free.
int  wsi_acquire(wsi_swapchain_t *sc);
// The CPU-mapped address of an image (for the renderer to write pixels).
void *wsi_image_cpu(wsi_swapchain_t *sc, int index);
// The dma-buf backing an image (exported to the consumer).
dmabuf_t *wsi_image_dmabuf(wsi_swapchain_t *sc, int index);

// Present an image: import its dma-buf as a KMS framebuffer (cached) and scan
// it out on `display` via an atomic page-flip. Returns 1 on success. The image
// stays acquired until wsi_release.
int  wsi_present(wsi_swapchain_t *sc, int index, kms_display_t *display);
// Release an image back to the pool (after it has been scanned out).
void wsi_release(wsi_swapchain_t *sc, int index);

// Accessors.
uint32_t wsi_width(wsi_swapchain_t *sc);
uint32_t wsi_height(wsi_swapchain_t *sc);
uint32_t wsi_count(wsi_swapchain_t *sc);

#ifdef __cplusplus
}
#endif

#endif // BRAINIX_WSI_H
