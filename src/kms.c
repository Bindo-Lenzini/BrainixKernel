// BrainixKernel — src/kms.c
//
// Atomic KMS core (see include/kms.h). Device-independent object model +
// atomic state machine. Pure C11, no kernel deps beyond the allocator, so it
// is unit-tested on the host (tests/kms_test.c, KMS_HOST_TEST) and linked into
// the kernel (kmalloc/kfree).
//
// The commit protocol:
//   1. kms_atomic_commit builds a "shadow" of the device's current property
//      values, applies the atomic updates to it, and validates the resulting
//      global state (cross-object invariants).
//   2. The device backend's test_atomic is always consulted (it knows what the
//      hardware can represent). For KMS_ATOMIC_TEST_ONLY the commit stops here.
//   3. For a real commit, backend->commit_atomic applies the whole validated
//      state; only on success is the device state swapped.
//   4. Object-reference properties (KMS_PROP_OBJECT) hold a reference in the
//      atomic state; on a successful commit the reference transfers to the live
//      property, so the pointed-to object stays alive as long as it is used.

#include "kms.h"

#ifdef KMS_HOST_TEST
#include <stdlib.h>
#include <string.h>
#define kms_alloc malloc
#define kms_free   free
#else
#include "heap.h"
// The kernel has no libc. memcpy/memset are defined by src/ttf.c (the kernel's
// stb_truetype path, always linked); declare them so calls here compile without
// <string.h> (which the freestanding kernel toolchain does not provide).
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);
#define kms_alloc kmalloc
#define kms_free   kfree
#endif

struct kms_object {
    uint32_t id;
    uint8_t  kind;
    uint32_t refcount;
    const kms_prop_def_t *defs;
    uint32_t def_count;
    uint64_t *vals;        // parallel to defs
    void     *opaque;      // kind-specific: fb backing, blob data
    uint32_t opaque_len;   // blob data length (0 otherwise)
    uint8_t  opaque_dmabuf;// fb backing is a dma-buf (release on destroy)
};

struct kms_device {
    const struct kms_device_ops *ops;
    void *opaque;
    kms_object_t *objs;
    uint32_t count, cap;
    uint32_t next_id;
};

struct kms_atomic {
    kms_device_t *dev;
    struct { uint32_t obj_id, prop_id; uint64_t value; int held; } *upds;
    uint32_t count, cap;
    uint32_t flags;
};

// ---------------------------------------------------------------------------
// Object lookup / property index
// ---------------------------------------------------------------------------

static kms_object_t *find_obj(kms_device_t *dev, uint32_t id) {
    if (!dev || id == 0) return 0;
    for (uint32_t i = 0; i < dev->count; i++)
        if (dev->objs[i].id == id) return &dev->objs[i];
    return 0;
}

static int prop_index(const kms_object_t *obj, uint32_t prop_id) {
    for (uint32_t i = 0; i < obj->def_count; i++)
        if (obj->defs[i].id == prop_id) return (int)i;
    return -1;
}

// The property definition for (obj, prop), or 0.
static const kms_prop_def_t *prop_def(const kms_object_t *obj, uint32_t prop_id) {
    int i = prop_index(obj, prop_id);
    return i < 0 ? 0 : &obj->defs[i];
}

// ---------------------------------------------------------------------------
// Object reference counting. An object is destroyed when its refcount drops to
// 0. A KMS_PROP_OBJECT property holds a reference to the object it points at.
// ---------------------------------------------------------------------------

static void obj_release(kms_device_t *dev, uint32_t id);

// Free an object and detach it from the device. Releases the references the
// object holds (its OBJECT-kind property values) after it is unlinked, so a
// recursive destruction cannot touch a freed object.
static void destroy_object(kms_device_t *dev, kms_object_t *obj) {
    uint32_t idx = (uint32_t)(obj - dev->objs);
    uint32_t refs[16];          // an object has few OBJECT props in practice
    uint32_t nrefs = 0;
    for (uint32_t i = 0; i < obj->def_count && nrefs < 16; i++) {
        if (obj->defs[i].kind == KMS_PROP_OBJECT && obj->vals[i] != 0)
            refs[nrefs++] = (uint32_t)obj->vals[i];
    }
    // Free the object's own storage first so it cannot be found again.
    if (obj->opaque && obj->kind == KMS_OBJ_BLOB) kms_free(obj->opaque);
    if (obj->opaque && obj->kind == KMS_OBJ_FB && obj->opaque_dmabuf)
        dmabuf_unref((dmabuf_t *)obj->opaque);
    if (obj->vals) kms_free(obj->vals);
    dev->objs[idx] = dev->objs[dev->count - 1];   // swap-with-last
    dev->count--;
    // Release the references this object held.
    for (uint32_t i = 0; i < nrefs; i++) obj_release(dev, refs[i]);
}

static void obj_release(kms_device_t *dev, uint32_t id) {
    kms_object_t *o = find_obj(dev, id);
    if (!o) return;
    if (o->refcount > 0) o->refcount--;
    if (o->refcount == 0) destroy_object(dev, o);
}

static void obj_retain(kms_device_t *dev, uint32_t id) {
    kms_object_t *o = find_obj(dev, id);
    if (o) o->refcount++;
}

// ---------------------------------------------------------------------------
// Device lifecycle
// ---------------------------------------------------------------------------

kms_device_t *kms_device_create(const struct kms_device_ops *ops, void *opaque) {
    if (!ops) return 0;
    kms_device_t *dev = (kms_device_t *)kms_alloc(sizeof(*dev));
    if (!dev) return 0;
    memset(dev, 0, sizeof(*dev));
    dev->ops = ops;
    dev->opaque = opaque;
    dev->next_id = 1;
    // The driver object (id 1) is created first.
    uint32_t d = kms_obj_create(dev, KMS_OBJ_DRIVER, 0, 0);
    if (d != 1) { kms_free(dev); return 0; }
    return dev;
}

void kms_device_destroy(kms_device_t *dev) {
    if (!dev) return;
    // Destroy every object (each destruction releases its refs; the refcounts
    // unwind the graph). The driver object is destroyed last (it is id 1 and
    // may be referenced only by its own properties, which it does not have).
    while (dev->count > 0) destroy_object(dev, &dev->objs[0]);
    if (dev->objs) kms_free(dev->objs);
    kms_free(dev);
}

void *kms_device_opaque(kms_device_t *dev) { return dev ? dev->opaque : 0; }
const struct kms_device_ops *kms_device_ops(kms_device_t *dev) {
    return dev ? dev->ops : 0;
}

uint32_t kms_obj_create(kms_device_t *dev, uint8_t kind,
                        const kms_prop_def_t *defs, uint32_t def_count) {
    if (!dev) return 0;
    if (kind == KMS_OBJ_NONE || kind > KMS_OBJ_BLOB) return 0;
    if (dev->count >= dev->cap) {
        uint32_t ncap = dev->cap ? dev->cap * 2 : 8;
        kms_object_t *n = (kms_object_t *)kms_alloc(ncap * sizeof(*n));
        if (!n) return 0;
        if (dev->objs) {
            memcpy(n, dev->objs, dev->count * sizeof(*n));
            kms_free(dev->objs);
        }
        dev->objs = n;
        dev->cap = ncap;
    }
    kms_object_t *o = &dev->objs[dev->count];
    memset(o, 0, sizeof(*o));
    o->id = dev->next_id++;
    o->kind = kind;
    o->refcount = 1;           // the device owns one reference
    o->defs = defs;
    o->def_count = def_count;
    if (def_count) {
        o->vals = (uint64_t *)kms_alloc(def_count * sizeof(uint64_t));
        if (!o->vals) return 0;
        memset(o->vals, 0, def_count * sizeof(uint64_t));
        // Set range defaults to the clamped minimum.
        for (uint32_t i = 0; i < def_count; i++)
            if (defs[i].flags & KMS_PROP_RANGE) o->vals[i] = defs[i].min;
    }
    dev->count++;
    return o->id;
}

void kms_obj_unref(kms_device_t *dev, uint32_t id) {
    if (dev) obj_release(dev, id);
}
void kms_obj_ref(kms_device_t *dev, uint32_t id) {
    if (dev) obj_retain(dev, id);
}

kms_object_t *kms_obj_lookup(kms_device_t *dev, uint32_t id) {
    return find_obj(dev, id);
}
uint32_t kms_obj_id(kms_object_t *obj) { return obj ? obj->id : 0; }
uint8_t  kms_obj_kind(kms_object_t *obj) { return obj ? obj->kind : KMS_OBJ_NONE; }

// ---------------------------------------------------------------------------
// Property get/set
// ---------------------------------------------------------------------------

int kms_prop_get(kms_device_t *dev, uint32_t obj_id, uint32_t prop_id,
                 uint64_t *value) {
    kms_object_t *o = find_obj(dev, obj_id);
    if (!o || !value) return 0;
    int i = prop_index(o, prop_id);
    if (i < 0) return 0;
    *value = o->vals[i];
    return 1;
}

static int set_value(kms_object_t *o, int i, uint64_t value) {
    o->vals[i] = value;
    return 1;
}

int kms_prop_set(kms_device_t *dev, uint32_t obj_id, uint32_t prop_id,
                 uint64_t value) {
    kms_object_t *o = find_obj(dev, obj_id);
    if (!o) return 0;
    int i = prop_index(o, prop_id);
    if (i < 0) return 0;
    const kms_prop_def_t *d = &o->defs[i];
    if (d->flags & KMS_PROP_IMMUTABLE) return 0;
    if ((d->flags & KMS_PROP_RANGE) && d->max >= d->min) {
        if (value < d->min) value = d->min;
        if (value > d->max) value = d->max;
    }
    if (d->kind == KMS_PROP_OBJECT) {
        if (value != 0) {
            kms_object_t *t = find_obj(dev, (uint32_t)value);
            if (!t) return 0;                       // must reference a real object
            if (d->target_kind && t->kind != d->target_kind) return 0;
        }
        uint64_t old = o->vals[i];
        if (old == value) return 1;
        if (value) obj_retain(dev, (uint32_t)value);
        o->vals[i] = value;
        if (old) obj_release(dev, (uint32_t)old);
        return 1;
    }
    return set_value(o, i, value);
}

int kms_prop_set_initial(kms_device_t *dev, uint32_t obj_id,
                         uint32_t prop_id, uint64_t value) {
    kms_object_t *o = find_obj(dev, obj_id);
    if (!o) return 0;
    int i = prop_index(o, prop_id);
    if (i < 0) return 0;
    const kms_prop_def_t *d = &o->defs[i];
    if (d->kind == KMS_PROP_OBJECT && value != 0) {
        kms_object_t *t = find_obj(dev, (uint32_t)value);
        if (!t) return 0;
        if (d->target_kind && t->kind != d->target_kind) return 0;
        obj_retain(dev, (uint32_t)value);
    }
    return set_value(o, i, value);
}

// ---------------------------------------------------------------------------
// Framebuffer + blob objects
// ---------------------------------------------------------------------------

// Immutable fb property interface (set at creation).
static const kms_prop_def_t kms_fb_defs[] = {
    { KMS_PROP_FB_WIDTH,    KMS_PROP_U32, KMS_PROP_IMMUTABLE, 0, 0, 0, 0, "width" },
    { KMS_PROP_FB_HEIGHT,   KMS_PROP_U32, KMS_PROP_IMMUTABLE, 0, 0, 0, 0, "height" },
    { KMS_PROP_FB_FORMAT,   KMS_PROP_U32, KMS_PROP_IMMUTABLE, 0, 0, 0, 0, "format" },
    { KMS_PROP_FB_MODIFIER, KMS_PROP_U64, KMS_PROP_IMMUTABLE, 0, 0, 0, 0, "modifier" },
    { KMS_PROP_FB_STRIDE,   KMS_PROP_U32, KMS_PROP_IMMUTABLE, 0, 0, 0, 0, "stride" },
};

uint32_t kms_fb_create(kms_device_t *dev, uint32_t w, uint32_t h,
                       uint32_t fourcc, uint64_t modifier, uint32_t stride,
                       void *backing) {
    if (!dev || !w || !h || !fourcc || !stride) return 0;
    uint32_t id = kms_obj_create(dev, KMS_OBJ_FB, kms_fb_defs,
                                 sizeof(kms_fb_defs) / sizeof(kms_fb_defs[0]));
    if (!id) return 0;
    kms_object_t *o = find_obj(dev, id);
    o->opaque = backing;                    // caller owns the backing memory
    kms_prop_set_initial(dev, id, KMS_PROP_FB_WIDTH, w);
    kms_prop_set_initial(dev, id, KMS_PROP_FB_HEIGHT, h);
    kms_prop_set_initial(dev, id, KMS_PROP_FB_FORMAT, fourcc);
    kms_prop_set_initial(dev, id, KMS_PROP_FB_MODIFIER, modifier);
    kms_prop_set_initial(dev, id, KMS_PROP_FB_STRIDE, stride);
    return id;
}

void *kms_fb_backing(kms_device_t *dev, uint32_t fb_id) {
    kms_object_t *o = find_obj(dev, fb_id);
    if (!o || o->kind != KMS_OBJ_FB) return 0;
    return o->opaque;
}

uint32_t kms_fb_create_dmabuf(kms_device_t *dev, dmabuf_t *d) {
    if (!dev || !d) return 0;
    uint32_t id = kms_fb_create(dev, dmabuf_width(d), dmabuf_height(d),
                                dmabuf_fourcc(d), 0, dmabuf_stride(d), d);
    if (!id) return 0;
    kms_object_t *o = find_obj(dev, id);
    o->opaque_dmabuf = 1;
    dmabuf_ref(d);                       // the fb keeps the buffer alive
    return id;
}

dmabuf_t *kms_fb_dmabuf(kms_device_t *dev, uint32_t fb_id) {
    kms_object_t *o = find_obj(dev, fb_id);
    if (!o || o->kind != KMS_OBJ_FB || !o->opaque_dmabuf) return 0;
    return (dmabuf_t *)o->opaque;
}

uint32_t kms_blob_create(kms_device_t *dev, const void *data, uint32_t len) {
    if (!dev || !data || len == 0) return 0;
    uint32_t id = kms_obj_create(dev, KMS_OBJ_BLOB, 0, 0);
    if (!id) return 0;
    kms_object_t *o = find_obj(dev, id);
    o->opaque = kms_alloc(len);
    if (!o->opaque) { obj_release(dev, id); return 0; }
    memcpy(o->opaque, data, len);
    o->opaque_len = len;
    return id;
}

const void *kms_blob_data(kms_device_t *dev, uint32_t blob_id, uint32_t *len) {
    kms_object_t *o = find_obj(dev, blob_id);
    if (!o || o->kind != KMS_OBJ_BLOB) return 0;
    if (len) *len = o->opaque_len;
    return o->opaque;
}

// ---------------------------------------------------------------------------
// Atomic state
// ---------------------------------------------------------------------------

kms_atomic_t *kms_atomic_begin(kms_device_t *dev) {
    if (!dev) return 0;
    kms_atomic_t *at = (kms_atomic_t *)kms_alloc(sizeof(*at));
    if (!at) return 0;
    memset(at, 0, sizeof(*at));
    at->dev = dev;
    return at;
}

// Find the index of an existing update for (obj,prop), or -1.
static int atomic_find(const kms_atomic_t *at, uint32_t obj, uint32_t prop) {
    for (uint32_t i = 0; i < at->count; i++)
        if (at->upds[i].obj_id == obj && at->upds[i].prop_id == prop)
            return (int)i;
    return -1;
}

int kms_atomic_add(kms_atomic_t *at, uint32_t obj_id, uint32_t prop_id,
                   uint64_t value) {
    if (!at || !at->dev) return 0;
    kms_device_t *dev = at->dev;
    kms_object_t *o = find_obj(dev, obj_id);
    if (!o) return 0;
    const kms_prop_def_t *d = prop_def(o, prop_id);
    if (!d) return 0;
    if (d->flags & KMS_PROP_IMMUTABLE) return 0;   // cannot change immutable
    if (d->kind == KMS_PROP_OBJECT && value != 0) {
        kms_object_t *t = find_obj(dev, (uint32_t)value);
        if (!t) return 0;
        if (d->target_kind && t->kind != d->target_kind) return 0;
    }
    int idx = atomic_find(at, obj_id, prop_id);
    if (idx < 0) {
        if (at->count >= at->cap) {
            uint32_t ncap = at->cap ? at->cap * 2 : 8;
            void *n = kms_alloc(ncap * (sizeof(*at->upds)));
            if (!n) return 0;
            if (at->upds) {
                memcpy(n, at->upds, at->count * sizeof(*at->upds));
                kms_free(at->upds);
            }
            at->upds = (void *)n;
            at->cap = ncap;
        }
        idx = (int)at->count++;
        at->upds[idx].obj_id = obj_id;
        at->upds[idx].prop_id = prop_id;
        at->upds[idx].value = value;
        at->upds[idx].held = 0;
    } else if (at->upds[idx].value == value) {
        return 1;                               // no-op
    } else {
        // Overwriting an OBJECT property: release the old held ref, take new.
        if (d->kind == KMS_PROP_OBJECT && at->upds[idx].held) {
            obj_release(dev, (uint32_t)at->upds[idx].value);
            at->upds[idx].held = 0;
        }
    }
    at->upds[idx].value = value;
    // Hold a reference on a non-zero OBJECT value while the state is alive.
    if (d->kind == KMS_PROP_OBJECT && value != 0) {
        obj_retain(dev, (uint32_t)value);
        at->upds[idx].held = 1;
    }
    return 1;
}

void kms_atomic_set_flags(kms_atomic_t *at, uint32_t flags) {
    if (at) at->flags = flags;
}
uint32_t kms_atomic_flags(kms_atomic_t *at) { return at ? at->flags : 0; }
uint32_t kms_atomic_count(kms_atomic_t *at) { return at ? at->count : 0; }

int kms_atomic_get(kms_atomic_t *at, uint32_t obj_id, uint32_t prop_id,
                   uint64_t *value) {
    if (!at || !value) return 0;
    int i = atomic_find(at, obj_id, prop_id);
    if (i < 0) return 0;
    *value = at->upds[i].value;
    return 1;
}

kms_atomic_upd_t kms_atomic_upd(kms_atomic_t *at, uint32_t index) {
    kms_atomic_upd_t r = {0, 0, 0};
    if (at && index < at->count) {
        r.obj_id = at->upds[index].obj_id;
        r.prop_id = at->upds[index].prop_id;
        r.value = at->upds[index].value;
    }
    return r;
}

void kms_atomic_destroy(kms_atomic_t *at) {
    if (!at) return;
    kms_device_t *dev = at->dev;
    for (uint32_t i = 0; i < at->count; i++) {
        if (at->upds[i].held) obj_release(dev, (uint32_t)at->upds[i].value);
    }
    if (at->upds) kms_free(at->upds);
    kms_free(at);
}

// ---------------------------------------------------------------------------
// Validation. Computes the "shadow" (live state + atomic updates) for every
// object and checks the cross-object invariants that are device-independent.
// The device backend's test_atomic is consulted separately for hardware
// feasibility (format/scale support).
// ---------------------------------------------------------------------------

// Effective value of (obj,prop): an atomic update overrides the live value.
static int shadow_get(kms_device_t *dev, kms_atomic_t *at,
                      uint32_t obj, uint32_t prop, uint64_t *out) {
    if (kms_atomic_get(at, obj, prop, out)) return 1;
    return kms_prop_get(dev, obj, prop, out);
}

static int mode_blob_valid(kms_device_t *dev, uint32_t blob_id,
                           uint32_t *hdisp, uint32_t *vdisp) {
    if (!blob_id) return 0;
    uint32_t len = 0;
    const kms_mode_t *m = (const kms_mode_t *)kms_blob_data(dev, blob_id, &len);
    if (!m || len < sizeof(*m)) return 0;
    if (m->hdisplay == 0 || m->vdisplay == 0) return 0;
    if (m->htotal < m->hdisplay || m->vtotal < m->vdisplay) return 0;
    if (hdisp) *hdisp = m->hdisplay;
    if (vdisp) *vdisp = m->vdisplay;
    return 1;
}

// Validate the shadowed global state. Returns 0 if any invariant fails.
static int kms_validate(kms_device_t *dev, kms_atomic_t *at) {
    // Pass 1: CRTCs — active CRTCs need a valid mode; a mode change needs
    // KMS_ATOMIC_ALLOW_MODESET.
    for (uint32_t i = 0; i < dev->count; i++) {
        kms_object_t *o = &dev->objs[i];
        if (o->kind != KMS_OBJ_CRTC) continue;
        uint64_t active = 0, mode_id = 0;
        shadow_get(dev, at, o->id, KMS_PROP_CRTC_ACTIVE, &active);
        shadow_get(dev, at, o->id, KMS_PROP_CRTC_MODE_ID, &mode_id);
        uint64_t live_mode = 0;
        kms_prop_get(dev, o->id, KMS_PROP_CRTC_MODE_ID, &live_mode);
        if (live_mode != mode_id && !(at->flags & KMS_ATOMIC_ALLOW_MODESET))
            return 0;                     // mode change without ALLOW_MODESET
        if (active) {
            if (!mode_blob_valid(dev, (uint32_t)mode_id, 0, 0)) return 0;
        }
    }
    // Pass 2: planes. A plane with a framebuffer must reference an active CRTC,
    // have a non-empty destination and a source rect that fits the fb, and a
    // primary plane must match the CRTC mode size.
    for (uint32_t i = 0; i < dev->count; i++) {
        kms_object_t *o = &dev->objs[i];
        if (o->kind != KMS_OBJ_PLANE) continue;
        uint64_t fb_id = 0, crtc_id = 0;
        shadow_get(dev, at, o->id, KMS_PROP_PLANE_FB_ID, &fb_id);
        shadow_get(dev, at, o->id, KMS_PROP_PLANE_CRTC_ID, &crtc_id);
        if (fb_id == 0) continue;                 // plane disabled
        if (crtc_id == 0) return 0;               // fb without a CRTC
        kms_object_t *crtc = find_obj(dev, (uint32_t)crtc_id);
        if (!crtc || crtc->kind != KMS_OBJ_CRTC) return 0;
        kms_object_t *fb = find_obj(dev, (uint32_t)fb_id);
        if (!fb || fb->kind != KMS_OBJ_FB) return 0;
        uint64_t crtc_active = 0;
        shadow_get(dev, at, (uint32_t)crtc_id, KMS_PROP_CRTC_ACTIVE, &crtc_active);
        if (!crtc_active) return 0;               // CRTC must be active
        uint64_t cw, ch, sw, sh, sx, sy;
        shadow_get(dev, at, o->id, KMS_PROP_PLANE_CRTC_W, &cw);
        shadow_get(dev, at, o->id, KMS_PROP_PLANE_CRTC_H, &ch);
        shadow_get(dev, at, o->id, KMS_PROP_PLANE_SRC_W, &sw);
        shadow_get(dev, at, o->id, KMS_PROP_PLANE_SRC_H, &sh);
        shadow_get(dev, at, o->id, KMS_PROP_PLANE_SRC_X, &sx);
        shadow_get(dev, at, o->id, KMS_PROP_PLANE_SRC_Y, &sy);
        if (cw == 0 || ch == 0 || sw == 0 || sh == 0) return 0;
        uint64_t fw, fh;
        kms_prop_get(dev, (uint32_t)fb_id, KMS_PROP_FB_WIDTH, &fw);
        kms_prop_get(dev, (uint32_t)fb_id, KMS_PROP_FB_HEIGHT, &fh);
        // Source rect is 16.16 fixed: src_x + src_w <= fb_w << 16.
        if (sx + sw > (fw << 16) || sy + sh > (fh << 16)) return 0;
        // A primary plane must scan out the full CRTC mode; overlay/cursor
        // planes must fit within it.
        uint64_t ptype = KMS_PLANE_PRIMARY;
        kms_prop_get(dev, o->id, KMS_PROP_PLANE_TYPE, &ptype);
        uint32_t mh = 0, mv = 0;
        uint64_t mode_id = 0;
        shadow_get(dev, at, (uint32_t)crtc_id, KMS_PROP_CRTC_MODE_ID, &mode_id);
        if (ptype == KMS_PLANE_PRIMARY) {
            if (!mode_blob_valid(dev, (uint32_t)mode_id, &mh, &mv)) return 0;
            if (cw != mh || ch != mv) return 0;   // primary fills the mode
        } else {
            uint32_t chdisp = 0, cvdisp = 0;
            if (mode_blob_valid(dev, (uint32_t)mode_id, &chdisp, &cvdisp)) {
                if (cw > chdisp || ch > cvdisp) return 0;
            }
        }
    }
    // Pass 3: connectors — a wired CRTC must be a real, active CRTC.
    for (uint32_t i = 0; i < dev->count; i++) {
        kms_object_t *o = &dev->objs[i];
        if (o->kind != KMS_OBJ_CONNECTOR) continue;
        uint64_t crtc_id = 0;
        shadow_get(dev, at, o->id, KMS_PROP_CONN_CRTC_ID, &crtc_id);
        if (crtc_id == 0) continue;
        kms_object_t *crtc = find_obj(dev, (uint32_t)crtc_id);
        if (!crtc || crtc->kind != KMS_OBJ_CRTC) return 0;
        uint64_t active = 0;
        shadow_get(dev, at, (uint32_t)crtc_id, KMS_PROP_CRTC_ACTIVE, &active);
        if (!active) return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Commit
// ---------------------------------------------------------------------------

int kms_atomic_commit(kms_atomic_t *at) {
    if (!at || !at->dev) return 0;
    kms_device_t *dev = at->dev;
    if (!kms_validate(dev, at)) return 0;
    if (!dev->ops->test_atomic) return 0;
    if (!dev->ops->test_atomic(dev, at)) return 0;
    if (at->flags & KMS_ATOMIC_TEST_ONLY) return 1;   // nothing applied
    if (dev->ops->commit_atomic && !dev->ops->commit_atomic(dev, at))
        return 0;                                     // backend refused
    // Swap: write the atomic updates into the live objects, transferring the
    // atomic state's object references so a changed value's pointed-to object
    // stays alive for as long as the live property uses it.
    for (uint32_t i = 0; i < at->count; i++) {
        uint32_t obj_id = at->upds[i].obj_id;
        uint32_t prop_id = at->upds[i].prop_id;
        kms_object_t *o = find_obj(dev, obj_id);
        if (!o) continue;
        int pi = prop_index(o, prop_id);
        if (pi < 0) continue;
        const kms_prop_def_t *d = &o->defs[pi];
        uint64_t old = o->vals[pi];
        uint64_t nv = at->upds[i].value;
        if (d->kind == KMS_PROP_OBJECT && old != nv) {
            // Transfer the state's ref to the live property (it is no longer
            // owned by the atomic state), release the old value's ref.
            at->upds[i].held = 0;
            o->vals[pi] = nv;
            if (old) obj_release(dev, (uint32_t)old);
        } else {
            o->vals[pi] = nv;
        }
    }
    if (dev->ops->post_commit) dev->ops->post_commit(dev, at);
    return 1;
}

// ---------------------------------------------------------------------------
// Iteration
// ---------------------------------------------------------------------------

uint32_t kms_obj_count(kms_device_t *dev, uint8_t kind) {
    if (!dev) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < dev->count; i++)
        if (dev->objs[i].kind == kind) n++;
    return n;
}

uint32_t kms_obj_id_at(kms_device_t *dev, uint8_t kind, uint32_t index) {
    if (!dev) return 0;
    uint32_t seen = 0;
    for (uint32_t i = 0; i < dev->count; i++) {
        if (dev->objs[i].kind == kind) {
            if (seen == index) return dev->objs[i].id;
            seen++;
        }
    }
    return 0;
}
