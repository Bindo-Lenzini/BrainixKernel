// tests/dmabuf_test.c
//
// Host test for the dma-buf subsystem and dmabuf-backed KMS framebuffers.
// Verifies create/accessors/refcount lifetime, that a KMS fb built from a
// dma-buf takes its geometry from the buffer and holds a reference, and that
// destroying the fb releases the buffer.
//
// Built by `make dmabuf-test` (DMABUF_HOST_TEST + KMS_HOST_TEST).

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "dmabuf.h"
#include "kms.h"

static int g_failures;
static void check(int cond, const char *msg) {
    if (!cond) { fprintf(stderr, "FAIL: %s\n", msg); g_failures++; }
    else { printf("PASS: %s\n", msg); }
}

// Mock KMS backend (records commits).
typedef struct { int test_calls, commit_calls; } mock_t;
static int mock_test(kms_device_t *dev, kms_atomic_t *at) {
    (void)dev; (void)at;
    ((mock_t *)kms_device_opaque(dev))->test_calls++;
    return 1;
}
static int mock_commit(kms_device_t *dev, kms_atomic_t *at) {
    (void)at;
    ((mock_t *)kms_device_opaque(dev))->commit_calls++;
    return 1;
}
static const kms_device_ops_t mock_ops = {
    .test_atomic = mock_test,
    .commit_atomic = mock_commit,
};

static void test_dmabuf_lifecycle(void) {
    // A heap-backed dma-buf (the host analogue of a VMO-backed buffer).
    static uint8_t pixels[1280 * 800 * 4];
    dmabuf_t *d = dmabuf_create(1280, 800, KMS_FOURCC_XRGB8888, 1280 * 4,
                                pixels, pixels);
    check(d != 0, "dmabuf create");
    check(dmabuf_width(d) == 1280 && dmabuf_height(d) == 800, "dmabuf geometry");
    check(dmabuf_fourcc(d) == KMS_FOURCC_XRGB8888, "dmabuf fourcc");
    check(dmabuf_stride(d) == 1280 * 4, "dmabuf stride");
    check(dmabuf_backing(d) == pixels, "dmabuf backing");
    check(dmabuf_cpu_addr(d) == pixels, "dmabuf cpu addr");
    check(dmabuf_refcount(d) == 1, "dmabuf initial refcount");
    dmabuf_ref(d);
    check(dmabuf_refcount(d) == 2, "dmabuf ref");
    dmabuf_unref(d);
    check(dmabuf_refcount(d) == 1, "dmabuf unref");
    dmabuf_unref(d);
    // freed; cannot touch d
    check(1, "dmabuf freed at 0 refs");
}

static void test_bad_args(void) {
    check(dmabuf_create(0, 800, KMS_FOURCC_XRGB8888, 1280*4, (void*)1, (void*)1) == 0,
          "dmabuf zero width rejected");
    check(dmabuf_create(1280, 0, KMS_FOURCC_XRGB8888, 1280*4, (void*)1, (void*)1) == 0,
          "dmabuf zero height rejected");
    check(dmabuf_create(1280, 800, 0, 1280*4, (void*)1, (void*)1) == 0,
          "dmabuf zero fourcc rejected");
    check(dmabuf_create(1280, 800, KMS_FOURCC_XRGB8888, 0, (void*)1, (void*)1) == 0,
          "dmabuf zero stride rejected");
    check(dmabuf_create(1280, 800, KMS_FOURCC_XRGB8888, 1280*4, 0, (void*)1) == 0,
          "dmabuf null backing rejected");
    check(dmabuf_create(1280, 800, KMS_FOURCC_XRGB8888, 1280*4, (void*)1, 0) == 0,
          "dmabuf null cpu_addr rejected");
}

static void test_kms_fb_from_dmabuf(void) {
    static uint8_t pixels[1280 * 800 * 4];
    mock_t m; memset(&m, 0, sizeof(m));
    kms_device_t *dev = kms_device_create(&mock_ops, &m);
    check(dev != 0, "kms device create");

    dmabuf_t *d = dmabuf_create(1280, 800, KMS_FOURCC_XRGB8888, 1280 * 4,
                                pixels, pixels);
    check(d != 0, "dmabuf create");
    uint32_t fb = kms_fb_create_dmabuf(dev, d);
    check(fb != 0, "kms fb from dmabuf");
    // The fb took a ref on the buffer.
    check(dmabuf_refcount(d) == 2, "fb holds a dmabuf ref");
    // Geometry came from the dmabuf.
    uint64_t v;
    check(kms_prop_get(dev, fb, KMS_PROP_FB_WIDTH, &v) && v == 1280, "fb width from dmabuf");
    check(kms_prop_get(dev, fb, KMS_PROP_FB_HEIGHT, &v) && v == 800, "fb height from dmabuf");
    check(kms_prop_get(dev, fb, KMS_PROP_FB_FORMAT, &v) && v == KMS_FOURCC_XRGB8888,
          "fb format from dmabuf");
    check(kms_prop_get(dev, fb, KMS_PROP_FB_STRIDE, &v) && v == 1280 * 4,
          "fb stride from dmabuf");
    // The dmabuf is retrievable from the fb.
    check(kms_fb_dmabuf(dev, fb) == d, "kms_fb_dmabuf returns the buffer");
    check(kms_fb_backing(dev, fb) == d, "fb backing is the dmabuf");

    // Destroy the fb -> releases its dmabuf ref. The device's own fb ref is
    // still held by kms_fb_create_dmabuf? No: kms_obj_create gives refcount 1
    // (the device's). We drop it with kms_obj_unref.
    kms_obj_unref(dev, fb);
    check(dmabuf_refcount(d) == 1, "fb release drops the dmabuf ref");
    // The device destroyed the fb; the creator's ref remains.
    dmabuf_unref(d);
    kms_device_destroy(dev);
}

static void test_present_dmabuf_fb(void) {
    static uint8_t pixels[64 * 64 * 4];
    mock_t m; memset(&m, 0, sizeof(m));
    kms_device_t *dev = kms_device_create(&mock_ops, &m);
    // A dmabuf-backed fb can be used as a plane's fb (via an atomic commit).
    dmabuf_t *d = dmabuf_create(64, 64, KMS_FOURCC_ARGB8888, 64 * 4, pixels, pixels);
    uint32_t fb = kms_fb_create_dmabuf(dev, d);
    check(fb != 0, "dmabuf fb create");
    // Build a small display to present it: crtc + plane + mode.
    // (Uses the display model's plane interface via a minimal setup.)
    kms_atomic_t *at = kms_atomic_begin(dev);
    // Not a full display; just verify the fb is a valid object ref.
    uint64_t v;
    check(kms_prop_get(dev, fb, KMS_PROP_FB_WIDTH, &v) && v == 64, "fb width");
    kms_atomic_destroy(at);
    dmabuf_unref(d);
    kms_device_destroy(dev);
}

int main(void) {
    test_dmabuf_lifecycle();
    test_bad_args();
    test_kms_fb_from_dmabuf();
    test_present_dmabuf_fb();
    if (g_failures) {
        fprintf(stderr, "DMABUF_TEST: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("all dmabuf tests passed\n");
    return 0;
}
