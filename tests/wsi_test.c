// tests/wsi_test.c
//
// Host test for the from-scratch Vulkan-style WSI swapchain (src/wsi.c).
// Verifies image pool lifecycle, acquire/release, and that a present imports
// the image's dma-buf as a KMS framebuffer and scans it out through the atomic
// KMS layer (the display backend sees the page-flip).
//
// Built by `make wsi-test` (WSI_HOST_TEST + KMS_HOST_TEST).

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "wsi.h"
#include "kms_display.h"

static int g_failures;
static void check(int cond, const char *msg) {
    if (!cond) { fprintf(stderr, "FAIL: %s\n", msg); g_failures++; }
    else { printf("PASS: %s\n", msg); }
}

// Mock KMS backend.
typedef struct { int test_calls, commit_calls; int present_calls; } mock_t;
static int mock_test(kms_device_t *dev, kms_atomic_t *at) {
    (void)dev; (void)at;
    ((mock_t *)kms_device_opaque(dev))->test_calls++;
    return 1;
}
static int mock_commit(kms_device_t *dev, kms_atomic_t *at) {
    (void)at;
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

// Heap-backed image allocator (the host analogue of a VMO-backed dmabuf).
typedef struct { int allocs; int bytes; } alloc_state_t;
static dmabuf_t *mock_alloc(void *opaque, uint32_t index, uint32_t w,
                            uint32_t h, uint32_t fourcc, uint32_t stride) {
    (void)index;
    alloc_state_t *st = (alloc_state_t *)opaque;
    st->allocs++;
    st->bytes += (int)(h * stride);
    void *buf = malloc((size_t)h * stride);
    return dmabuf_create(w, h, fourcc, stride, buf, buf);
}

static void test_wsi_create(void) {
    alloc_state_t st; memset(&st, 0, sizeof(st));
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, 1280, 800, 1280*4,
                                        (void*)0x1234, 1);
    check(d != 0, "display init");
    kms_device_t *dev = kms_display_device(d);
    wsi_swapchain_t *sc = wsi_create(dev, 1280, 800, KMS_FOURCC_XRGB8888,
                                     1280*4, 3, mock_alloc, &st);
    check(sc != 0, "wsi create");
    check(wsi_count(sc) == 3, "wsi count 3");
    check(wsi_width(sc) == 1280 && wsi_height(sc) == 800, "wsi geometry");
    check(st.allocs == 3, "allocator called 3x");
    // All three images present.
    for (int i = 0; i < 3; i++) {
        check(wsi_image_dmabuf(sc, i) != 0, "image dmabuf exists");
        check(wsi_image_cpu(sc, i) != 0, "image cpu addr exists");
    }
    wsi_destroy(sc);
    kms_display_destroy(d);
}

static void test_acquire_release(void) {
    alloc_state_t st; memset(&st, 0, sizeof(st));
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, 1280, 800, 1280*4,
                                        (void*)0x1234, 1);
    wsi_swapchain_t *sc = wsi_create(kms_display_device(d), 1280, 800,
                                     KMS_FOURCC_XRGB8888, 1280*4, 3,
                                     mock_alloc, &st);
    // Acquire all 3, then none free.
    int a0 = wsi_acquire(sc), a1 = wsi_acquire(sc), a2 = wsi_acquire(sc);
    check(a0 >= 0 && a1 >= 0 && a2 >= 0, "acquire 3 images");
    check(a0 != a1 && a1 != a2 && a0 != a2, "acquired indices distinct");
    check(wsi_acquire(sc) == -1, "no free image when all acquired");
    // Release one, then it can be re-acquired.
    wsi_release(sc, a0);
    int a3 = wsi_acquire(sc);
    check(a3 == a0, "released image re-acquired");
    wsi_destroy(sc);
    kms_display_destroy(d);
}

static void test_present(void) {
    alloc_state_t st; memset(&st, 0, sizeof(st));
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, 1280, 800, 1280*4,
                                        (void*)0x1234, 1);
    m.present_calls = 0; m.commit_calls = 0;
    kms_device_t *dev = kms_display_device(d);
    wsi_swapchain_t *sc = wsi_create(dev, 1280, 800, KMS_FOURCC_XRGB8888,
                                     1280*4, 2, mock_alloc, &st);
    int idx = wsi_acquire(sc);
    check(idx >= 0, "acquire image");
    check(wsi_present(sc, idx, d) == 1, "present image");
    check(m.present_calls == 1, "backend saw a page-flip (present)");
    uint64_t v;
    check(kms_prop_get(dev, KMS_ID_PLANE0, KMS_PROP_PLANE_FB_ID, &v) && v != 0,
          "display plane now uses the image's fb");
    // The fb is dmabuf-backed and imports the image's buffer.
    check(kms_fb_dmabuf(dev, (uint32_t)v) == wsi_image_dmabuf(sc, idx),
          "presented fb is backed by the image's dma-buf");
    wsi_release(sc, idx);
    // Present a second image (the other buffer).
    int idx2 = wsi_acquire(sc);
    check(idx2 >= 0 && idx2 != idx, "acquire second image");
    check(wsi_present(sc, idx2, d) == 1, "present second image");
    check(m.present_calls == 2, "backend saw second present");
    wsi_release(sc, idx2);
    wsi_destroy(sc);
    kms_display_destroy(d);
}

static void test_bad_args(void) {
    alloc_state_t st; memset(&st, 0, sizeof(st));
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, 1280, 800, 1280*4,
                                        (void*)0x1234, 1);
    kms_device_t *dev = kms_display_device(d);
    check(wsi_create(0, 1280, 800, KMS_FOURCC_XRGB8888, 1280*4, 2,
                     mock_alloc, &st) == 0, "wsi null dev rejected");
    check(wsi_create(dev, 0, 800, KMS_FOURCC_XRGB8888, 1280*4, 2,
                     mock_alloc, &st) == 0, "wsi zero width rejected");
    check(wsi_create(dev, 1280, 800, KMS_FOURCC_XRGB8888, 1280*4, 0,
                     mock_alloc, &st) == 0, "wsi zero count rejected");
    check(wsi_create(dev, 1280, 800, KMS_FOURCC_XRGB8888, 1280*4, 2,
                     0, &st) == 0, "wsi null allocator rejected");
    wsi_destroy(0);   // must be safe
    check(wsi_acquire(0) == -1, "wsi_acquire null safe");
    check(wsi_image_cpu(0, 0) == 0, "wsi_image_cpu null safe");
    check(wsi_present(0, 0, d) == 0, "wsi_present null safe");
    kms_display_destroy(d);
}

int main(void) {
    test_wsi_create();
    test_acquire_release();
    test_present();
    test_bad_args();
    if (g_failures) {
        fprintf(stderr, "WSI_TEST: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("all wsi tests passed\n");
    return 0;
}
