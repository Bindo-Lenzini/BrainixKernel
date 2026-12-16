// tests/compositor_test.c
//
// Host test for the compositor runtime core (src/compositor.c). Drives the
// full display path in logic form: a client commits a surface (attach +
// damage + commit via the WL protocol), the compositor composites the
// surface's buffer into a WSI image and presents it on the KMS display (the
// mock backend sees the page-flip), and the presented pixels are verified.
// Also surface move, stacking, unregistered-buffer handling, and bad args.
//
// Built by `make compositor-test` (COMPOSITOR_HOST_TEST + KMS/WSI/WL tests).

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "compositor.h"
#include "kms_display.h"

static int g_failures;
static void check(int cond, const char *msg) {
    if (!cond) { fprintf(stderr, "FAIL: %s\n", msg); g_failures++; }
    else { printf("PASS: %s\n", msg); }
}

// Mock KMS backend (records commits + page-flips).
typedef struct { int test_calls, commit_calls, present_calls; } mock_t;
static int mock_test(kms_device_t *dev, kms_atomic_t *at) {
    (void)dev; (void)at;
    ((mock_t *)kms_device_opaque(dev))->test_calls++;
    return 1;
}
static int mock_commit(kms_device_t *dev, kms_atomic_t *at) {
    mock_t *m = (mock_t *)kms_device_opaque(dev);
    m->commit_calls++;
    uint64_t v;
    if (kms_atomic_get(at, KMS_ID_PLANE0, KMS_PROP_PLANE_FB_ID, &v))
        m->present_calls++;
    return 1;
}
static const kms_device_ops_t mock_ops = {
    .test_atomic = mock_test,
    .commit_atomic = mock_commit,
};

// Heap-backed WSI image allocator.
static dmabuf_t *mock_alloc(void *opaque, uint32_t index, uint32_t w,
                            uint32_t h, uint32_t fourcc, uint32_t stride) {
    (void)opaque; (void)index;
    void *buf = malloc((size_t)h * stride);
    return dmabuf_create(w, h, fourcc, stride, buf, buf);
}

// WL event sink (records the event count).
static void sink_fn(void *opaque, const wl_message_t *msg) {
    (void)msg;
    (*(int *)opaque)++;
}

static int send(wl_cs_server_t *s, wl_message_t *m) {
    uint8_t buf[512];
    uint32_t n = wl_encode(m, buf, sizeof(buf));
    return n != 0 && wl_cs_dispatch(s, buf, n);
}

static void fill(uint32_t *px, uint32_t w, uint32_t h, uint32_t color) {
    for (uint32_t i = 0; i < w * h; i++) px[i] = color;
}

// Create a surface via the WL compositor request.
static int create_surface(wl_cs_server_t *wl, uint32_t id) {
    wl_message_t m; memset(&m, 0, sizeof(m));
    m.object_id = WL_CS_COMPOSITOR_ID; m.opcode = WL_COMPOSITOR_CREATE_SURFACE;
    m.count = 1; m.args[0].type = WL_ARG_NEW_ID; m.args[0].u = id;
    return send(wl, &m);
}
// Attach a buffer (or 0 for NULL) at (x,y).
static int attach(wl_cs_server_t *wl, uint32_t surface, uint32_t buf,
                  int x, int y) {
    wl_message_t m; memset(&m, 0, sizeof(m));
    m.object_id = surface; m.opcode = WL_SURFACE_ATTACH; m.count = 3;
    m.args[0].type = WL_ARG_OBJECT; m.args[0].u = buf;
    m.args[1].type = WL_ARG_INT; m.args[1].i = x;
    m.args[2].type = WL_ARG_INT; m.args[2].i = y;
    return send(wl, &m);
}
static int commit(wl_cs_server_t *wl, uint32_t surface) {
    wl_message_t m; memset(&m, 0, sizeof(m));
    m.object_id = surface; m.opcode = WL_SURFACE_COMMIT; m.count = 0;
    return send(wl, &m);
}

#define IMG_W 128
#define IMG_H 64
#define IMG_STRIDE (IMG_W * 4)
#define PAT 0xAABBCCDDu   // the surface buffer's pixel value

static void test_create(void) {
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, IMG_W, IMG_H,
                                        IMG_STRIDE, (void *)0x1234, 1);
    check(d != 0, "display init");
    int ev = 0;
    compositor_t *c = compositor_create(d, IMG_W, IMG_H, KMS_FOURCC_XRGB8888,
                                        IMG_STRIDE, 2, mock_alloc, 0,
                                        sink_fn, &ev);
    check(c != 0, "compositor create");
    check(compositor_wl(c) != 0, "wl server");
    check(compositor_wsi(c) != 0, "wsi swapchain");
    check(compositor_display(c) == d, "display");
    check(compositor_frame_count(c) == 0, "frame count 0");
    check(compositor_last_image(c) == -1, "last image -1");
    compositor_destroy(c);
    kms_display_destroy(d);
}

static void test_frame_composite(void) {
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, IMG_W, IMG_H,
                                        IMG_STRIDE, (void *)0x1234, 1);
    int ev = 0;
    compositor_t *c = compositor_create(d, IMG_W, IMG_H, KMS_FOURCC_XRGB8888,
                                        IMG_STRIDE, 2, mock_alloc, 0,
                                        sink_fn, &ev);
    wl_cs_server_t *wl = compositor_wl(c);
    create_surface(wl, 10);
    // A 64x32 buffer with a known pattern.
    static uint32_t pat[64 * 32];
    fill(pat, 64, 32, PAT);
    dmabuf_t *b = dmabuf_create(64, 32, KMS_FOURCC_XRGB8888, 64 * 4,
                                pat, pat);
    check(compositor_set_buffer(c, 20, b) == 1, "register buffer");
    check(compositor_buffer(c, 20) == b, "buffer retrievable");
    attach(wl, 10, 20, 0, 0);
    commit(wl, 10);
    check(compositor_frame(c) == 1, "frame rendered");
    check(compositor_frame_count(c) == 1, "frame count 1");
    int idx = compositor_last_image(c);
    check(idx >= 0, "last image valid");
    // The presented image contains the surface's pixels.
    uint32_t *img = (uint32_t *)wsi_image_cpu(compositor_wsi(c), idx);
    check(img[0] == PAT, "pixel (0,0) is the surface color");
    check(img[31 * IMG_W + 63] == PAT, "pixel (63,31) is the surface color");
    check(img[50 * IMG_W + 100] == 0, "pixel (100,50) is background");
    check(m.present_calls >= 1, "KMS backend saw a page-flip");
    // No dirty surfaces -> no frame.
    check(compositor_frame(c) == 0, "no frame when nothing dirty");
    check(compositor_frame_count(c) == 1, "frame count unchanged");
    compositor_destroy(c);
    dmabuf_unref(b);
    kms_display_destroy(d);
}

static void test_surface_move(void) {
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, IMG_W, IMG_H,
                                        IMG_STRIDE, (void *)0x1234, 1);
    int ev = 0;
    compositor_t *c = compositor_create(d, IMG_W, IMG_H, KMS_FOURCC_XRGB8888,
                                        IMG_STRIDE, 2, mock_alloc, 0,
                                        sink_fn, &ev);
    wl_cs_server_t *wl = compositor_wl(c);
    create_surface(wl, 10);
    static uint32_t pat[64 * 32];
    fill(pat, 64, 32, PAT);
    dmabuf_t *b = dmabuf_create(64, 32, KMS_FOURCC_XRGB8888, 64 * 4, pat, pat);
    compositor_set_buffer(c, 20, b);
    attach(wl, 10, 20, 0, 0);
    commit(wl, 10);
    compositor_frame(c);
    // Move the surface and commit again.
    compositor_surface_move(c, 10, 10, 10);
    int px, py;
    check(compositor_surface_position(c, 10, &px, &py) == 1 && px == 10 && py == 10,
          "surface moved");
    attach(wl, 10, 20, 0, 0);
    commit(wl, 10);
    compositor_frame(c);
    int idx = compositor_last_image(c);
    uint32_t *img = (uint32_t *)wsi_image_cpu(compositor_wsi(c), idx);
    check(img[10 * IMG_W + 10] == PAT, "surface at (10,10)");
    check(img[0] == 0, "origin is background after move");
    check(img[41 * IMG_W + 73] == PAT, "bottom-right at (73,41)");
    compositor_destroy(c);
    dmabuf_unref(b);
    kms_display_destroy(d);
}

static void test_unregistered_buffer_no_frame(void) {
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, IMG_W, IMG_H,
                                        IMG_STRIDE, (void *)0x1234, 1);
    int ev = 0;
    compositor_t *c = compositor_create(d, IMG_W, IMG_H, KMS_FOURCC_XRGB8888,
                                        IMG_STRIDE, 2, mock_alloc, 0,
                                        sink_fn, &ev);
    wl_cs_server_t *wl = compositor_wl(c);
    create_surface(wl, 10);
    attach(wl, 10, 99, 0, 0);   // buffer 99 is not registered
    commit(wl, 10);
    check(compositor_frame(c) == 0, "no frame for an unregistered buffer");
    check(compositor_frame_count(c) == 0, "frame count 0");
    // Registering the buffer lets the frame present.
    static uint32_t pat[16 * 16];
    fill(pat, 16, 16, PAT);
    dmabuf_t *b = dmabuf_create(16, 16, KMS_FOURCC_XRGB8888, 16 * 4, pat, pat);
    compositor_set_buffer(c, 99, b);
    check(compositor_frame(c) == 1, "frame presents once buffer registered");
    compositor_destroy(c);
    dmabuf_unref(b);
    kms_display_destroy(d);
}

static void test_multiple_surfaces_stacked(void) {
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, IMG_W, IMG_H,
                                        IMG_STRIDE, (void *)0x1234, 1);
    int ev = 0;
    compositor_t *c = compositor_create(d, IMG_W, IMG_H, KMS_FOURCC_XRGB8888,
                                        IMG_STRIDE, 2, mock_alloc, 0,
                                        sink_fn, &ev);
    wl_cs_server_t *wl = compositor_wl(c);
    // Surface 10 (64x32) at (0,0), surface 11 (32x32) at (32,0) -> on top.
    create_surface(wl, 10);
    create_surface(wl, 11);
    static uint32_t a[64 * 32], bpx[32 * 32];
    fill(a, 64, 32, 0x11111111u);
    fill(bpx, 32, 32, 0x22222222u);
    dmabuf_t *da = dmabuf_create(64, 32, KMS_FOURCC_XRGB8888, 64 * 4, a, a);
    dmabuf_t *db = dmabuf_create(32, 32, KMS_FOURCC_XRGB8888, 32 * 4, bpx, bpx);
    compositor_set_buffer(c, 20, da);
    compositor_set_buffer(c, 21, db);
    // Surface 10 at (0,0), surface 11 at (32,0) (compositor-assigned).
    compositor_surface_move(c, 10, 0, 0);
    compositor_surface_move(c, 11, 32, 0);
    attach(wl, 10, 20, 0, 0); commit(wl, 10);
    attach(wl, 11, 21, 0, 0); commit(wl, 11);
    compositor_frame(c);
    int idx = compositor_last_image(c);
    uint32_t *img = (uint32_t *)wsi_image_cpu(compositor_wsi(c), idx);
    check(img[0] == 0x11111111u, "surface 10 at (0,0)");
    check(img[5 * IMG_W + 40] == 0x22222222u, "surface 11 on top at (40,5)");
    check(img[10 * IMG_W + 10] == 0x11111111u, "surface 10 visible at (10,10)");
    check(img[40 * IMG_W + 70] == 0, "outside both surfaces is background");
    compositor_destroy(c);
    dmabuf_unref(da); dmabuf_unref(db);
    kms_display_destroy(d);
}

static void test_bad_args(void) {
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, IMG_W, IMG_H,
                                        IMG_STRIDE, (void *)0x1234, 1);
    check(compositor_frame(0) == 0, "frame null safe");
    check(compositor_create(0, IMG_W, IMG_H, KMS_FOURCC_XRGB8888, IMG_STRIDE,
                            2, mock_alloc, 0, sink_fn, 0) == 0,
          "create null display rejected");
    check(compositor_create(d, IMG_W, IMG_H, KMS_FOURCC_XRGB8888, IMG_STRIDE,
                            2, 0, 0, sink_fn, 0) == 0,
          "create null allocator rejected");
    check(compositor_set_buffer(0, 1, 0) == 0, "set_buffer null safe");
    check(compositor_surface_position(0, 1, 0, 0) == 0, "position null safe");
    kms_display_destroy(d);
}

int main(void) {
    test_create();
    test_frame_composite();
    test_surface_move();
    test_unregistered_buffer_no_frame();
    test_multiple_surfaces_stacked();
    test_bad_args();
    if (g_failures) {
        fprintf(stderr, "COMPOSITOR_TEST: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("all compositor tests passed\n");
    return 0;
}
