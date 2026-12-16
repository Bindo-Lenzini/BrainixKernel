// tests/kms_test.c
//
// Host test for the atomic KMS core (src/kms.c). The core is pure logic with
// no hardware, so this exercises the whole atomic state machine:
//
//   - device/object lifecycle (create, refcount, destroy at 0)
//   - property get/set (immutable rejection, range clamp, object-ref validation)
//   - atomic state (add/overwrite, object-reference holding, TEST_ONLY vs real)
//   - validation rejections (plane without CRTC, inactive CRTC, mode change
//     without ALLOW_MODESET, source rect out of fb, connector wired to a dead
//     CRTC, primary plane size mismatch)
//   - commit semantics (backend test always consulted; commit only on real
//     commit; device state unchanged on backend refusal)
//   - object-reference lifetime (a plane keeps its fb alive; destroying the
//     plane releases the fb)
//   - multi-plane z-order + overlay fitting + blob modes
//
// Built by `make kms-test` (KMS_HOST_TEST) and linked with -lm-free pure C.

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "kms.h"

static int g_failures;

static void check(int cond, const char *msg) {
    if (!cond) { fprintf(stderr, "FAIL: %s\n", msg); g_failures++; }
    else { printf("PASS: %s\n", msg); }
}

// ---------------------------------------------------------------------------
// Test object interfaces (what the kernel would register for the display).
// ---------------------------------------------------------------------------
static const kms_prop_def_t crtc_defs[] = {
    { .id = KMS_PROP_CRTC_ACTIVE,   .kind = KMS_PROP_BOOL,  .name = "active" },
    { .id = KMS_PROP_CRTC_MODE_ID,  .kind = KMS_PROP_BLOB,  .name = "mode" },
    { .id = KMS_PROP_CRTC_VBLANK,   .kind = KMS_PROP_BOOL,
      .flags = KMS_PROP_IMMUTABLE,  .name = "vblank" },
};
static const kms_prop_def_t plane_defs[] = {
    { .id = KMS_PROP_PLANE_FB_ID,   .kind = KMS_PROP_OBJECT,
      .target_kind = KMS_OBJ_FB,    .name = "fb" },
    { .id = KMS_PROP_PLANE_CRTC_ID, .kind = KMS_PROP_OBJECT,
      .target_kind = KMS_OBJ_CRTC,  .name = "crtc" },
    { .id = KMS_PROP_PLANE_CRTC_X,  .kind = KMS_PROP_U32,
      .flags = KMS_PROP_RANGE, .min = 0, .max = 0xFFFF, .name = "crtc_x" },
    { .id = KMS_PROP_PLANE_CRTC_Y,  .kind = KMS_PROP_U32,
      .flags = KMS_PROP_RANGE, .min = 0, .max = 0xFFFF, .name = "crtc_y" },
    { .id = KMS_PROP_PLANE_CRTC_W,  .kind = KMS_PROP_U32,
      .flags = KMS_PROP_RANGE, .min = 0, .max = 0xFFFF, .name = "crtc_w" },
    { .id = KMS_PROP_PLANE_CRTC_H,  .kind = KMS_PROP_U32,
      .flags = KMS_PROP_RANGE, .min = 0, .max = 0xFFFF, .name = "crtc_h" },
    { .id = KMS_PROP_PLANE_SRC_X,   .kind = KMS_PROP_U32, .name = "src_x" },
    { .id = KMS_PROP_PLANE_SRC_Y,   .kind = KMS_PROP_U32, .name = "src_y" },
    { .id = KMS_PROP_PLANE_SRC_W,   .kind = KMS_PROP_U32, .name = "src_w" },
    { .id = KMS_PROP_PLANE_SRC_H,   .kind = KMS_PROP_U32, .name = "src_h" },
    { .id = KMS_PROP_PLANE_ZPOS,    .kind = KMS_PROP_U32, .name = "zpos" },
    { .id = KMS_PROP_PLANE_ROTATION,.kind = KMS_PROP_U32, .name = "rotation" },
    { .id = KMS_PROP_PLANE_BLEND,   .kind = KMS_PROP_U32, .name = "blend" },
    { .id = KMS_PROP_PLANE_TYPE,    .kind = KMS_PROP_ENUM,
      .flags = KMS_PROP_IMMUTABLE,  .name = "type" },
};
static const kms_prop_def_t conn_defs[] = {
    { .id = KMS_PROP_CONN_CRTC_ID,  .kind = KMS_PROP_OBJECT,
      .target_kind = KMS_OBJ_CRTC,  .name = "crtc" },
    { .id = KMS_PROP_CONN_DPMS,     .kind = KMS_PROP_ENUM,  .name = "dpms" },
    { .id = KMS_PROP_CONN_CONNECTED,.kind = KMS_PROP_BOOL,
      .flags = KMS_PROP_IMMUTABLE,  .name = "connected" },
};

#define CRTC_DEFS_COUNT (sizeof(crtc_defs)/sizeof(crtc_defs[0]))
#define PLANE_DEFS_COUNT (sizeof(plane_defs)/sizeof(plane_defs[0]))
#define CONN_DEFS_COUNT (sizeof(conn_defs)/sizeof(conn_defs[0]))

// ---------------------------------------------------------------------------
// Test device backend.
// ---------------------------------------------------------------------------
typedef struct {
    int test_calls;
    int commit_calls;
    int test_fail;      // force test_atomic to return 0
    int commit_fail;    // force commit_atomic to return 0
    uint64_t last_fb;   // fb id seen by the last commit
} tb_t;

static int tb_test(kms_device_t *dev, kms_atomic_t *at) {
    (void)at;
    tb_t *b = (tb_t *)kms_device_opaque(dev);
    b->test_calls++;
    return !b->test_fail;
}
static int tb_commit(kms_device_t *dev, kms_atomic_t *at) {
    tb_t *b = (tb_t *)kms_device_opaque(dev);
    b->commit_calls++;
    kms_atomic_get(at, 0, 0, &b->last_fb);   // (no such update; keep 0)
    return !b->commit_fail;
}
static const kms_device_ops_t tb_ops = {
    .test_atomic = tb_test,
    .commit_atomic = tb_commit,
};

// Build a display: a mode blob, a framebuffer, a primary plane, a CRTC, and a
// connector, all wired and enabled via one atomic commit. Returns the object
// ids.
static int build_display(kms_device_t *dev, uint32_t *mode, uint32_t *fb,
                         uint32_t *plane, uint32_t *crtc, uint32_t *conn,
                         int active) {
    kms_mode_t m = { .hdisplay = 1280, .vdisplay = 800,
                     .htotal = 1280, .vtotal = 800,
                     .clock_khz = 200000, .vrefresh_milli = 60000 };
    *mode = kms_blob_create(dev, &m, sizeof(m));
    if (!*mode) return 0;
    uint32_t stride = 1280 * 4;
    *fb = kms_fb_create(dev, 1280, 800, KMS_FOURCC_XRGB8888, 0, stride, (void *)0x1234);
    if (!*fb) return 0;
    *plane = kms_obj_create(dev, KMS_OBJ_PLANE, plane_defs, PLANE_DEFS_COUNT);
    *crtc  = kms_obj_create(dev, KMS_OBJ_CRTC,  crtc_defs,  CRTC_DEFS_COUNT);
    *conn  = kms_obj_create(dev, KMS_OBJ_CONNECTOR, conn_defs, CONN_DEFS_COUNT);
    if (!*plane || !*crtc || !*conn) return 0;
    // The plane type is immutable; set it at creation.
    kms_prop_set_initial(dev, *plane, KMS_PROP_PLANE_TYPE, KMS_PLANE_PRIMARY);
    kms_prop_set_initial(dev, *conn, KMS_PROP_CONN_CONNECTED, 1);

    // Enable the CRTC + plane + connector with one atomic commit.
    kms_atomic_t *at = kms_atomic_begin(dev);
    kms_atomic_set_flags(at, KMS_ATOMIC_ALLOW_MODESET);
    kms_atomic_add(at, *crtc, KMS_PROP_CRTC_ACTIVE, active);
    kms_atomic_add(at, *crtc, KMS_PROP_CRTC_MODE_ID, *mode);
    kms_atomic_add(at, *plane, KMS_PROP_PLANE_FB_ID, *fb);
    kms_atomic_add(at, *plane, KMS_PROP_PLANE_CRTC_ID, *crtc);
    kms_atomic_add(at, *plane, KMS_PROP_PLANE_CRTC_X, 0);
    kms_atomic_add(at, *plane, KMS_PROP_PLANE_CRTC_Y, 0);
    kms_atomic_add(at, *plane, KMS_PROP_PLANE_CRTC_W, 1280);
    kms_atomic_add(at, *plane, KMS_PROP_PLANE_CRTC_H, 800);
    kms_atomic_add(at, *plane, KMS_PROP_PLANE_SRC_X, 0);
    kms_atomic_add(at, *plane, KMS_PROP_PLANE_SRC_Y, 0);
    kms_atomic_add(at, *plane, KMS_PROP_PLANE_SRC_W, 1280u << 16);
    kms_atomic_add(at, *plane, KMS_PROP_PLANE_SRC_H, 800u << 16);
    kms_atomic_add(at, *conn, KMS_PROP_CONN_CRTC_ID, *crtc);
    int ok = kms_atomic_commit(at);
    kms_atomic_destroy(at);
    return ok;
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

static void test_device_lifecycle(void) {
    tb_t b; memset(&b, 0, sizeof(b));
    kms_device_t *dev = kms_device_create(&tb_ops, &b);
    check(dev != 0, "device create");
    check(kms_device_opaque(dev) == &b, "device opaque");
    check(kms_obj_count(dev, KMS_OBJ_DRIVER) == 1, "driver object exists");
    uint32_t driver = kms_obj_id_at(dev, KMS_OBJ_DRIVER, 0);
    check(driver == 1, "driver object is id 1");
    kms_obj_unref(dev, driver);
    check(kms_obj_count(dev, KMS_OBJ_DRIVER) == 0, "driver destroyed at 0 refs");
    kms_device_destroy(dev);
    check(1, "device destroy");
}

static void test_property_access(void) {
    tb_t b; memset(&b, 0, sizeof(b));
    kms_device_t *dev = kms_device_create(&tb_ops, &b);
    uint32_t crtc = kms_obj_create(dev, KMS_OBJ_CRTC, crtc_defs, CRTC_DEFS_COUNT);
    uint64_t v;
    check(kms_prop_set(dev, crtc, KMS_PROP_CRTC_ACTIVE, 1) == 1, "set active");
    check(kms_prop_get(dev, crtc, KMS_PROP_CRTC_ACTIVE, &v) == 1 && v == 1,
          "get active");
    // Immutable rejected.
    check(kms_prop_set(dev, crtc, KMS_PROP_CRTC_VBLANK, 1) == 0,
          "immutable prop rejected");
    // Unknown prop/object rejected.
    check(kms_prop_set(dev, crtc, 9999, 1) == 0, "unknown prop rejected");
    check(kms_prop_set(dev, 9999, KMS_PROP_CRTC_ACTIVE, 1) == 0,
          "unknown object rejected");
    // Object-ref property must reference a real object of the right kind.
    {
        uint32_t plane = kms_obj_create(dev, KMS_OBJ_PLANE, plane_defs, PLANE_DEFS_COUNT);
        check(plane != 0, "create plane for object-ref test");
        check(kms_prop_set(dev, plane, KMS_PROP_PLANE_FB_ID, 9999) == 0,
              "object-ref to nonexistent rejected");
        check(kms_prop_set(dev, plane, KMS_PROP_PLANE_FB_ID, crtc) == 0,
              "object-ref to wrong kind rejected");
    }
    kms_device_destroy(dev);
}

static void test_range_clamp(void) {
    tb_t b; memset(&b, 0, sizeof(b));
    kms_device_t *dev = kms_device_create(&tb_ops, &b);
    uint32_t plane = kms_obj_create(dev, KMS_OBJ_PLANE, plane_defs, PLANE_DEFS_COUNT);
    uint64_t v;
    check(kms_prop_set(dev, plane, KMS_PROP_PLANE_CRTC_X, 0x100000) == 1,
          "set out-of-range value succeeds (clamped)");
    check(kms_prop_get(dev, plane, KMS_PROP_PLANE_CRTC_X, &v) == 1 && v == 0xFFFF,
          "value clamped to max");
    kms_device_destroy(dev);
}

static void test_atomic_state(void) {
    tb_t b; memset(&b, 0, sizeof(b));
    kms_device_t *dev = kms_device_create(&tb_ops, &b);
    uint32_t crtc = kms_obj_create(dev, KMS_OBJ_CRTC, crtc_defs, CRTC_DEFS_COUNT);
    kms_atomic_t *at = kms_atomic_begin(dev);
    check(at != 0, "atomic begin");
    check(kms_atomic_add(at, crtc, KMS_PROP_CRTC_ACTIVE, 1) == 1, "add update");
    // Overwrite.
    check(kms_atomic_add(at, crtc, KMS_PROP_CRTC_ACTIVE, 0) == 1, "overwrite update");
    uint64_t v;
    check(kms_atomic_get(at, crtc, KMS_PROP_CRTC_ACTIVE, &v) == 1 && v == 0,
          "overwritten value read back");
    // Invalid object/prop/immutable rejected.
    check(kms_atomic_add(at, 9999, KMS_PROP_CRTC_ACTIVE, 1) == 0,
          "atomic add bad object rejected");
    check(kms_atomic_add(at, crtc, 9999, 1) == 0, "atomic add bad prop rejected");
    check(kms_atomic_add(at, crtc, KMS_PROP_CRTC_VBLANK, 1) == 0,
          "atomic add immutable rejected");
    kms_atomic_destroy(at);
    kms_device_destroy(dev);
}

static void test_test_only_commit(void) {
    tb_t b; memset(&b, 0, sizeof(b));
    kms_device_t *dev = kms_device_create(&tb_ops, &b);
    uint32_t mode, fb, plane, crtc, conn;
    check(build_display(dev, &mode, &fb, &plane, &crtc, &conn, 1),
          "build display (real commit)");
    check(b.test_calls == 1 && b.commit_calls == 1, "backend called once");
    // TEST_ONLY: backend->test consulted, commit NOT called, state unchanged.
    kms_atomic_t *at = kms_atomic_begin(dev);
    kms_atomic_set_flags(at, KMS_ATOMIC_TEST_ONLY);
    kms_atomic_add(at, fb, KMS_PROP_FB_STRIDE, 0);   // immutable -> reject
    // Build a valid test-only commit (move the plane).
    kms_atomic_add(at, plane, KMS_PROP_PLANE_CRTC_X, 10);
    check(kms_atomic_commit(at) == 1, "TEST_ONLY commit succeeds");
    check(b.test_calls == 2, "TEST_ONLY consulted backend test");
    check(b.commit_calls == 1, "TEST_ONLY did not call backend commit");
    uint64_t v;
    check(kms_prop_get(dev, plane, KMS_PROP_PLANE_CRTC_X, &v) == 1 && v == 0,
          "TEST_ONLY left device state unchanged");
    kms_atomic_destroy(at);
    kms_device_destroy(dev);
}

static void test_real_commit_updates_state(void) {
    tb_t b; memset(&b, 0, sizeof(b));
    kms_device_t *dev = kms_device_create(&tb_ops, &b);
    uint32_t mode, fb, plane, crtc, conn;
    check(build_display(dev, &mode, &fb, &plane, &crtc, &conn, 1), "build display");
    kms_atomic_t *at = kms_atomic_begin(dev);
    kms_atomic_add(at, plane, KMS_PROP_PLANE_CRTC_X, 42);
    check(kms_atomic_commit(at) == 1, "real commit succeeds");
    check(b.test_calls == 2 && b.commit_calls == 2, "real commit called backend");
    uint64_t v;
    check(kms_prop_get(dev, plane, KMS_PROP_PLANE_CRTC_X, &v) == 1 && v == 42,
          "device state updated");
    kms_atomic_destroy(at);
    kms_device_destroy(dev);
}

static void test_backend_refusal(void) {
    tb_t b; memset(&b, 0, sizeof(b));
    kms_device_t *dev = kms_device_create(&tb_ops, &b);
    uint32_t mode, fb, plane, crtc, conn;
    check(build_display(dev, &mode, &fb, &plane, &crtc, &conn, 1), "build display");
    // Backend refuses a commit: the device state must be unchanged.
    b.commit_fail = 1;
    kms_atomic_t *at = kms_atomic_begin(dev);
    kms_atomic_add(at, plane, KMS_PROP_PLANE_CRTC_X, 42);
    check(kms_atomic_commit(at) == 0, "commit fails when backend refuses");
    uint64_t v;
    check(kms_prop_get(dev, plane, KMS_PROP_PLANE_CRTC_X, &v) == 1 && v == 0,
          "device state unchanged after backend refusal");
    kms_atomic_destroy(at);
    kms_device_destroy(dev);
}

static void test_validation(void) {
    tb_t b; memset(&b, 0, sizeof(b));
    kms_device_t *dev = kms_device_create(&tb_ops, &b);
    uint32_t mode, fb, plane, crtc, conn;
    check(build_display(dev, &mode, &fb, &plane, &crtc, &conn, 1), "build display");

    // 1. Plane with a fb but no CRTC.
    {
        kms_atomic_t *at = kms_atomic_begin(dev);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_CRTC_ID, 0);
        check(kms_atomic_commit(at) == 0, "plane fb without CRTC rejected");
        kms_atomic_destroy(at);
    }
    // 2. Deactivating a CRTC that a plane uses.
    {
        kms_atomic_t *at = kms_atomic_begin(dev);
        kms_atomic_add(at, crtc, KMS_PROP_CRTC_ACTIVE, 0);
        check(kms_atomic_commit(at) == 0, "inactive CRTC with plane rejected");
        kms_atomic_destroy(at);
    }
    // 3. Source rect out of fb bounds.
    {
        kms_atomic_t *at = kms_atomic_begin(dev);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_SRC_W, (100000u << 16));
        check(kms_atomic_commit(at) == 0, "source rect beyond fb rejected");
        kms_atomic_destroy(at);
    }
    // 4. Primary plane size != mode.
    {
        kms_atomic_t *at = kms_atomic_begin(dev);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_CRTC_W, 640);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_CRTC_H, 400);
        check(kms_atomic_commit(at) == 0, "primary plane size mismatch rejected");
        kms_atomic_destroy(at);
    }
    // 5. Connector wired to a deactivated CRTC.
    {
        kms_atomic_t *at = kms_atomic_begin(dev);
        // Deactivate the CRTC and detach the plane in the same commit (the CRTC
        // becomes inactive, so the connector wiring is invalid).
        kms_atomic_add(at, crtc, KMS_PROP_CRTC_ACTIVE, 0);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_FB_ID, 0);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_CRTC_ID, 0);
        // The connector still points at the now-inactive CRTC.
        check(kms_atomic_commit(at) == 0, "connector wired to inactive CRTC rejected");
        kms_atomic_destroy(at);
    }
    // 6. Valid disable: deactivate the CRTC AND detach the plane AND unwire the
    //    connector in one atomic commit.
    {
        kms_atomic_t *at = kms_atomic_begin(dev);
        kms_atomic_add(at, crtc, KMS_PROP_CRTC_ACTIVE, 0);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_FB_ID, 0);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_CRTC_ID, 0);
        kms_atomic_add(at, conn, KMS_PROP_CONN_CRTC_ID, 0);
        check(kms_atomic_commit(at) == 1, "valid disable commit succeeds");
        kms_atomic_destroy(at);
    }
    // 7. Mode change without ALLOW_MODESET is rejected.
    {
        // Re-enable with the same mode, then try to switch modes without the
        // ALLOW_MODESET flag.
        kms_atomic_t *at = kms_atomic_begin(dev);
        kms_atomic_set_flags(at, KMS_ATOMIC_ALLOW_MODESET);
        kms_atomic_add(at, crtc, KMS_PROP_CRTC_ACTIVE, 1);
        kms_atomic_add(at, crtc, KMS_PROP_CRTC_MODE_ID, mode);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_FB_ID, fb);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_CRTC_ID, crtc);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_CRTC_W, 1280);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_CRTC_H, 800);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_SRC_W, 1280u << 16);
        kms_atomic_add(at, plane, KMS_PROP_PLANE_SRC_H, 800u << 16);
        kms_atomic_add(at, conn, KMS_PROP_CONN_CRTC_ID, crtc);
        check(kms_atomic_commit(at) == 1, "re-enable with same mode");
        kms_atomic_destroy(at);
    }
    {
        // A different mode blob, committed WITHOUT ALLOW_MODESET.
        kms_mode_t m2 = { .hdisplay = 1024, .vdisplay = 768,
                          .htotal = 1024, .vtotal = 768,
                          .clock_khz = 150000, .vrefresh_milli = 60000 };
        uint32_t mode2 = kms_blob_create(dev, &m2, sizeof(m2));
        kms_atomic_t *at = kms_atomic_begin(dev);
        kms_atomic_add(at, crtc, KMS_PROP_CRTC_MODE_ID, mode2);
        check(kms_atomic_commit(at) == 0, "mode change without ALLOW_MODESET rejected");
        kms_atomic_destroy(at);
        // With ALLOW_MODESET it succeeds.
        kms_atomic_t *at2 = kms_atomic_begin(dev);
        kms_atomic_set_flags(at2, KMS_ATOMIC_ALLOW_MODESET);
        kms_atomic_add(at2, crtc, KMS_PROP_CRTC_MODE_ID, mode2);
        kms_atomic_add(at2, plane, KMS_PROP_PLANE_CRTC_W, 1024);
        kms_atomic_add(at2, plane, KMS_PROP_PLANE_CRTC_H, 768);
        kms_atomic_add(at2, plane, KMS_PROP_PLANE_SRC_W, 1024u << 16);
        kms_atomic_add(at2, plane, KMS_PROP_PLANE_SRC_H, 768u << 16);
        check(kms_atomic_commit(at2) == 1, "mode change with ALLOW_MODESET succeeds");
        kms_atomic_destroy(at2);
    }
    kms_device_destroy(dev);
}

static void test_object_ref_lifetime(void) {
    tb_t b; memset(&b, 0, sizeof(b));
    kms_device_t *dev = kms_device_create(&tb_ops, &b);
    uint32_t mode, fb, plane, crtc, conn;
    check(build_display(dev, &mode, &fb, &plane, &crtc, &conn, 1), "build display");
    // The plane holds a ref on the fb. Dropping the device's own ref (by
    // unref'ing the fb once) must NOT destroy it while the plane uses it.
    kms_obj_unref(dev, fb);
    check(kms_obj_lookup(dev, fb) != 0, "fb alive while plane references it");
    // Now disable the plane (release its fb ref) and the fb must be destroyed.
    kms_atomic_t *at = kms_atomic_begin(dev);
    kms_atomic_add(at, plane, KMS_PROP_PLANE_FB_ID, 0);
    kms_atomic_add(at, plane, KMS_PROP_PLANE_CRTC_ID, 0);
    kms_atomic_add(at, crtc, KMS_PROP_CRTC_ACTIVE, 0);
    kms_atomic_add(at, conn, KMS_PROP_CONN_CRTC_ID, 0);
    check(kms_atomic_commit(at) == 1, "disable plane commit");
    kms_atomic_destroy(at);
    check(kms_obj_lookup(dev, fb) == 0, "fb destroyed after plane released it");
    kms_device_destroy(dev);
}

static void test_multiple_planes(void) {
    tb_t b; memset(&b, 0, sizeof(b));
    kms_device_t *dev = kms_device_create(&tb_ops, &b);
    uint32_t mode, fb, plane, crtc, conn;
    check(build_display(dev, &mode, &fb, &plane, &crtc, &conn, 1), "build display");

    // Add an overlay plane + a cursor plane on the same CRTC.
    uint32_t overlay = kms_obj_create(dev, KMS_OBJ_PLANE, plane_defs, PLANE_DEFS_COUNT);
    uint32_t cursor  = kms_obj_create(dev, KMS_OBJ_PLANE, plane_defs, PLANE_DEFS_COUNT);
    kms_prop_set_initial(dev, overlay, KMS_PROP_PLANE_TYPE, KMS_PLANE_OVERLAY);
    kms_prop_set_initial(dev, cursor,  KMS_PROP_PLANE_TYPE, KMS_PLANE_CURSOR  );
    uint32_t fb2 = kms_fb_create(dev, 64, 64, KMS_FOURCC_ARGB8888, 0, 64*4, (void*)0x99);
    uint32_t fb3 = kms_fb_create(dev, 32, 32, KMS_FOURCC_ARGB8888, 0, 32*4, (void*)0xAA);

    kms_atomic_t *at = kms_atomic_begin(dev);
    // Overlay: a 64x64 window at (100,100) on the CRTC; source 1:1.
    kms_atomic_add(at, overlay, KMS_PROP_PLANE_FB_ID, fb2);
    kms_atomic_add(at, overlay, KMS_PROP_PLANE_CRTC_ID, crtc);
    kms_atomic_add(at, overlay, KMS_PROP_PLANE_CRTC_X, 100);
    kms_atomic_add(at, overlay, KMS_PROP_PLANE_CRTC_Y, 100);
    kms_atomic_add(at, overlay, KMS_PROP_PLANE_CRTC_W, 64);
    kms_atomic_add(at, overlay, KMS_PROP_PLANE_CRTC_H, 64);
    kms_atomic_add(at, overlay, KMS_PROP_PLANE_SRC_W, 64u << 16);
    kms_atomic_add(at, overlay, KMS_PROP_PLANE_SRC_H, 64u << 16);
    kms_atomic_add(at, overlay, KMS_PROP_PLANE_ZPOS, 1);
    // Cursor: 32x32 at (200,200), zpos 2 (on top).
    kms_atomic_add(at, cursor, KMS_PROP_PLANE_FB_ID, fb3);
    kms_atomic_add(at, cursor, KMS_PROP_PLANE_CRTC_ID, crtc);
    kms_atomic_add(at, cursor, KMS_PROP_PLANE_CRTC_X, 200);
    kms_atomic_add(at, cursor, KMS_PROP_PLANE_CRTC_Y, 200);
    kms_atomic_add(at, cursor, KMS_PROP_PLANE_CRTC_W, 32);
    kms_atomic_add(at, cursor, KMS_PROP_PLANE_CRTC_H, 32);
    kms_atomic_add(at, cursor, KMS_PROP_PLANE_SRC_W, 32u << 16);
    kms_atomic_add(at, cursor, KMS_PROP_PLANE_SRC_H, 32u << 16);
    kms_atomic_add(at, cursor, KMS_PROP_PLANE_ZPOS, 2);
    check(kms_atomic_commit(at) == 1, "multi-plane overlay+cursor commit");
    kms_atomic_destroy(at);

    // An overlay that exceeds the mode is rejected.
    {
        kms_atomic_t *at2 = kms_atomic_begin(dev);
        kms_atomic_add(at2, overlay, KMS_PROP_PLANE_CRTC_W, 2000);
        check(kms_atomic_commit(at2) == 0, "overlay larger than mode rejected");
        kms_atomic_destroy(at2);
    }
    kms_device_destroy(dev);
}

static void test_blob_and_fb(void) {
    tb_t b; memset(&b, 0, sizeof(b));
    kms_device_t *dev = kms_device_create(&tb_ops, &b);
    kms_mode_t m = { .hdisplay = 1920, .vdisplay = 1080,
                     .htotal = 1920, .vtotal = 1080, .clock_khz = 300000 };
    uint32_t blob = kms_blob_create(dev, &m, sizeof(m));
    check(blob != 0, "blob create");
    uint32_t len = 0;
    const kms_mode_t *r = (const kms_mode_t *)kms_blob_data(dev, blob, &len);
    check(r && len == sizeof(m) && r->hdisplay == 1920 && r->vdisplay == 1080,
          "blob data round-trips");
    uint32_t fb = kms_fb_create(dev, 1920, 1080, KMS_FOURCC_XRGB8888, 0,
                                1920*4, (void*)0x7777);
    check(fb != 0, "fb create");
    check(kms_fb_backing(dev, fb) == (void*)0x7777, "fb backing stored");
    uint64_t v;
    check(kms_prop_get(dev, fb, KMS_PROP_FB_WIDTH, &v) == 1 && v == 1920,
          "fb width immutable prop");
    check(kms_prop_set(dev, fb, KMS_PROP_FB_WIDTH, 1) == 0,
          "fb width immutable rejected");
    kms_device_destroy(dev);
}

int main(void) {
    test_device_lifecycle();
    test_property_access();
    test_range_clamp();
    test_atomic_state();
    test_test_only_commit();
    test_real_commit_updates_state();
    test_backend_refusal();
    test_validation();
    test_object_ref_lifetime();
    test_multiple_planes();
    test_blob_and_fb();

    if (g_failures) {
        fprintf(stderr, "KMS_TEST: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("all kms tests passed\n");
    return 0;
}
