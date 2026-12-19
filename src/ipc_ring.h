// BrainixKernel — ipc_ring.h
//
// Zero-copy IPC ring channel subsystem (Roadmap 2.0 item 1).
//
// A ring channel is a contiguous region of pinned physical pages shared between
// exactly two capability endpoints:
//   - producer endpoint: a CAP_TYPE_IPC_RING capability with CAP_RIGHT_WRITE
//     (+ CAP_RIGHT_REVOKE) in the producer's CSpace;
//   - consumer endpoint: a CAP_TYPE_IPC_RING capability with CAP_RIGHT_READ
//     (+ CAP_RIGHT_REVOKE) in the consumer's CSpace.
//
// Each capability carries the ring's unique object id in object_ptr and the
// total mapping length in range_len. The capability is the authority: a task
// may map the ring only through its live endpoint capability, and only its own
// CSpace's endpoint (owner check; a forked copy of the CSpace does not gain
// access to the parent's ring). Producer data pages are mapped read/write;
// consumer data pages are mapped read-only, while the control page is mapped
// read/write for both ends so they can update head/tail.
//
// Lifetime / revocation:
//   - Closing an end (SYS_IPC_RING_DESTROY, SYS_CAP_REVOKE, SYS_CAP_DELETE, or
//     a whole-CSpace cascade on task death/service exit) unmaps that end's
//     window, marks the end closed, and publishes the closed flag in the shared
//     header so the peer can observe EOF. The peer end stays alive to drain
//     already-published data; the ring pages are freed only when both ends are
//     closed. No mapping outlives its capability.
//
// Locking: g_ring_lock protects the ring/mapping tables. It is never taken
// while holding a CSpace lock (cap_lookup releases the CSpace lock first), so
// the lock order is acyclic. MMU/phys calls are leaf operations below it.

#ifndef BRAINIX_IPC_RING_H
#define BRAINIX_IPC_RING_H

#include <stdint.h>
#include "cap.h"
#include "ipc_ring_proto.h"

// Maximum number of simultaneously live ring channels.
#define IPC_RING_MAX 16
// Maximum total mapped size of a ring (control page + payload pages).
#define IPC_RING_MAX_LEN IPC_RING_MAX_TOTAL_LEN

// Result codes (0 = OK, negative = error). IPC_RING_AGAIN (0) and
// IPC_RING_READY (1) are positive/zero returns of ipc_ring_wait_probe().
#define IPC_RING_OK        0
#define IPC_RING_EINVAL   (-1)
#define IPC_RING_EPERM    (-2)
#define IPC_RING_ENOENT   (-3)
#define IPC_RING_EBUSY    (-4)
#define IPC_RING_EBIG     (-5)
#define IPC_RING_EPROTO   (-6)
#define IPC_RING_ECLOSED  (-7)

#define IPC_RING_AGAIN     0
#define IPC_RING_READY     1

// Derive an endpoint role from a CAP_TYPE_IPC_RING capability's rights.
// Returns IPC_RING_ROLE_PRODUCER / IPC_RING_ROLE_CONSUMER, or -1 if the rights
// do not identify exactly one role (e.g. READ|WRITE is ambiguous and rejected).
static inline int ipc_ring_role_from_rights(uint32_t rights) {
    uint32_t rw = rights & (CAP_RIGHT_READ | CAP_RIGHT_WRITE);
    if (rw == CAP_RIGHT_WRITE) return (int)IPC_RING_ROLE_PRODUCER;
    if (rw == CAP_RIGHT_READ) return (int)IPC_RING_ROLE_CONSUMER;
    return -1;
}

// Initialize the ring subsystem. Safe to call once at boot.
void ipc_ring_init(void);

// Create a ring with `entries` slots of `slot_size` bytes and mint a producer
// endpoint capability into `prod_cs` and a consumer endpoint capability into
// `cons_cs` (they may be the same CSpace). On success stores the capability
// slot indices and returns IPC_RING_OK; on failure mints nothing and frees the
// backing pages. Neither capability carries CAP_RIGHT_DERIVE, so an endpoint
// cannot be duplicated or widened.
int ipc_ring_create(cspace_t *prod_cs, cspace_t *cons_cs,
                    uint32_t entries, uint32_t slot_size,
                    uint32_t *out_prod_cap, uint32_t *out_cons_cap);

// Map the ring authorized by `cap_idx` into the caller's address space at `va`
// (page-aligned). Maps the control page read/write and the data pages
// read/write for the producer or read-only for the consumer. Returns
// IPC_RING_OK and stores the mapped address in *out_va.
int ipc_ring_map(cspace_t *cs, uint32_t cap_idx, uint64_t va,
                 uint64_t ttbr0_pa, uint16_t asid, uint64_t *out_va);

// Unmap the ring window mapped at `va` in `cs`. Returns IPC_RING_OK or
// IPC_RING_ENOENT if no such mapping exists.
int ipc_ring_unmap(cspace_t *cs, uint64_t va);

// Read-only telemetry: number of live ring channels and their total mapped
// bytes. Used by SYS_SYSINFO / the System Monitor.
void ipc_ring_stats(uint32_t *live, uint64_t *bytes);

// Return metadata for a live endpoint capability (role, geometry, doorbell,
// whether the peer end is closed).
int ipc_ring_info(cspace_t *cs, uint32_t cap_idx, ipc_ring_info_t *out);

// Doorbell: validate the live endpoint capability, increment the shared
// doorbell counter, and return IPC_RING_OK. The syscall layer follows a
// successful notify with sched_wake_blocked() (which raises an IPI to wake a
// peer blocked in SYS_IPC_RING_WAIT).
int ipc_ring_notify(cspace_t *cs, uint32_t cap_idx);

// Non-blocking readiness probe for SYS_IPC_RING_WAIT. Returns:
//   IPC_RING_READY  (1) if the end can make progress (consumer data available /
//                       producer free slot available);
//   IPC_RING_AGAIN  (0) if the caller would need to block;
//   IPC_RING_ECLOSED (-7) if the peer end is closed and no progress is possible
//                       (for a consumer, only after draining queued data);
//   negative error code on invalid/revoked capability or protocol corruption.
int ipc_ring_wait_probe(cspace_t *cs, uint32_t cap_idx);

// Revoke the endpoint capability at `cap_idx` (requires CAP_RIGHT_REVOKE),
// unmap its window, close that end and wake the peer (by closing it). Returns
// IPC_RING_OK if the capability existed and was revoked.
int ipc_ring_destroy(cspace_t *cs, uint32_t cap_idx);

// Teardown hook for SYS_CAP_REVOKE / SYS_CAP_DELETE after the capability slot
// has already been revoked/freed: `ring_id` is the capability's object_ptr and
// `role` its endpoint role, both captured before revoke. Closes that end only
// if `cs` is its owner and it is still active. Returns 1 if an end was closed,
// 0 otherwise.
int ipc_ring_purge_slot(cspace_t *cs, uint64_t ring_id, uint32_t role);

// Whole-CSpace teardown hook (task death / service reincarnation): closes every
// endpoint owned by `cs`, unmapping its windows and waking peers by closing the
// end. Returns the number of endpoints closed.
int ipc_ring_purge_cspace(cspace_t *cs);

#ifdef IPC_RING_HOST_TEST
// Host harness controls (no-ops in the kernel build).
void ipc_ring_test_reset(void);
int ipc_ring_test_active(void);
int ipc_ring_test_alloc_regions(void);
int ipc_ring_test_alloc_pages(void);
int ipc_ring_test_mapped_regions(void);
void *ipc_ring_test_map_ptr(uint64_t va);
int ipc_ring_test_map_prot(uint64_t va, uint32_t *out_prot);
#endif

#endif // BRAINIX_IPC_RING_H
