// BrainixKernel — src/kms_display.c
//
// Kernel-side display model for the atomic KMS layer. Builds the KMS object
// graph for the (single) virtio-gpu display — CRTC, primary plane, cursor
// plane, connector, and the kernel-owned boot framebuffer — and exposes
// high-level operations (enable display, present a frame, move the cursor)
// that are expressed as atomic commits on the KMS core.
//
// The object ids are the fixed KMS_ID_* ids from kms_proto.h: the objects are
// created in id order (driver=1, crtc=2, plane0=3, cursor=4, conn=5, fb0=6)
// so the KMS core hands out exactly the ids the compositor expects. gpud reads
// them from the kms_ctrl_t control block and references them in its commits.
//
// The device backend (kms_device_ops) is pluggable. In the kernel, gpud is the
// backend (it applies an atomic commit as virtio-gpu commands); a kernel-side
// wrapper that presents through the existing flush path is used until gpud's
// backend is wired. In host tests a mock backend verifies the commit flow.
//
// Pure C11 (only kms.c deps + allocator), so it is unit-tested on the host.

#include "kms_display.h"

// Allocator: host tests use the C library, the kernel uses kmalloc/kfree.
#ifdef KMS_HOST_TEST
#include <stdlib.h>
#include <string.h>
#define kms_alloc malloc
#define kms_free   free
#else
#include "heap.h"
#define kms_alloc kmalloc
#define kms_free   kfree
#endif

// ---------------------------------------------------------------------------
// Display object property interfaces (the kernel's authoritative KMS interface
// for the virtio-gpu display).
// ---------------------------------------------------------------------------
static const kms_prop_def_t kd_crtc_defs[] = {
    { .id = KMS_PROP_CRTC_ACTIVE,   .kind = KMS_PROP_BOOL,  .name = "active" },
    { .id = KMS_PROP_CRTC_MODE_ID,  .kind = KMS_PROP_BLOB,  .name = "mode" },
    { .id = KMS_PROP_CRTC_VBLANK,   .kind = KMS_PROP_BOOL,
      .flags = KMS_PROP_IMMUTABLE,  .name = "vblank" },
};
static const kms_prop_def_t kd_plane_defs[] = {
    { .id = KMS_PROP_PLANE_FB_ID,   .kind = KMS_PROP_OBJECT,
      .target_kind = KMS_OBJ_FB,    .name = "fb" },
    { .id = KMS_PROP_PLANE_CRTC_ID, .kind = KMS_PROP_OBJECT,
      .target_kind = KMS_OBJ_CRTC,  .name = "crtc" },
    { .id = KMS_PROP_PLANE_CRTC_X,  .kind = KMS_PROP_U32,
      .flags = KMS_PROP_RANGE, .min = 0, .max = 0xFFFFFF, .name = "crtc_x" },
    { .id = KMS_PROP_PLANE_CRTC_Y,  .kind = KMS_PROP_U32,
      .flags = KMS_PROP_RANGE, .min = 0, .max = 0xFFFFFF, .name = "crtc_y" },
    { .id = KMS_PROP_PLANE_CRTC_W,  .kind = KMS_PROP_U32,
      .flags = KMS_PROP_RANGE, .min = 0, .max = 0xFFFFFF, .name = "crtc_w" },
    { .id = KMS_PROP_PLANE_CRTC_H,  .kind = KMS_PROP_U32,
      .flags = KMS_PROP_RANGE, .min = 0, .max = 0xFFFFFF, .name = "crtc_h" },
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
static const kms_prop_def_t kd_conn_defs[] = {
    { .id = KMS_PROP_CONN_CRTC_ID,  .kind = KMS_PROP_OBJECT,
      .target_kind = KMS_OBJ_CRTC,  .name = "crtc" },
    { .id = KMS_PROP_CONN_DPMS,     .kind = KMS_PROP_ENUM,  .name = "dpms" },
    { .id = KMS_PROP_CONN_CONNECTED,.kind = KMS_PROP_BOOL,
      .flags = KMS_PROP_IMMUTABLE,  .name = "connected" },
};

#define KD_CRTC_DEFS   (sizeof(kd_crtc_defs)/sizeof(kd_crtc_defs[0]))
#define KD_PLANE_DEFS  (sizeof(kd_plane_defs)/sizeof(kd_plane_defs[0]))
#define KD_CONN_DEFS   (sizeof(kd_conn_defs)/sizeof(kd_conn_defs[0]))

// ---------------------------------------------------------------------------
// Display lifecycle
// ---------------------------------------------------------------------------

struct kms_display {
    kms_device_t *dev;
    uint32_t crtc, plane, cursor_plane, conn, fb;
    uint32_t mode_w, mode_h, fb_stride;
    uint32_t capabilities;
    int has_cursor;
};

// Build the display graph and enable it with one atomic commit. The object ids
// are created in the fixed KMS_ID_* order so the compositor sees the expected
// ids. The cursor plane object is always created (stable ids); `with_cursor`
// controls whether it is usable (KMS_CAP_CURSOR + cursor ops). Returns 0 on
// failure.
kms_display_t *kms_display_init(const kms_device_ops_t *ops, void *opaque,
                                uint32_t mode_w, uint32_t mode_h,
                                uint32_t fb_stride, void *fb_backing,
                                int with_cursor) {
    if (!ops || !mode_w || !mode_h || !fb_stride || !fb_backing) return 0;
    kms_display_t *d = (kms_display_t *)kms_alloc(sizeof(*d));
    if (!d) return 0;
    d->dev = 0; d->crtc = d->plane = d->cursor_plane = 0;
    d->conn = d->fb = 0; d->mode_w = mode_w; d->mode_h = mode_h;
    d->fb_stride = fb_stride; d->capabilities = KMS_CAP_ATOMIC;
    d->has_cursor = with_cursor;

    d->dev = kms_device_create(ops, opaque);
    if (!d->dev) { kms_free(d); return 0; }

    // Create objects in id order: crtc(2), plane0(3), cursor(4), conn(5),
    // fb0(6). The cursor plane is always created so the ids are stable; if the
    // device has no hardware cursor it stays disabled and cursor ops fail.
    d->crtc = kms_obj_create(d->dev, KMS_OBJ_CRTC, kd_crtc_defs, KD_CRTC_DEFS);
    d->plane = kms_obj_create(d->dev, KMS_OBJ_PLANE, kd_plane_defs, KD_PLANE_DEFS);
    uint32_t cur = kms_obj_create(d->dev, KMS_OBJ_PLANE, kd_plane_defs, KD_PLANE_DEFS);
    d->conn = kms_obj_create(d->dev, KMS_OBJ_CONNECTOR, kd_conn_defs, KD_CONN_DEFS);
    d->fb = kms_fb_create(d->dev, mode_w, mode_h, KMS_FOURCC_XRGB8888, 0,
                          fb_stride, fb_backing);
    if (!d->crtc || !d->plane || !cur || !d->conn || !d->fb) {
        kms_device_destroy(d->dev);
        kms_free(d);
        return 0;
    }
    d->cursor_plane = cur;
    if (with_cursor) d->capabilities |= KMS_CAP_CURSOR;

    // The fixed ids must match what the compositor expects.
    if (d->crtc != KMS_ID_CRTC0 || d->plane != KMS_ID_PLANE0 ||
        d->cursor_plane != KMS_ID_PLANE_CURSOR ||
        d->conn != KMS_ID_CONN0 || d->fb != KMS_ID_FB0) {
        kms_device_destroy(d->dev);
        kms_free(d);
        return 0;
    }

    // Set immutable plane types and connector connectivity.
    kms_prop_set_initial(d->dev, d->plane, KMS_PROP_PLANE_TYPE, KMS_PLANE_PRIMARY);
    kms_prop_set_initial(d->dev, d->cursor_plane, KMS_PROP_PLANE_TYPE, KMS_PLANE_CURSOR);
    kms_prop_set_initial(d->dev, d->conn, KMS_PROP_CONN_CONNECTED, 1);

    // Create the mode blob and enable the display with one atomic commit.
    kms_mode_t m = { .hdisplay = mode_w, .vdisplay = mode_h,
                     .htotal = mode_w, .vtotal = mode_h,
                     .clock_khz = 200000, .vrefresh_milli = 60000 };
    uint32_t mode_blob = kms_blob_create(d->dev, &m, sizeof(m));
    if (!mode_blob) { kms_device_destroy(d->dev); kms_free(d); return 0; }

    kms_atomic_t *at = kms_atomic_begin(d->dev);
    kms_atomic_set_flags(at, KMS_ATOMIC_ALLOW_MODESET);
    kms_atomic_add(at, d->crtc, KMS_PROP_CRTC_ACTIVE, 1);
    kms_atomic_add(at, d->crtc, KMS_PROP_CRTC_MODE_ID, mode_blob);
    kms_atomic_add(at, d->plane, KMS_PROP_PLANE_FB_ID, d->fb);
    kms_atomic_add(at, d->plane, KMS_PROP_PLANE_CRTC_ID, d->crtc);
    kms_atomic_add(at, d->plane, KMS_PROP_PLANE_CRTC_X, 0);
    kms_atomic_add(at, d->plane, KMS_PROP_PLANE_CRTC_Y, 0);
    kms_atomic_add(at, d->plane, KMS_PROP_PLANE_CRTC_W, mode_w);
    kms_atomic_add(at, d->plane, KMS_PROP_PLANE_CRTC_H, mode_h);
    kms_atomic_add(at, d->plane, KMS_PROP_PLANE_SRC_X, 0);
    kms_atomic_add(at, d->plane, KMS_PROP_PLANE_SRC_Y, 0);
    kms_atomic_add(at, d->plane, KMS_PROP_PLANE_SRC_W, (uint64_t)mode_w << 16);
    kms_atomic_add(at, d->plane, KMS_PROP_PLANE_SRC_H, (uint64_t)mode_h << 16);
    kms_atomic_add(at, d->conn, KMS_PROP_CONN_CRTC_ID, d->crtc);
    int ok = kms_atomic_commit(at);
    kms_atomic_destroy(at);
    if (!ok) { kms_device_destroy(d->dev); kms_free(d); return 0; }
    return d;
}

void kms_display_destroy(kms_display_t *d) {
    if (!d) return;
    if (d->dev) kms_device_destroy(d->dev);
    kms_free(d);
}

kms_device_t *kms_display_device(kms_display_t *d) { return d ? d->dev : 0; }
uint32_t kms_display_crtc(kms_display_t *d) { return d ? d->crtc : 0; }
uint32_t kms_display_plane(kms_display_t *d) { return d ? d->plane : 0; }
uint32_t kms_display_cursor_plane(kms_display_t *d) {
    return d ? d->cursor_plane : 0;
}
uint32_t kms_display_connector(kms_display_t *d) { return d ? d->conn : 0; }
uint32_t kms_display_fb(kms_display_t *d) { return d ? d->fb : 0; }
uint32_t kms_display_mode_w(kms_display_t *d) { return d ? d->mode_w : 0; }
uint32_t kms_display_mode_h(kms_display_t *d) { return d ? d->mode_h : 0; }
uint32_t kms_display_caps(kms_display_t *d) { return d ? d->capabilities : 0; }

// ---------------------------------------------------------------------------
// High-level operations (atomic commits on the display).
// ---------------------------------------------------------------------------

// Present a frame: flip the primary plane to `fb_id`. The backend applies the
// commit (device flush/present). Returns 1 on success.
int kms_display_present(kms_display_t *d, uint32_t fb_id) {
    if (!d || !fb_id) return 0;
    kms_atomic_t *at = kms_atomic_begin(d->dev);
    kms_atomic_set_flags(at, KMS_ATOMIC_PAGE_FLIP);
    if (!kms_atomic_add(at, d->plane, KMS_PROP_PLANE_FB_ID, fb_id)) {
        kms_atomic_destroy(at);
        return 0;
    }
    int ok = kms_atomic_commit(at);
    kms_atomic_destroy(at);
    return ok;
}

// Move the hardware cursor to (x,y) physical pixels (or hide it when hide!=0).
// Returns 1 on success; the plane must exist and be usable.
int kms_display_cursor(kms_display_t *d, uint32_t x, uint32_t y, int hide) {
    if (!d || !d->cursor_plane || !d->has_cursor) return 0;
    kms_atomic_t *at = kms_atomic_begin(d->dev);
    int added = 0;
    if (hide) {
        // Park the cursor plane off-screen (x > mode width) so the software
        // cursor can take over without a stale hardware ghost.
        added = kms_atomic_add(at, d->cursor_plane, KMS_PROP_PLANE_FB_ID, 0) &&
                kms_atomic_add(at, d->cursor_plane, KMS_PROP_PLANE_CRTC_ID, 0) &&
                kms_atomic_add(at, d->cursor_plane, KMS_PROP_PLANE_CRTC_W, 0) &&
                kms_atomic_add(at, d->cursor_plane, KMS_PROP_PLANE_CRTC_H, 0);
    } else {
        // The cursor plane must have a fb + CRTC to be visible. It is attached
        // at display init in the kernel (gpud binds the cursor resource).
        added = kms_atomic_add(at, d->cursor_plane, KMS_PROP_PLANE_CRTC_X, x) &&
                kms_atomic_add(at, d->cursor_plane, KMS_PROP_PLANE_CRTC_Y, y);
    }
    if (!added) { kms_atomic_destroy(at); return 0; }
    int ok = kms_atomic_commit(at);
    kms_atomic_destroy(at);
    return ok;
}

// ---------------------------------------------------------------------------
// Fill the write-once KMS control block (kernel -> gpud).
// ---------------------------------------------------------------------------
int kms_display_fill_ctrl(kms_display_t *d, kms_ctrl_t *ctrl) {
    if (!d || !ctrl) return 0;
    ctrl->magic = KMS_PROTO_MAGIC;
    ctrl->crtc_id = d->crtc;
    ctrl->plane_id = d->plane;
    ctrl->cursor_plane_id = d->cursor_plane;
    ctrl->conn_id = d->conn;
    ctrl->fb_id = d->fb;
    ctrl->mode_w = d->mode_w;
    ctrl->mode_h = d->mode_h;
    ctrl->fb_stride = d->fb_stride;
    ctrl->capabilities = d->capabilities;
    ctrl->reserved = 0;
    return 1;
}
