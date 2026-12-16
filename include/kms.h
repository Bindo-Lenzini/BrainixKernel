// BrainixKernel — include/kms.h
//
// Atomic KMS (kernel modesetting) core. This is the device-independent part of
// the modesetting stack that Roadmap 2.0 (Mesa/Vulkan + DMABUF, Xwayland,
// compositor) builds on.
//
// The model follows DRM atomic modesetting, simplified to what BKOS needs:
//
//   - KMS objects: a driver/device, connectors, CRTCs, planes, framebuffers.
//     Each object has a fixed property interface (its immutable definition
//     list) and a current value per property.
//
//   - Properties: typed (bool/u32/u64/object-ref/enum/blob). The standard
//     DRM property ids are reused so a future Mesa/Vulkan WSI can map 1:1.
//
//   - Atomic state: a set of (object, property) updates. A commit duplicates
//     the device's current state, applies the updates, validates the result,
//     and either tests it (KMS_ATOMIC_TEST_ONLY — the device backend is
//     consulted but nothing is applied) or commits it (the device backend
//     applies the whole state atomically, then the device state is swapped).
//
//   - Device backend: the virtio-gpu driver (gpud) registers kms_device_ops;
//     the kernel core owns the object/state logic and the backend owns the
//     hardware. The backend never sees a partial state — it is always given a
//     complete, validated atomic state to test or apply.
//
// This file is pure C11 with no kernel dependencies, so the atomic state
// machine is unit-testable on the host (tests/kms_test.c). The kernel links it
// with kmalloc/kfree; host tests use malloc/free (KMS_HOST_TEST).
//
// Lifetime rules:
//   - Objects are owned by the device; kms_obj_unref destroys them at 0 refs.
//   - Atomic states are caller-owned; kms_atomic_destroy frees them.
//   - A property whose kind is KMS_PROP_OBJECT holds a reference to the object
//     it points at (incremented on set, decremented when the value changes or
//     the object is destroyed). This keeps e.g. a plane->fb reference alive
//     while the plane uses it.

#ifndef BRAINIX_KMS_H
#define BRAINIX_KMS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "dmabuf.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// Object kinds
// ---------------------------------------------------------------------------
enum {
    KMS_OBJ_NONE = 0,
    KMS_OBJ_DRIVER,     // the whole device (global/device-wide properties)
    KMS_OBJ_CONNECTOR,  // a physical display output
    KMS_OBJ_CRTC,       // a scanout engine (mode + active planes)
    KMS_OBJ_PLANE,      // a scaler/scanout layer (primary/overlay/cursor)
    KMS_OBJ_FB,         // a framebuffer (backing memory + format)
    KMS_OBJ_BLOB,       // an opaque blob (mode, damage, etc.)
};

// ---------------------------------------------------------------------------
// Property kinds (value type)
// ---------------------------------------------------------------------------
enum {
    KMS_PROP_NONE = 0,
    KMS_PROP_BOOL,      // value is 0/1
    KMS_PROP_U32,       // value is a 32-bit unsigned
    KMS_PROP_U64,       // value is a 64-bit unsigned
    KMS_PROP_OBJECT,    // value is a KMS object id (a reference)
    KMS_PROP_ENUM,      // value is an index into a set of named values
    KMS_PROP_BLOB,      // value is a blob object id
};

// Property flags.
#define KMS_PROP_IMMUTABLE  (1u << 0)  // read-only (device capability/geometry)
#define KMS_PROP_RANGE      (1u << 1)  // value is clamped to [min,max]
#define KMS_PROP_ALWAYS_SET (1u << 2)  // present in every atomic state (DRM)

// A property definition: the object's immutable interface. Values live
// separately (kms_object_t.vals), parallel to the definition array.
typedef struct {
    uint32_t id;
    uint8_t kind;       // KMS_PROP_*
    uint8_t flags;      // KMS_PROP_* flags
    uint8_t target_kind;// for KMS_PROP_OBJECT: the expected KMS_OBJ_* (0=any)
    uint8_t reserved;
    uint64_t min, max;  // valid range when KMS_PROP_RANGE (else 0)
    const char *name;   // human-readable (may be 0)
} kms_prop_def_t;

// ---------------------------------------------------------------------------
// Standard property ids. The numeric values are stable ABI and deliberately
// grouped per object kind (1..9 CRTC, 10..29 plane, 30..39 connector,
// 40..49 framebuffer, 50..59 driver/global).
// ---------------------------------------------------------------------------
enum {
    // CRTC
    KMS_PROP_CRTC_ACTIVE   = 1,    // BOOL
    KMS_PROP_CRTC_MODE_ID  = 2,    // BLOB (kms_mode_t)
    KMS_PROP_CRTC_VBLANK   = 3,    // BOOL, IMMUTABLE (device reports)

    // Plane
    KMS_PROP_PLANE_FB_ID   = 10,   // OBJECT (fb)
    KMS_PROP_PLANE_CRTC_ID = 11,   // OBJECT (crtc)
    KMS_PROP_PLANE_CRTC_X  = 12,   // U32 (destination x, pixels)
    KMS_PROP_PLANE_CRTC_Y  = 13,   // U32 (destination y)
    KMS_PROP_PLANE_CRTC_W  = 14,   // U32 (destination width)
    KMS_PROP_PLANE_CRTC_H  = 15,   // U32 (destination height)
    KMS_PROP_PLANE_SRC_X   = 16,   // U32 (source x, 16.16 fixed)
    KMS_PROP_PLANE_SRC_Y   = 17,   // U32 (source y, 16.16 fixed)
    KMS_PROP_PLANE_SRC_W   = 18,   // U32 (source width, 16.16 fixed)
    KMS_PROP_PLANE_SRC_H   = 19,   // U32 (source height, 16.16 fixed)
    KMS_PROP_PLANE_ZPOS    = 20,   // U32 (z-order; higher = on top)
    KMS_PROP_PLANE_ROTATION= 21,   // ENUM (KMS_ROTATE_* bitmask)
    KMS_PROP_PLANE_BLEND   = 22,   // ENUM (KMS_BLEND_*)
    KMS_PROP_PLANE_TYPE    = 23,   // ENUM, IMMUTABLE (KMS_PLANE_*)

    // Connector
    KMS_PROP_CONN_CRTC_ID  = 30,   // OBJECT (crtc)
    KMS_PROP_CONN_DPMS     = 31,   // ENUM (on/off/standby/suspend)
    KMS_PROP_CONN_CONNECTED= 32,   // BOOL, IMMUTABLE (cable present)

    // Framebuffer (all immutable; set at creation)
    KMS_PROP_FB_WIDTH      = 40,   // U32
    KMS_PROP_FB_HEIGHT     = 41,   // U32
    KMS_PROP_FB_FORMAT     = 42,   // U32 (fourcc)
    KMS_PROP_FB_MODIFIER   = 43,   // U64
    KMS_PROP_FB_STRIDE     = 44,   // U32 (bytes per row)

    // Driver/global
    KMS_PROP_DRV_MODESET   = 50,   // BOOL, IMMUTABLE (1 = atomic KMS)
    KMS_PROP_DRV_ATOMIC    = 51,   // BOOL, IMMUTABLE (1 = atomic commit)
};

// ---------------------------------------------------------------------------
// Plane type (KMS_PROP_PLANE_TYPE enum value).
// ---------------------------------------------------------------------------
enum {
    KMS_PLANE_PRIMARY = 0,   // the main scanout plane
    KMS_PLANE_OVERLAY = 1,   // a composited overlay plane
    KMS_PLANE_CURSOR  = 2,   // the hardware cursor plane
};

// Rotation (bitmask of KMS_ROTATE_*). 0 is a legal value (= no rotation).
#define KMS_ROTATE_0    (1u << 0)
#define KMS_ROTATE_90   (1u << 1)
#define KMS_ROTATE_180  (1u << 2)
#define KMS_ROTATE_270  (1u << 3)

// Blend (KMS_PROP_PLANE_BLEND enum value).
enum {
    KMS_BLEND_NONE      = 0,   // opaque (no alpha blending)
    KMS_BLEND_PREMULT   = 1,   // premultiplied alpha
    KMS_BLEND_COVERAGE  = 2,   // straight (non-premultiplied) alpha
};

// ---------------------------------------------------------------------------
// Pixel formats (DRM fourcc, little-endian as written).
// ---------------------------------------------------------------------------
#define KMS_FOURCC_XRGB8888  0x34325258u   // 'XR24' — X:unused, RGB, 8:8:8
#define KMS_FOURCC_ARGB8888  0x34325241u   // 'AR24'
#define KMS_FOURCC_RGB565    0x36314752u   // 'RG16'
#define KMS_FOURCC_XBGR8888  0x34324258u   // 'XB24'
#define KMS_FOURCC_ABGR8888  0x34324241u   // 'AB24'

// ---------------------------------------------------------------------------
// Atomic commit flags.
// ---------------------------------------------------------------------------
#define KMS_ATOMIC_TEST_ONLY     (1u << 0)  // validate + ask device, no apply
#define KMS_ATOMIC_ALLOW_MODESET (1u << 1)  // allow a mode change
#define KMS_ATOMIC_PAGE_FLIP     (1u << 2)  // flip to the new fb on vblank

// ---------------------------------------------------------------------------
// A display mode (the payload of a KMS_PROP_CRTC_MODE_ID blob).
// ---------------------------------------------------------------------------
typedef struct {
    uint32_t hdisplay, vdisplay;   // visible resolution (pixels)
    uint32_t htotal, vtotal;       // total including blanking
    uint32_t clock_khz;            // pixel clock
    uint32_t vrefresh_milli;       // vrefresh * 1000 (0 = unknown)
    uint8_t  flags;                // KMS_MODE_* bitmask
} kms_mode_t;

#define KMS_MODE_INTERLACE  (1u << 0)
#define KMS_MODE_DOUBLESCAN (1u << 1)

// ---------------------------------------------------------------------------
// Device backend (registered by the virtio-gpu driver). The backend is given a
// complete, validated atomic state to test or apply; it never sees a partial
// update. It may inspect the state (kms_state_lookup) and the device's objects.
// ---------------------------------------------------------------------------
typedef struct kms_device kms_device_t;
typedef struct kms_atomic kms_atomic_t;
typedef struct kms_device_ops kms_device_ops_t;

// A single (object, property) update entry, as returned by kms_atomic_upd for
// iterating an atomic state.
typedef struct {
    uint32_t obj_id;
    uint32_t prop_id;
    uint64_t value;
} kms_atomic_upd_t;

struct kms_device_ops {
    // Test whether `state` is feasible on the hardware. Return 0 if the
    // hardware cannot represent it (e.g. an unsupported plane scaling), 1 if
    // it can. Called for both KMS_ATOMIC_TEST_ONLY and real commits.
    int (*test_atomic)(kms_device_t *dev, kms_atomic_t *state);
    // Apply `state` to the hardware atomically. Return 0 on failure (the
    // caller keeps the old device state), 1 on success.
    int (*commit_atomic)(kms_device_t *dev, kms_atomic_t *state);
    // Optional: called after a real commit succeeded (the device state was
    // swapped), e.g. to schedule a vblank flip completion.
    void (*post_commit)(kms_device_t *dev, kms_atomic_t *state);
    // Optional: fill a connector's mode list (up to `max`). Return count.
    uint32_t (*get_modes)(kms_device_t *dev, uint32_t connector_id,
                          kms_mode_t *modes, uint32_t max);
};

// ---------------------------------------------------------------------------
// Device lifecycle.
// ---------------------------------------------------------------------------
kms_device_t *kms_device_create(const struct kms_device_ops *ops, void *opaque);
void          kms_device_destroy(kms_device_t *dev);
void         *kms_device_opaque(kms_device_t *dev);
const struct kms_device_ops *kms_device_ops(kms_device_t *dev);

// Object lifecycle. kind is one of KMS_OBJ_*; defs is the object's immutable
// property interface (def_count entries). Returns the object id (>= 1), or 0
// on failure. The driver object is created by kms_device_create (id 1).
uint32_t kms_obj_create(kms_device_t *dev, uint8_t kind,
                        const kms_prop_def_t *defs, uint32_t def_count);
void     kms_obj_unref(kms_device_t *dev, uint32_t id);
void     kms_obj_ref(kms_device_t *dev, uint32_t id);

// Look up an object by id (0 if not found). The returned pointer is valid until
// the object is destroyed or the device is destroyed.
typedef struct kms_object kms_object_t;
kms_object_t *kms_obj_lookup(kms_device_t *dev, uint32_t id);
uint32_t      kms_obj_id(kms_object_t *obj);
uint8_t       kms_obj_kind(kms_object_t *obj);

// Get/set a property's current value on an object. kms_prop_get returns 0 if
// the property does not exist or is not found (value unchanged); 1 on success.
// kms_prop_set clamps a KMS_PROP_RANGE property to [min,max], rejects an
// IMMUTABLE property (returns 0), and maintains object-ref counts for
// KMS_PROP_OBJECT properties. Setting an OBJECT property to 0 clears it.
int  kms_prop_set(kms_device_t *dev, uint32_t obj_id, uint32_t prop_id,
                  uint64_t value);
int  kms_prop_get(kms_device_t *dev, uint32_t obj_id, uint32_t prop_id,
                  uint64_t *value);

// A convenience: set the initial value of an IMMUTABLE property (used at
// creation, when kms_prop_set would refuse it).
int  kms_prop_set_initial(kms_device_t *dev, uint32_t obj_id,
                          uint32_t prop_id, uint64_t value);

// ---------------------------------------------------------------------------
// Framebuffer creation. w/h in pixels; fourcc/modifier are DRM fourcc;
// stride is bytes per row; backing is an opaque handle (a VMO or DMA-BUF) that
// the device backend understands (it is stored as kms_fb_backing). Returns the
// fb object id (>=1) or 0 on failure. The fb is a KMS_OBJ_FB object with the
// standard immutable properties set.
uint32_t kms_fb_create(kms_device_t *dev, uint32_t w, uint32_t h,
                       uint32_t fourcc, uint64_t modifier, uint32_t stride,
                       void *backing);
void    *kms_fb_backing(kms_device_t *dev, uint32_t fb_id);

// Create a framebuffer backed by a dma-buf (the renderer's exported buffer).
// The fb's geometry (w/h/fourcc/stride) comes from the dma-buf, and the fb
// holds a reference on it (so the buffer stays alive while the fb is in use).
// Returns the fb object id (>=1) or 0 on failure.
uint32_t kms_fb_create_dmabuf(kms_device_t *dev, dmabuf_t *d);
// The dma-buf backing a dmabuf-backed fb, or 0 if the fb is not dmabuf-backed.
dmabuf_t *kms_fb_dmabuf(kms_device_t *dev, uint32_t fb_id);

// Blob creation (a KMS_OBJ_BLOB holds an opaque copy of `data`). Used for
// modes (kms_mode_t), damage regions, and other variable payloads. Returns the
// blob id (>=1) or 0 on failure. `data` is copied; the caller keeps ownership.
uint32_t kms_blob_create(kms_device_t *dev, const void *data, uint32_t len);
// Fetch a blob's data. Returns 0 if the id is not a blob; fills *len.
const void *kms_blob_data(kms_device_t *dev, uint32_t blob_id, uint32_t *len);

// ---------------------------------------------------------------------------
// Atomic state.
// ---------------------------------------------------------------------------
kms_atomic_t *kms_atomic_begin(kms_device_t *dev);
// Add/overwrite one property update. Returns 0 on failure (bad args or
// out of memory), 1 on success.
int   kms_atomic_add(kms_atomic_t *at, uint32_t obj_id, uint32_t prop_id,
                     uint64_t value);
// Set the commit flags (KMS_ATOMIC_*).
void  kms_atomic_set_flags(kms_atomic_t *at, uint32_t flags);
uint32_t kms_atomic_flags(kms_atomic_t *at);
// Number of updates in the state.
uint32_t kms_atomic_count(kms_atomic_t *at);

// Look up an update's value in the atomic state (0 if absent). Fills `value`.
int kms_atomic_get(kms_atomic_t *at, uint32_t obj_id, uint32_t prop_id,
                   uint64_t *value);

// Commit the atomic state. Returns 0 on failure (nothing changed), 1 on
// success. The caller must still kms_atomic_destroy() the state afterwards.
//
// On success the device's current state is updated to reflect the commit (a
// TEST_ONLY commit leaves the device state untouched). A real commit calls
// backend->commit_atomic; TEST_ONLY calls backend->test_atomic.
int kms_atomic_commit(kms_atomic_t *at);

// Free an atomic state (does not affect the device state).
void kms_atomic_destroy(kms_atomic_t *at);

// ---------------------------------------------------------------------------
// Debug/iteration (for tests and logging).
// ---------------------------------------------------------------------------
uint32_t kms_obj_count(kms_device_t *dev, uint8_t kind);
uint32_t kms_obj_id_at(kms_device_t *dev, uint8_t kind, uint32_t index);
// The atomic state's updates, for iteration (pointer valid until destroy).
kms_atomic_upd_t kms_atomic_upd(kms_atomic_t *at, uint32_t index);

#ifdef __cplusplus
}
#endif

#endif // BRAINIX_KMS_H
