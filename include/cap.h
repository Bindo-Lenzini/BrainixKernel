// BrainixKernel — cap.h
//
// Strict capability model for per-task capability spaces (CSpace) with
// derivation (attenuation), revocation cascade over the inheritance tree, and
// generation-tagged slots for use-after-revoke safety.
//
// A capability grants a set of rights over an object. Capabilities are
// minted by the kernel (cspace_insert) and handed to a task's CSpace. A task
// may only derive *attenuated* children (child rights are a subset of the
// parent's rights) and may only revoke capabilities it holds the CAP_RIGHT_REVOKE
// right for. Revoking a capability transitively revokes every capability
// derived from it in the same CSpace (the inheritance tree).
//
// The model is strictly monotonic: a derived capability can never grant rights
// its parent does not already grant, so there is no privilege-escalation path
// through derivation, and revocation always removes the whole descendant
// subtree so no capability can outlive the authority that created it.
#ifndef BRAINIX_CAP_H
#define BRAINIX_CAP_H

#include <stdint.h>
#include "spinlock.h"

// Capability rights (bitmask). Rights are monotonic under derivation: a derived
// capability can never hold a right its parent does not hold.
#define CAP_RIGHT_READ     (1u << 0)  // may read the object
#define CAP_RIGHT_WRITE    (1u << 1)  // may write the object
#define CAP_RIGHT_EXEC     (1u << 2)  // may execute the object
#define CAP_RIGHT_DERIVE   (1u << 3)  // may derive child capabilities
#define CAP_RIGHT_REVOKE   (1u << 4)  // may revoke this capability
#define CAP_RIGHT_DELEGATE (1u << 5)  // may transfer to another CSpace (future)
#define CAP_RIGHT_ALL (CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_EXEC | \
                       CAP_RIGHT_DERIVE | CAP_RIGHT_REVOKE | CAP_RIGHT_DELEGATE)

typedef enum {
    CAP_TYPE_NONE = 0,   // free slot
    CAP_TYPE_VMEM,       // virtual-memory region
    CAP_TYPE_PMEM,       // physical-memory region
    CAP_TYPE_IRQ,        // interrupt line
    CAP_TYPE_IPC_END,    // IPC endpoint
    CAP_TYPE_VFS_NODE,   // filesystem node
    CAP_TYPE_SERVICE,    // generic service / task authority
    CAP_TYPE_MMIO,       // device MMIO window (bounded by range_len)
    CAP_TYPE_DMA_BUF,    // device DMA buffer (bounded by range_len)
    CAP_TYPE_CRYPTO_KEY, // Crypto Vault key slot (object_ptr = slot index)
    CAP_TYPE_SBUF,       // shared zero-copy buffer (bounded by range_len)
    CAP_TYPE_IPC_RING,   // zero-copy IPC ring endpoint (bounded by range_len)
} cap_type_t;

#define CAP_NO_SLOT (-1)
#define CAP_INDEX_MAX 63

typedef struct {
    uint32_t rights;        // CAP_RIGHT_* bitmask; 0 only for a free slot
    uint32_t type;          // cap_type_t; CAP_TYPE_NONE for a free slot
    uint64_t object_ptr;    // opaque object reference (type-specific)
    uint64_t range_len;     // bounded resource length (MMIO/DMA); 0 otherwise
    uint64_t generation;    // monotonic per-slot reuse counter (stale handles)
    int32_t  parent;        // slot index of the deriving capability, CAP_NO_SLOT
    int32_t  first_child;   // first derived child, CAP_NO_SLOT
    int32_t  next_sibling;  // next sibling under the same parent, CAP_NO_SLOT
} cap_t;

#define CSPACE_SIZE 64       // must be <= 64 so the visited bitmap fits a u64
#define CSPACE_BITMAP_MAX 64

typedef struct {
    spinlock_t lock;
    cap_t caps[CSPACE_SIZE];
    uint32_t used;          // number of live (non-free) capabilities
    // Reference count: threads of one group share a CSpace (descriptor tokens
    // are per-fd-table), while fork() gets an independent copy (refs == 1).
    // The last holder runs the teardown side effects and frees the CSpace.
    uint32_t refs;
} cspace_t;

// A capability reference that survives slot reuse: index plus the generation
// the slot had when the handle was taken. A handle is valid only if the slot
// is still live AND still has the same generation.
typedef struct {
    uint32_t index;
    uint64_t generation;
} cap_handle_t;

void cspace_init(cspace_t *cs);
void cspace_destroy(cspace_t *cs);

// Mint a new root capability (no parent). Kernel-internal authority: user tasks
// obtain capabilities only through derivation, so they can never exceed the
// rights of the capability they derived from.
// Returns 0 and stores the slot index in *out_index, or -1 on error.
int cspace_insert(cspace_t *cs, cap_type_t type, uint64_t obj, uint32_t rights,
                  uint32_t *out_index);

// Mint a new root capability that authorizes access to a bounded resource of
// `range_len` bytes starting at physical address `obj` (MMIO window or DMA
// buffer). Used by the kernel to hand a driver task a device-resource
// capability. Returns 0 and stores the slot index in *out_index, or -1.
int cspace_insert_ranged(cspace_t *cs, cap_type_t type, uint64_t obj,
                         uint64_t range_len, uint32_t rights,
                         uint32_t *out_index);

// Validate that the capability at `cap_idx` authorizes access to the byte range
// [offset, offset + len) of its resource with `access_right` (CAP_RIGHT_READ
// and/or CAP_RIGHT_WRITE), and return the authorized physical address
// (object_ptr + offset). The capability must be a live MMIO or DMA_BUF
// capability, must grant `access_right`, and the requested range must lie
// entirely inside [0, range_len). On any denial (missing right, out-of-range
// access, overflow, dead or wrong-type capability) returns UINT64_MAX and does
// not touch the resource. This is the MMIO/DMA capability gate: a driver may
// only touch the device bytes its capability covers, with only the rights it
// was granted.
uint64_t cap_resource_access(cspace_t *cs, uint32_t cap_idx,
                             uint64_t offset, uint64_t len,
                             uint32_t access_right);

// Derive a child capability with `rights` from `parent_index`. Requires the
// parent to be live and to hold CAP_RIGHT_DERIVE, and `rights` to be a non-empty
// subset of the parent's rights (attenuation). The child is linked into the
// parent's inheritance subtree.
// Returns 0 and stores the child slot index in *out_index, or -1 on error.
int cap_derive(cspace_t *cs, uint32_t parent_index, uint32_t rights,
               uint32_t *out_index);

// Revoke the capability at `index` and every capability derived from it
// (transitive cascade over the inheritance tree). If need_right is non-zero the
// capability must additionally grant all of those rights (authorization).
// Returns 0 on success, -1 on error (invalid index, missing right).
int cap_revoke(cspace_t *cs, uint32_t index, uint32_t need_right);

// Delete a single capability at `index` (not its descendants). Descendants are
// reparented to the deleted capability's parent, so no live capability is
// orphaned. If need_right is non-zero the capability must grant those rights.
// Returns 0 on success, -1 on error.
int cap_delete(cspace_t *cs, uint32_t index, uint32_t need_right);

// Look up a live capability. Returns 0 and copies it into *out, or -1 if the
// slot is free or out of range.
int cap_lookup(cspace_t *cs, uint32_t index, cap_t *out);

// Return 1 if the capability at `index` is live and grants all of `right`,
// else 0.
int cap_has_right(cspace_t *cs, uint32_t index, uint32_t right);

// Return the index of the first live capability of `type` in `cs`, or -1 if
// the CSpace has none. A driver task uses this to discover the device
// capability the kernel minted into its CSpace (e.g. its CAP_TYPE_MMIO window).
int cap_find_by_type(cspace_t *cs, cap_type_t type);
int cap_find_n_by_type(cspace_t *cs, cap_type_t type, uint32_t index);

// Return a handle for a live capability (for stale-detection), or 0 on error.
int cap_handle(cspace_t *cs, uint32_t index, cap_handle_t *out);

// Return 1 if `handle` still refers to a live capability (same index, same
// generation, slot not free), else 0.
int cap_handle_valid(cspace_t *cs, const cap_handle_t *handle);

// Deep-copy a CSpace (fork). The destination receives an independent copy: the
// copies carry no parent link into the source, so revocation in one CSpace
// never leaks into the other. Returns 0 on success.
int cspace_copy(cspace_t *dst, const cspace_t *src);

// First child / next sibling traversal (kernel/tooling helpers).
int32_t cap_first_child(cspace_t *cs, uint32_t index);
int32_t cap_next_sibling(cspace_t *cs, int32_t index);

// ---------------------------------------------------------------------------
// Service reincarnation: bounded authority templates and cascade revocation.
//
// A service instance is granted exactly the capabilities described by its
// template (the "bounded authority"). The template is immutable once the
// service is registered, so a restarted instance can never exceed the authority
// it was granted. Teardown is a cascade revocation of the whole CSpace, so no
// stale capability outlives the service that held it.
// ---------------------------------------------------------------------------

#define SVC_CAP_TEMPLATE_MAX 8

// A single capability a service instance is authorized to hold. For
// CAP_TYPE_MMIO / CAP_TYPE_DMA_BUF / CAP_TYPE_SBUF / CAP_TYPE_IPC_RING the
// bounded range is range_len; for all other types range_len is ignored (0).
typedef struct {
    cap_type_t type;
    uint64_t   object_ptr;   // opaque object reference (base for MMIO/DMA)
    uint64_t   range_len;    // bounded byte length (MMIO/DMA); 0 otherwise
    uint32_t   rights;       // CAP_RIGHT_* (bounded authority, non-zero)
} svc_cap_entry_t;

// Mint every capability described by `tpl` (count entries) into `cs`. The
// minted capabilities carry exactly the template's types, objects, ranges and
// rights, so a restarted service can never hold more authority than it was
// registered with. The mint is atomic: if any entry is invalid (zero rights,
// bad type, zero-length MMIO/DMA range) or the CSpace lacks space for the whole
// template, no capability is inserted and any partial mint is rolled back.
// Returns 0 on success, -1 on failure (CSpace left unchanged).
int cap_mint_template(cspace_t *cs, const svc_cap_entry_t *tpl, int count);

// Cascade-revoke every capability in `cs`: revoking each root capability frees
// its whole inheritance subtree, so the entire CSpace is emptied. After this
// every capability handle into `cs` is stale (its slot generation no longer
// matches) and the CSpace remains usable (may be minted again). This is the
// teardown step of service reincarnation: a dying service's authority is
// revoked before the task is destroyed, so no stale capability outlives it.
void cap_revoke_all(cspace_t *cs);

// ---------------------------------------------------------------------------
// Capability-token gating for IPC / VFS descriptor rights.
//
// An IPC endpoint or VFS descriptor is bound to a capability token in the
// owning task's CSpace. The descriptor is usable only while the token is live
// and grants the required right, so revoking the token (a single capability, a
// cascade, or a whole CSpace on service teardown) invalidates the descriptor's
// use even if the descriptor itself is still open.
// ---------------------------------------------------------------------------

// Rights a descriptor token may grant (READ/WRITE map to the IPC/VFS data
// rights, DELEGATE to the transfer right). Descriptor tokens are minted without
// DERIVE, so they are leaves in the inheritance tree.
#define CAP_DESC_RIGHT_ALL (CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_DELEGATE)

// Mint a descriptor capability token. `type` is CAP_TYPE_IPC_END or
// CAP_TYPE_VFS_NODE; `resource_id` uniquely identifies the resource (for
// CAP_TYPE_IPC_END, ((uint64_t)ipc_idx << 8) | endpoint; for CAP_TYPE_VFS_NODE,
// the fd index); `rights` is a non-empty subset of CAP_DESC_RIGHT_ALL. The
// token's object_ptr is set to resource_id so it can be matched on operations
// and revoked on teardown. Returns 0 and stores the slot index, or -1 on
// invalid input or slot exhaustion.
int cap_mint_descriptor(cspace_t *cs, cap_type_t type, uint64_t resource_id,
                        uint32_t rights, uint32_t *out_index);

// Return 1 if the live capability at `cap_idx` has generation `generation`, is
// of `type`, authorizes `resource_id` (object_ptr matches), and grants `right`.
// Returns 0 for a dead slot, a generation mismatch (a handle into a slot that
// was freed and reused), wrong type, wrong resource, missing right, or an
// out-of-range index. This is the descriptor gate: an IPC/VFS operation on a
// bound descriptor requires its token to be live AND to be the same generation
// that was minted for it, so a stale descriptor (whose token was revoked and
// the slot reused) is denied even if the new occupant happens to match the
// type and resource id.
int cap_descriptor_authorized(cspace_t *cs, uint32_t cap_idx,
                              uint64_t generation, cap_type_t type,
                              uint64_t resource_id, uint32_t right);

// Cascade-revoke every live capability of `type` authorizing `resource_id`
// (used to invalidate a task's IPC endpoints / VFS descriptors for a resource,
// or on service teardown). Descriptor tokens have no derived children, so each
// matching slot is unlinked from its parent and freed. Returns the number
// revoked (0 if none).
int cap_revoke_descriptors(cspace_t *cs, cap_type_t type, uint64_t resource_id);

#endif // BRAINIX_CAP_H
