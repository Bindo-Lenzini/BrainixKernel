// BrainixKernel — sbuf.h
//
// Shared zero-copy buffer subsystem (Stage 6 roadmap: safe shared-buffer data
// paths). A shared buffer is a contiguous region of pinned physical pages that
// a task maps into its own address space and reads/writes directly, with no
// kernel copy on the data path. Access is authorized by a CAP_TYPE_SBUF
// capability in the owning task's CSpace: the capability carries the buffer's
// base and bounded range_len, and every map/access is validated against the
// live capability (slot generation, type, rights, and an overflow-safe
// [offset, offset+len) subset of [0, range_len) check).
//
// Lifetime safety (no dangling pointers): the buffer is ref-counted per live
// mapping. Revoking the CAP_TYPE_SBUF capability (SYS_SBUF_DESTROY, a single
// SYS_CAP_REVOKE/SYS_CAP_DELETE, or a whole-CSpace revoke on service teardown
// or task death) unmaps every mapping the CSpace holds into the buffer and
// drops their refs; the buffer's physical pages are freed only when the last
// reference is dropped. A revoked-but-still-mapped window therefore becomes
// inaccessible (unmapped) rather than dangling.
//
// W^X: mappings go through mmu_map_user_page_prot, which enforces the physical
// W^X alias tracker (a writable window can never be executable), so a shared
// buffer cannot be turned into executable code while it is writable.
//
// Locking: sbuf uses a single spinlock (g_sbuf_lock) around the buffer and
// mapping tables. It is never held while taking a CSpace lock, and a CSpace
// lock is never held while taking it (the capability gate uses cap_lookup,
// which takes and releases the CSpace lock before the sbuf lock is taken), so
// the lock order is acyclic.

#ifndef BRAINIX_SBUF_H
#define BRAINIX_SBUF_H

#include <stdint.h>
#include "cap.h"

// Maximum number of shared buffers.
#define SBUF_MAX       16
// Maximum size of a single shared buffer. A device driver's DMA region (e.g.
// the EL0 virtio-net driver's RX/TX buffers + virtqueue rings) needs more than
// the old SBUF_MAX*PAGE_SIZE (64 KiB) bound, so this is a dedicated constant
// decoupled from the buffer count. The compositor's scanout image is a full
// framebuffer (up to a 4K display: 3840x2160x4 ~= 33 MiB), so the bound must
// cover that. Still bounded: the buffer is backed by contiguous pinned
// physical pages (phys_alloc_pages), so it is ultimately capped by available
// RAM.
#define SBUF_MAX_LEN   (64 * 1024 * 1024)
// Maximum number of concurrent mappings across all buffers.
#define SBUF_MAX_MAPS  64

// Result codes (0 = OK, negative = error).
#define SBUF_OK      0
#define SBUF_EINVAL  (-1)   // bad argument (null, misaligned, out-of-range)
#define SBUF_EPERM   (-2)   // capability missing / wrong type / missing right
#define SBUF_ENOENT  (-3)   // dead / stale handle (revoked or slot reused)
#define SBUF_EBUSY   (-4)   // no free buffer / mapping slot / buffer in use
#define SBUF_EBIG    (-5)   // length out of bounds / too large

// Initialize the shared-buffer subsystem. Safe to call once at boot.
void sbuf_init(void);

// Read-only telemetry: number of live buffers and their total backing bytes.
// Used by SYS_SYSINFO / the System Monitor. Takes the sbuf lock briefly.
void sbuf_stats(uint32_t *live, uint64_t *bytes);

// Create a shared buffer of `len` bytes (rounded up to a page) backed by
// contiguous pinned physical pages, and mint a CAP_TYPE_SBUF capability in
// `cs` that authorizes it (always carries CAP_RIGHT_REVOKE so the owner can
// destroy its own buffer; never carries CAP_RIGHT_DERIVE, so it cannot be
// derived and the buffer stays single-owner). On success stores the capability
// slot index in *out_cap_idx and returns SBUF_OK; on invalid length/rights,
// full table, or CSpace exhaustion returns a negative error and leaves the
// buffer table unchanged (a buffer is never allocated without a capability).
int sbuf_create(cspace_t *cs, uint64_t len, uint32_t rights,
                uint32_t *out_cap_idx);

// Map a window [offset, offset+len) of the buffer authorized by `cap_idx`
// into the caller's address space (ttbr0_pa/asid) at user virtual address
// `va`. `offset`, `len` and `va` must be page-aligned; the window must lie
// inside [0, range_len). Validates the live CAP_TYPE_SBUF capability and the
// requested `access_right`, pins the buffer (ref++), records the mapping, and
// maps the pages. On success stores the mapped user VA in *out_va and returns
// SBUF_OK; on any denial returns a negative error and maps nothing.
int sbuf_map(cspace_t *cs, uint32_t cap_idx, uint64_t va, uint64_t offset,
             uint64_t len, uint32_t access_right, uint64_t ttbr0_pa,
             uint16_t asid, uint64_t *out_va);

// Unmap the shared-buffer window mapped at user VA `va` in `cs`, drop the
// mapping's ref, and free the buffer's pages if this was the last reference.
// Returns SBUF_OK if a mapping was removed, SBUF_ENOENT if `va` is not a
// shared-buffer mapping in `cs`.
int sbuf_unmap(cspace_t *cs, uint64_t va);

// Validate an access [offset, offset+len) of the buffer authorized by
// `cap_idx` against the live capability (type, rights, bounds) and return the
// authorized base (buffer base + offset) if the window is authorized, else a
// negative error. This is the capability gate for a kernel-mediated window;
// user-space zero-copy access is authorized at map time and enforced by the
// mapping lifetime.
int64_t sbuf_access(cspace_t *cs, uint32_t cap_idx, uint64_t offset,
                    uint64_t len, uint32_t access_right);

// Destroy the shared buffer authorized by the capability at `cap_idx` in `cs`
// (requires CAP_RIGHT_REVOKE): unmap every mapping `cs` holds into the buffer,
// drop their refs, and free the buffer when the last reference is dropped.
// No-op (SBUF_OK) if the capability is already dead or is not a CAP_TYPE_SBUF.
int sbuf_destroy(cspace_t *cs, uint32_t cap_idx);

// Teardown hook: unmap every shared-buffer mapping owned by `cs` into the
// buffer whose physical base is `base_pa` (the CAP_TYPE_SBUF capability's
// object_ptr, captured by the caller *before* the capability is revoked) and
// drop their refs, freeing the buffer if its last reference is dropped. Called
// when a CAP_TYPE_SBUF capability is revoked/deleted by index, so no mapping
// outlives the authority that created it. Safe to call if the buffer is
// already gone. `base_pa` must be the buffer's base captured before revoke
// (a cap_lookup after the revoke would fail, since the slot is freed).
void sbuf_purge_slot(cspace_t *cs, uint64_t base_pa);
void sbuf_purge_cspace(cspace_t *cs);

#endif // BRAINIX_SBUF_H
