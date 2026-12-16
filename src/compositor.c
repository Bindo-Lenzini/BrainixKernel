// BrainixKernel — src/compositor.c
//
// Compositor runtime core (see include/compositor.h). Owns the WSI swapchain,
// the Wayland-style compositor server, and a client buffer registry, and
// composites committed client surfaces into a WSI image presented on the KMS
// display. Pure C11, host-testable.

#include "compositor.h"

#ifdef COMPOSITOR_HOST_TEST
#include <stdlib.h>
#include <string.h>
#define comp_alloc malloc
#define comp_free   free
#else
#include "heap.h"
// The kernel has no libc; memset/memcpy are defined by src/ttf.c (always
// linked).
extern void *memset(void *dst, int c, size_t n);
extern void *memcpy(void *dst, const void *src, size_t n);
#define comp_alloc kmalloc
#define comp_free   kfree
#endif

#define COMP_MAX_BUFFERS  32
#define COMP_MAX_SURFACES 32

typedef struct { uint32_t id; dmabuf_t *buf; } comp_buffer_t;
typedef struct { uint32_t id; int x, y; } comp_pos_t;

struct compositor {
    kms_display_t *display;
    kms_device_t *dev;
    wsi_swapchain_t *sc;
    wl_cs_server_t *wl;
    uint32_t w, h, fourcc, stride;
    comp_buffer_t buffers[COMP_MAX_BUFFERS];
    uint32_t nbuf;
    comp_pos_t pos[COMP_MAX_SURFACES];
    uint32_t npos;
    int frame_count;
    int last_image;
};

// ---------------------------------------------------------------------------
// Buffer registry
// ---------------------------------------------------------------------------

static comp_buffer_t *find_buffer(compositor_t *c, uint32_t id) {
    for (uint32_t i = 0; i < c->nbuf; i++)
        if (c->buffers[i].id == id) return &c->buffers[i];
    return 0;
}

int compositor_set_buffer(compositor_t *c, uint32_t buffer_id, dmabuf_t *buf) {
    if (!c || !buf || buffer_id == 0) return 0;
    comp_buffer_t *b = find_buffer(c, buffer_id);
    if (b) {
        if (b->buf != buf) { dmabuf_unref(b->buf); b->buf = buf; dmabuf_ref(buf); }
        return 1;
    }
    if (c->nbuf >= COMP_MAX_BUFFERS) return 0;
    b = &c->buffers[c->nbuf++];
    b->id = buffer_id; b->buf = buf;
    dmabuf_ref(buf);   // the compositor holds a reference
    return 1;
}

dmabuf_t *compositor_buffer(compositor_t *c, uint32_t buffer_id) {
    comp_buffer_t *b = c ? find_buffer(c, buffer_id) : 0;
    return b ? b->buf : 0;
}

// ---------------------------------------------------------------------------
// Surface positions
// ---------------------------------------------------------------------------

static int find_pos(compositor_t *c, uint32_t id) {
    for (uint32_t i = 0; i < c->npos; i++)
        if (c->pos[i].id == id) return (int)i;
    return -1;
}

void compositor_surface_move(compositor_t *c, uint32_t surface_id,
                             int x, int y) {
    if (!c || surface_id == 0) return;
    int i = find_pos(c, surface_id);
    if (i < 0) {
        if (c->npos >= COMP_MAX_SURFACES) return;
        i = (int)c->npos++;
        c->pos[i].id = surface_id;
    }
    c->pos[i].x = x; c->pos[i].y = y;
}

uint32_t compositor_surface_position(compositor_t *c, uint32_t surface_id,
                                     int *x, int *y) {
    if (!c) return 0;
    int i = find_pos(c, surface_id);
    if (i < 0) return 0;
    if (x) *x = c->pos[i].x;
    if (y) *y = c->pos[i].y;
    return 1;
}

// ---------------------------------------------------------------------------
// Software blit (XRGB8888/ARGB8888: 4 bytes/pixel). Clipped to the dst.
// ---------------------------------------------------------------------------
static void blit(void *dst, uint32_t dst_stride, uint32_t dst_w, uint32_t dst_h,
                 const void *src, uint32_t src_stride, uint32_t src_w,
                 uint32_t src_h, int dx, int dy) {
    const uint32_t *s = (const uint32_t *)src;
    uint32_t *d = (uint32_t *)dst;
    uint32_t srow = src_stride / 4;
    uint32_t drow = dst_stride / 4;
    for (uint32_t y = 0; y < src_h; y++) {
        int ty = dy + (int)y;
        if (ty < 0 || ty >= (int)dst_h) continue;
        for (uint32_t x = 0; x < src_w; x++) {
            int tx = dx + (int)x;
            if (tx < 0 || tx >= (int)dst_w) continue;
            d[(uint32_t)ty * drow + (uint32_t)tx] = s[y * srow + x];
        }
    }
}

// ---------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------

static int any_dirty(compositor_t *c) {
    int n = wl_cs_surface_count(c->wl);
    for (int i = 0; i < n; i++) {
        uint32_t id = wl_cs_surface_at(c->wl, i);
        if (!wl_cs_surface_is_dirty(c->wl, id)) continue;
        uint32_t bid = wl_cs_surface_buffer(c->wl, id);
        if (bid && compositor_buffer(c, bid)) return 1;
    }
    return 0;
}

int compositor_frame(compositor_t *c) {
    if (!c) return 0;
    if (!any_dirty(c)) return 0;
    int idx = wsi_acquire(c->sc);
    if (idx < 0) return 0;
    void *img = wsi_image_cpu(c->sc, idx);
    // Clear the frame (the background).
    memset(img, 0, (size_t)c->h * c->stride);
    // Composite every mapped surface (stacked in creation order).
    int n = wl_cs_surface_count(c->wl);
    for (int i = 0; i < n; i++) {
        uint32_t sid = wl_cs_surface_at(c->wl, i);
        uint32_t bid = wl_cs_surface_buffer(c->wl, sid);
        if (!bid) continue;
        dmabuf_t *buf = compositor_buffer(c, bid);
        if (!buf) continue;
        int px = 0, py = 0;
        compositor_surface_position(c, sid, &px, &py);
        blit(img, c->stride, c->w, c->h,
             dmabuf_cpu_addr(buf), dmabuf_stride(buf),
             dmabuf_width(buf), dmabuf_height(buf), px, py);
    }
    // Clear dirty flags for every surface (committed state is now presented).
    for (int i = 0; i < n; i++) {
        uint32_t sid = wl_cs_surface_at(c->wl, i);
        if (wl_cs_surface_is_dirty(c->wl, sid)) wl_cs_surface_clear_dirty(c->wl, sid);
    }
    if (!wsi_present(c->sc, idx, c->display)) {
        wsi_release(c->sc, idx);
        return 0;
    }
    wsi_release(c->sc, idx);
    c->last_image = idx;
    c->frame_count++;
    return 1;
}

// ---------------------------------------------------------------------------
// Create / destroy
// ---------------------------------------------------------------------------

compositor_t *compositor_create(kms_display_t *display,
                                uint32_t w, uint32_t h,
                                uint32_t fourcc, uint32_t stride,
                                uint32_t image_count,
                                wsi_alloc_fn alloc, void *alloc_opaque,
                                wl_cs_event_fn event_fn, void *event_opaque) {
    if (!display || !alloc || !w || !h || !fourcc || !stride || !image_count)
        return 0;
    compositor_t *c = (compositor_t *)comp_alloc(sizeof(*c));
    if (!c) return 0;
    memset(c, 0, sizeof(*c));
    c->display = display;
    c->dev = kms_display_device(display);
    c->w = w; c->h = h; c->fourcc = fourcc; c->stride = stride;
    c->last_image = -1;
    c->wl = wl_cs_create(event_fn, event_opaque);
    if (!c->wl) { comp_free(c); return 0; }
    c->sc = wsi_create(c->dev, w, h, fourcc, stride, image_count,
                       alloc, alloc_opaque);
    if (!c->sc) { wl_cs_destroy(c->wl); comp_free(c); return 0; }
    return c;
}

void compositor_destroy(compositor_t *c) {
    if (!c) return;
    for (uint32_t i = 0; i < c->nbuf; i++)
        if (c->buffers[i].buf) dmabuf_unref(c->buffers[i].buf);
    wsi_destroy(c->sc);
    wl_cs_destroy(c->wl);
    comp_free(c);
}

wl_cs_server_t *compositor_wl(compositor_t *c) { return c ? c->wl : 0; }
wsi_swapchain_t *compositor_wsi(compositor_t *c) { return c ? c->sc : 0; }
kms_display_t *compositor_display(compositor_t *c) { return c ? c->display : 0; }
int compositor_frame_count(compositor_t *c) { return c ? c->frame_count : 0; }
int compositor_last_image(compositor_t *c) { return c ? c->last_image : -1; }
