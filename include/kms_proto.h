// BrainixKernel — include/kms_proto.h
//
// Atomic KMS ABI between the kernel KMS layer and the EL0 compositor (gpud).
// This is the interface the compositor uses to drive the modesetting stack:
// the kernel owns the KMS object graph (CRTC/planes/connector/framebuffers)
// and the atomic state; the compositor issues atomic commits through it.
//
// The object ids below are the fixed, device-independent ids the kernel
// assigns when it builds the display graph at boot (the KMS core numbers
// objects from 1; the kernel reserves the low ids for the display). gpud
// learns them from the kms_ctrl_t control block (a write-once extension of the
// gpud control block) and references them in atomic commit requests.
//
// An atomic commit is carried on the existing gpud ring (GPUD_REQ_KMS). The
// ring is a single synchronous slot, so a commit carries a bounded set of
// property updates (kms_commit_req_t) — the display has few objects and the
// GUI's per-frame present touches a handful of properties (plane fb_id +
// damage, cursor position). The kernel validates and applies the commit via
// the KMS core; gpud is the device backend.

#ifndef BRAINIX_KMS_PROTO_H
#define BRAINIX_KMS_PROTO_H

#include <stdint.h>
#include "kms.h"

#define KMS_PROTO_MAGIC  0x4B4D5350u            // "KMSP"

// ---------------------------------------------------------------------------
// Fixed KMS object ids the kernel assigns when it builds the display graph.
// These match the ids the KMS core hands out at boot (in order). The driver
// object is always id 1 (created by kms_device_create).
// ---------------------------------------------------------------------------
enum {
    KMS_ID_DRIVER        = 1,
    KMS_ID_CRTC0         = 2,   // the primary CRTC
    KMS_ID_PLANE0        = 3,   // the primary scanout plane
    KMS_ID_PLANE_CURSOR  = 4,   // the hardware-cursor plane
    KMS_ID_CONN0         = 5,   // the (single) output connector
    KMS_ID_FB0           = 6,   // the kernel-owned boot framebuffer
};

// ---------------------------------------------------------------------------
// Device capabilities the kernel advertises to the compositor.
// ---------------------------------------------------------------------------
#define KMS_CAP_ATOMIC   (1u << 0)   // atomic commit is supported
#define KMS_CAP_CURSOR   (1u << 1)   // a hardware-cursor plane exists
#define KMS_CAP_SCALING  (1u << 2)   // planes can scale (SRC != CRTC size)

// ---------------------------------------------------------------------------
// The KMS control block (kernel -> gpud, write-once). The kernel fills it at
// boot (when it builds the display graph) and gpud fetches it with
// SYS_GPU_CTRL_GET alongside gpud_ctrl_t. It tells the compositor the object
// ids, the active mode, and what the kernel allows.
// ---------------------------------------------------------------------------
typedef struct {
    uint32_t magic;             // KMS_PROTO_MAGIC
    uint32_t crtc_id;           // KMS_ID_CRTC0
    uint32_t plane_id;          // KMS_ID_PLANE0
    uint32_t cursor_plane_id;   // KMS_ID_PLANE_CURSOR (0 = no cursor plane)
    uint32_t conn_id;           // KMS_ID_CONN0
    uint32_t fb_id;             // KMS_ID_FB0
    uint32_t mode_w;            // active mode visible width (pixels)
    uint32_t mode_h;            // active mode visible height (pixels)
    uint32_t fb_stride;         // fb0 bytes per row
    uint32_t capabilities;      // KMS_CAP_* bitmask
    uint32_t reserved;
} kms_ctrl_t;

// ---------------------------------------------------------------------------
// Atomic commit request (carried on the gpud ring, type GPUD_REQ_KMS).
// A bounded set of property updates; the display's per-frame present touches
// only a few. count must be <= KMS_COMMIT_MAX_UPDATES.
// ---------------------------------------------------------------------------
#define KMS_COMMIT_MAX_UPDATES 6

typedef struct {
    uint32_t obj_id;            // a KMS object id (KMS_ID_*)
    uint32_t prop_id;           // a KMS_PROP_* id
    uint64_t value;             // the new value
} kms_commit_upd_t;

typedef struct {
    uint32_t flags;             // KMS_ATOMIC_* (TEST_ONLY / ALLOW_MODESET)
    uint32_t count;             // number of updates
    kms_commit_upd_t upd[KMS_COMMIT_MAX_UPDATES];
} kms_commit_req_t;

#endif // BRAINIX_KMS_PROTO_H
