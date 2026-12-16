// BrainixKernel — src/wsi.c
//
// From-scratch Vulkan-style WSI swapchain (see include/wsi.h). Manages a pool
// of dma-buf-backed images, presents them through the atomic KMS layer (import
// the image's dma-buf as a framebuffer, scan it out with a page-flip). Pure
// C11, host-testable.

#include "wsi.h"

#ifdef WSI_HOST_TEST
#include <stdlib.h>
#include <string.h>
#define wsi_alloc malloc
#define wsi_free   free
#else
#include "heap.h"
// The kernel has no libc; memset is defined by src/ttf.c (always linked).
extern void *memset(void *dst, int c, size_t n);
#define wsi_alloc kmalloc
#define wsi_free   kfree
#endif

struct wsi_image {
    dmabuf_t *dmabuf;
    uint32_t fb_id;       // cached KMS fb (0 until first present)
    int acquired;
};

struct wsi_swapchain {
    uint32_t w, h, fourcc, stride, count;
    wsi_alloc_fn alloc;
    void *alloc_opaque;
    kms_device_t *dev;
    struct wsi_image *images;
    int next;
};

wsi_swapchain_t *wsi_create(kms_device_t *dev, uint32_t w, uint32_t h,
                            uint32_t fourcc, uint32_t stride, uint32_t count,
                            wsi_alloc_fn alloc, void *alloc_opaque) {
    if (!dev || !alloc || !w || !h || !fourcc || !stride || count == 0 ||
        count > 32) return 0;
    wsi_swapchain_t *sc = (wsi_swapchain_t *)wsi_alloc(sizeof(*sc));
    if (!sc) return 0;
    memset(sc, 0, sizeof(*sc));
    sc->w = w; sc->h = h; sc->fourcc = fourcc; sc->stride = stride;
    sc->count = count; sc->alloc = alloc; sc->alloc_opaque = alloc_opaque;
    sc->dev = dev; sc->next = 0;
    sc->images = (struct wsi_image *)wsi_alloc(count * sizeof(*sc->images));
    if (!sc->images) { wsi_free(sc); return 0; }
    memset(sc->images, 0, count * sizeof(*sc->images));
    for (uint32_t i = 0; i < count; i++) {
        sc->images[i].dmabuf = alloc(alloc_opaque, i, w, h, fourcc, stride);
        if (!sc->images[i].dmabuf) {
            for (uint32_t j = 0; j < i; j++) dmabuf_unref(sc->images[j].dmabuf);
            wsi_free(sc->images); wsi_free(sc);
            return 0;
        }
    }
    return sc;
}

void wsi_destroy(wsi_swapchain_t *sc) {
    if (!sc) return;
    for (uint32_t i = 0; i < sc->count; i++) {
        struct wsi_image *im = &sc->images[i];
        // The image's KMS fb holds a ref on the dma-buf; release the fb's own
        // reference too (the image owns a ref via the dmabuf pointer).
        if (im->fb_id) kms_obj_unref(sc->dev, im->fb_id);
        if (im->dmabuf) dmabuf_unref(im->dmabuf);
    }
    if (sc->images) wsi_free(sc->images);
    wsi_free(sc);
}

int wsi_acquire(wsi_swapchain_t *sc) {
    if (!sc) return -1;
    for (uint32_t i = 0; i < sc->count; i++) {
        int idx = (sc->next + i) % sc->count;
        if (!sc->images[idx].acquired) {
            sc->images[idx].acquired = 1;
            sc->next = (idx + 1) % sc->count;
            return idx;
        }
    }
    return -1;   // all in flight
}

void *wsi_image_cpu(wsi_swapchain_t *sc, int index) {
    if (!sc || index < 0 || index >= (int)sc->count) return 0;
    return dmabuf_cpu_addr(sc->images[index].dmabuf);
}

dmabuf_t *wsi_image_dmabuf(wsi_swapchain_t *sc, int index) {
    if (!sc || index < 0 || index >= (int)sc->count) return 0;
    return sc->images[index].dmabuf;
}

int wsi_present(wsi_swapchain_t *sc, int index, kms_display_t *display) {
    if (!sc || !display || index < 0 || index >= (int)sc->count) return 0;
    struct wsi_image *im = &sc->images[index];
    if (!im->acquired) return 0;
    // Import the image's dma-buf as a KMS framebuffer (cached across presents).
    if (!im->fb_id) {
        im->fb_id = kms_fb_create_dmabuf(sc->dev, im->dmabuf);
        if (!im->fb_id) return 0;
    }
    return kms_display_present(display, im->fb_id);
}

void wsi_release(wsi_swapchain_t *sc, int index) {
    if (!sc || index < 0 || index >= (int)sc->count) return;
    sc->images[index].acquired = 0;
}

uint32_t wsi_width(wsi_swapchain_t *sc) { return sc ? sc->w : 0; }
uint32_t wsi_height(wsi_swapchain_t *sc) { return sc ? sc->h : 0; }
uint32_t wsi_count(wsi_swapchain_t *sc) { return sc ? sc->count : 0; }
