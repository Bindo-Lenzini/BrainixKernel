// tests/kms_display_test.c
//
// Host test for the kernel-side display model (src/kms_display.c). Verifies
// that the display builds the expected KMS object graph (fixed KMS_ID_* ids),
// enables the display atomically, fills the KMS control block, and that the
// high-level present/cursor operations drive atomic commits through the
// backend.
//
// Built by `make kms-display-test` (KMS_HOST_TEST).

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "kms.h"
#include "kms_display.h"

static int g_failures;
static void check(int cond, const char *msg) {
    if (!cond) { fprintf(stderr, "FAIL: %s\n", msg); g_failures++; }
    else { printf("PASS: %s\n", msg); }
}

// Mock backend: record commits and the last presented fb / cursor position.
typedef struct {
    int test_calls;
    int commit_calls;
    uint64_t present_fb;
    int present_calls;
    uint64_t cursor_x, cursor_y;
    int cursor_calls;
} mock_t;

static int mock_test(kms_device_t *dev, kms_atomic_t *at) {
    (void)at;
    mock_t *m = (mock_t *)kms_device_opaque(dev);
    m->test_calls++;
    return 1;
}
static int mock_commit(kms_device_t *dev, kms_atomic_t *at) {
    mock_t *m = (mock_t *)kms_device_opaque(dev);
    m->commit_calls++;
    // See if the plane's fb_id is in the state (a present) and/or the cursor
    // position changed.
    uint64_t v;
    if (kms_atomic_get(at, KMS_ID_PLANE0, KMS_PROP_PLANE_FB_ID, &v)) {
        m->present_fb = v;
        m->present_calls++;
    }
    if (kms_atomic_get(at, KMS_ID_PLANE_CURSOR, KMS_PROP_PLANE_CRTC_X, &v)) {
        m->cursor_x = v;
        m->cursor_calls++;
    }
    if (kms_atomic_get(at, KMS_ID_PLANE_CURSOR, KMS_PROP_PLANE_CRTC_Y, &v))
        m->cursor_y = v;
    return 1;
}
static const kms_device_ops_t mock_ops = {
    .test_atomic = mock_test,
    .commit_atomic = mock_commit,
};

static void test_display_init(void) {
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, 1280, 800, 1280*4,
                                        (void*)0x1234, 1);
    check(d != 0, "display init");
    check(kms_display_crtc(d) == KMS_ID_CRTC0, "crtc id");
    check(kms_display_plane(d) == KMS_ID_PLANE0, "plane id");
    check(kms_display_cursor_plane(d) == KMS_ID_PLANE_CURSOR, "cursor plane id");
    check(kms_display_connector(d) == KMS_ID_CONN0, "conn id");
    check(kms_display_fb(d) == KMS_ID_FB0, "fb id");
    check(kms_display_mode_w(d) == 1280 && kms_display_mode_h(d) == 800,
          "mode size");
    check((kms_display_caps(d) & KMS_CAP_ATOMIC) && (kms_display_caps(d) & KMS_CAP_CURSOR),
          "capabilities atomic+cursor");
    // The display was enabled: the backend saw the initial commit.
    check(m.commit_calls >= 1, "initial enable committed through backend");
    // CRTC active, plane wired to the fb.
    uint64_t v;
    kms_device_t *dev = kms_display_device(d);
    check(kms_prop_get(dev, KMS_ID_CRTC0, KMS_PROP_CRTC_ACTIVE, &v) && v == 1,
          "CRTC active after enable");
    check(kms_prop_get(dev, KMS_ID_PLANE0, KMS_PROP_PLANE_FB_ID, &v) && v == KMS_ID_FB0,
          "primary plane uses fb0");
    kms_display_destroy(d);
    check(1, "display destroy");
}

static void test_no_cursor(void) {
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, 1280, 800, 1280*4,
                                        (void*)0x1234, 0);
    check(d != 0, "display init without cursor");
    // The cursor plane object always exists (stable ids), but is not usable.
    check(kms_display_cursor_plane(d) == KMS_ID_PLANE_CURSOR, "cursor plane exists");
    check((kms_display_caps(d) & KMS_CAP_CURSOR) == 0, "no cursor cap");
    // Cursor ops on a cursor-less display fail cleanly.
    check(kms_display_cursor(d, 10, 10, 0) == 0, "cursor move without plane fails");
    kms_display_destroy(d);
}

static void test_present(void) {
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, 1280, 800, 1280*4,
                                        (void*)0x1234, 1);
    // The initial enable commit included a plane FB_ID update (counted as a
    // present); reset the counters so we measure only the explicit presents.
    m.present_calls = 0; m.present_fb = 0;
    // Create a second fb and present it.
    kms_device_t *dev = kms_display_device(d);
    uint32_t fb2 = kms_fb_create(dev, 1280, 800, KMS_FOURCC_XRGB8888, 0, 1280*4,
                                 (void*)0x5678);
    check(fb2 != 0, "create fb2");
    check(kms_display_present(d, fb2) == 1, "present fb2");
    check(m.present_calls == 1 && m.present_fb == fb2, "backend saw present of fb2");
    uint64_t v;
    check(kms_prop_get(dev, KMS_ID_PLANE0, KMS_PROP_PLANE_FB_ID, &v) && v == fb2,
          "plane now uses fb2");
    // Presenting the same fb is a no-op commit (succeeds).
    check(kms_display_present(d, fb2) == 1, "present same fb succeeds");
    // Invalid fb id rejected (object-ref validation).
    check(kms_display_present(d, 9999) == 0, "present invalid fb rejected");
    kms_display_destroy(d);
}

static void test_cursor_move(void) {
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, 1280, 800, 1280*4,
                                        (void*)0x1234, 1);
    check(kms_display_cursor(d, 100, 200, 0) == 1, "cursor move succeeds");
    check(m.cursor_calls == 1 && m.cursor_x == 100 && m.cursor_y == 200,
          "backend saw cursor at (100,200)");
    check(kms_display_cursor(d, 0, 0, 1) == 1, "cursor hide succeeds");
    uint64_t v;
    kms_device_t *dev = kms_display_device(d);
    check(kms_prop_get(dev, KMS_ID_PLANE_CURSOR, KMS_PROP_PLANE_FB_ID, &v) && v == 0,
          "cursor plane disabled on hide");
    kms_display_destroy(d);
}

static void test_fill_ctrl(void) {
    mock_t m; memset(&m, 0, sizeof(m));
    kms_display_t *d = kms_display_init(&mock_ops, &m, 1920, 1080, 1920*4,
                                        (void*)0xABCD, 1);
    kms_ctrl_t ctrl; memset(&ctrl, 0, sizeof(ctrl));
    check(kms_display_fill_ctrl(d, &ctrl) == 1, "fill ctrl");
    check(ctrl.magic == KMS_PROTO_MAGIC, "ctrl magic");
    check(ctrl.crtc_id == KMS_ID_CRTC0 && ctrl.plane_id == KMS_ID_PLANE0 &&
          ctrl.cursor_plane_id == KMS_ID_PLANE_CURSOR &&
          ctrl.conn_id == KMS_ID_CONN0 && ctrl.fb_id == KMS_ID_FB0,
          "ctrl object ids");
    check(ctrl.mode_w == 1920 && ctrl.mode_h == 1080 && ctrl.fb_stride == 1920*4,
          "ctrl mode + stride");
    check(ctrl.capabilities & KMS_CAP_ATOMIC, "ctrl capabilities");
    kms_display_destroy(d);
}

static void test_bad_args(void) {
    mock_t m; memset(&m, 0, sizeof(m));
    check(kms_display_init(0, &m, 1280, 800, 1280*4, (void*)0x1, 1) == 0,
          "init with null ops rejected");
    check(kms_display_init(&mock_ops, &m, 0, 800, 1280*4, (void*)0x1, 1) == 0,
          "init with zero width rejected");
    check(kms_display_init(&mock_ops, &m, 1280, 800, 1280*4, 0, 1) == 0,
          "init with null fb backing rejected");
    check(kms_display_init(&mock_ops, &m, 1280, 0, 1280*4, (void*)0x1, 1) == 0,
          "init with zero height rejected");
    check(kms_display_init(&mock_ops, &m, 1280, 800, 0, (void*)0x1, 1) == 0,
          "init with zero stride rejected");
}

int main(void) {
    test_display_init();
    test_no_cursor();
    test_present();
    test_cursor_move();
    test_fill_ctrl();
    test_bad_args();
    if (g_failures) {
        fprintf(stderr, "KMS_DISPLAY_TEST: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("all kms_display tests passed\n");
    return 0;
}
