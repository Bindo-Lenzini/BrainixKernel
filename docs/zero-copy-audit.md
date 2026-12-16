# Zero-copy shared buffers — capability-gated, ref-counted, W^X-safe

Date: 2026-12-15
Scope: `src/sbuf.c`, `src/sbuf.h`, `src/syscall.c`, `src/syscall.h`,
`src/cap.c`, `include/cap.h`, `src/task.c`, `src/service.c`, `src/kernel.c`,
`Makefile`, `user/syscall.S`, `user/user.h`, `user/sbufdemo.c`,
`tests/sbuf_test.c`.

## Result

Added an isolated, capability-gated shared zero-copy buffer subsystem (`sbuf`)
modelled on `cryptovault`. A buffer is a contiguous region of pinned physical
pages authorized by a `CAP_TYPE_SBUF` capability; the owning task maps a window
into its own address space and reads/writes it directly, with **no kernel copy
on the data path**. Every map/access is gated on the live capability (slot
generation, type, rights, and an overflow-safe `[offset, offset+len)` subset of
`[0, range_len)` bounds check). The capability is minted **without**
`CAP_RIGHT_DERIVE`, so a buffer is owned by exactly the CSpace that holds it and
can never be aliased, widened, or mapped by a foreign task.

Lifetime safety: the buffer is ref-counted per live mapping. Revoking the
capability (`SYS_SBUF_DESTROY`, a single `SYS_CAP_REVOKE`/`SYS_CAP_DELETE`, or a
whole-CSpace revoke on service teardown / task death) unmaps every mapping the
owner holds into the buffer and drops their refs; the physical pages are freed
only at the last reference, so a revoked or dead task never leaves a dangling
mapped window. W^X is enforced by `mmu_map_user_page_prot` (a writable window is
never executable, and conflicting writable+executable aliases are rejected).

The kernel build is clean; the host suite passes **578 checks (0 fail)**,
including the new `sbuf` harness, and libFuzzer reports **0 crashes / 0 leaks
across 1,000,000+ runs** of the sbuf state machine
(`-fsanitize=fuzzer,address,undefined`).

## What was implemented

- **`CAP_TYPE_SBUF`** appended to the `cap_type_t` enum (no existing value
  shifted). `cspace_insert_ranged` / `cspace_insert_ranged_locked` /
  `cap_mint_template` now accept a non-zero `range_len` for `CAP_TYPE_SBUF`
  (same bounded-resource rule as MMIO/DMA), so a buffer capability always
  carries its `range_len`.
- **`src/sbuf.c` + `src/sbuf.h`**: the subsystem. Two global tables —
  `g_buffers[SBUF_MAX=16]` and `g_maps[SBUF_MAX_MAPS=64]` — guarded by a single
  `g_sbuf_lock`. The lock is never held with a CSpace lock and a CSpace lock is
  never held with it (the gate uses `cap_lookup`, which takes/releases `cs->lock`
  first), so the order is acyclic.
- **Capability gate** (`sbuf_gate`): `cap_lookup` (live slot + generation) →
  type `CAP_TYPE_SBUF` → `access_right ⊆ c.rights` → bounds
  `offset <= range_len` and `len <= range_len - offset` (the overflow-safe
  subtraction form, identical to `cap_resource_access`). Returns
  `object_ptr + offset` (with a defensive non-wrap / non-sentinel check).
- **Create** (`sbuf_create`): validates length (page-rounded, ≤ `SBUF_MAX*PAGE`),
  requires READ and/or WRITE (rejects everything else, so no DELEGATE), always
  mints `CAP_RIGHT_REVOKE` (so the owner can destroy its own buffer — otherwise
  it would leak) and never `CAP_RIGHT_DERIVE`. Reserves a buffer slot atomically
  (used=1, base_pa=0 sentinel, owner bound) *before* minting the capability and
  publishes it (base/base_kva) only afterwards, so two concurrent creators can
  never claim the same slot.
- **Map** (`sbuf_map`): page-aligned `va`/`offset`/`len` required, gate
  validated, a mapping slot reserved, buffer `refs++`, then
  `sbuf_map_window` → `mmu_map_user_page_prot` per page (W^X enforced) with
  `phys_inc_ref` per page. On a partial map failure the window is rolled back
  and the ref dropped. The MMU/phys calls are outside `g_sbuf_lock`.
- **Unmap** (`sbuf_unmap`): finds the mapping, drops `refs`, and frees the
  buffer when `dying && refs==0`; unmap happens outside the lock.
- **Access** (`sbuf_access`): the gate only (kernel-mediated window);
  user-space zero-copy access is authorized at map time and enforced by the
  mapping lifetime.
- **Destroy / purge cascade**:
  - `sbuf_destroy`: captures `object_ptr`, `cap_revoke`s the capability first
    (so no concurrent access can touch the buffer after this point), then
    unmaps every mapping the owner holds, marks `dying`, and frees at refs==0.
  - `sbuf_purge_slot(cs, base_pa)`: teardown for a single `SYS_CAP_REVOKE` /
    `SYS_CAP_DELETE`; `base_pa` is the `object_ptr` captured by the syscall
    *before* the revoke (a `cap_lookup` after the revoke would fail, since
    `cap_revoke`/`cap_delete` free the slot).
  - `sbuf_purge_cspace(cs)`: whole-CSpace teardown for `task_destroy` and
    `svc_inst_on_exit` (after `cap_revoke_all`); skips reserved, not-yet-published
    slots.
- **Syscalls 55–59** (`SYS_SBUF_CREATE/MAP/UNMAP/ACCESS/DESTROY`) in
  `src/syscall.c`, dispatched from `syscall_dispatch`. `SYS_SBUF_CREATE` rolls
  back the minted buffer if the capability index cannot be copied to user space
  (no leak). `SYS_CAP_REVOKE`/`SYS_CAP_DELETE` route `CAP_TYPE_SBUF` to
  `sbuf_purge_slot`.
- **Integration**: `sbuf_init()` at boot (`src/kernel.c`), `sbuf_purge_cspace`
  in `task_destroy` and `svc_inst_on_exit`; `sbuf.c` in the kernel `SRC_C`;
  user stubs/declarations in `user/syscall.S` + `user/user.h`; `sbufdemo`
  (`user/sbufdemo.c`) added to `USER_PROGS` as a manual end-to-end
  create→map→write/read-at-VA→unmap→destroy demo (not part of the smoke path).
- **Host harness** (`tests/sbuf_test.c`, `-DSBUF_HOST_TEST -DMMU_HOST_TEST`):
  the kernel `physmem`/`mmu` calls are substituted with host heap memory and
  no-op mapping so the *same* gate/lifetime logic is exercised identically.

## Audit

### Findings fixed

1. **HIGH — single-cap revoke never tore the buffer down (leaked pages)**
   (`src/syscall.c` `sys_cap_revoke`/`sys_cap_delete` + `src/sbuf.c`
   `sbuf_purge_slot`). `sys_cap_revoke`/`sys_cap_delete` call `cap_revoke` /
   `cap_delete` *first* (which frees the slot), then `sbuf_purge_slot`, which
   re-`cap_lookup`'d the index to recover `object_ptr` — but the slot was
   already freed, so the lookup failed and the buffer was never torn down: its
   pages leaked and its mapping stayed live. Fixed: `sbuf_purge_slot` now takes
   the buffer's `base_pa` (the `object_ptr` captured by the syscall *before* the
   revoke), so it never depends on a post-revoke `cap_lookup`. Added a
   deterministic regression (`test_single_cap_revoke`) that mirrors the exact
   `cap_lookup → cap_revoke → sbuf_purge_slot` sequence and asserts the slot is
   dead and the window is unmapped. (Not caught by the earlier host test, which
   only exercised `sbuf_destroy` and `cap_revoke_all`+`purge_cspace`.)
2. **MEDIUM — concurrent create could claim the same buffer slot**
   (`src/sbuf.c` `sbuf_create`). A free slot was chosen under `g_sbuf_lock`,
   the lock released, and the slot filled only after the capability was minted
   — two threads could pick the same slot and overwrite each other's
   `base_pa`/owner, so a subsequent destroy/purge found no buffer (`notfound`)
   and leaked pages. Fixed: the slot is reserved atomically (used=1,
   base_pa=0 sentinel, owner bound) before minting and published (base/base_kva)
   only after; a purge skips reserved slots, and a mint failure releases the
   reservation.
3. **MEDIUM — a read-only (or access-only) buffer could never be destroyed**
   (`src/sbuf.c` `sbuf_create`). `rights` was minted as given, so a buffer
   created without `CAP_RIGHT_REVOKE` was undestroyable by its owner — a
   permanent leak. Fixed: `sbuf_create` always adds `CAP_RIGHT_REVOKE` to the
   minted rights (READ/WRITE are the only caller-selectable access rights;
   DELEGATE/DERIVE are rejected).
4. **LOW — capability + buffer leak on undeliverable handle**
   (`src/syscall.c` `sys_sbuf_create`). If `copy_to_user` of the returned slot
   index failed, the freshly minted buffer and capability leaked. Fixed:
   `sbuf_destroy` is called on the copy-failure path.

### Positive checks (no issue found)

- **Rights / type gate**: `sbuf_gate` requires a live slot (generation-checked
  `cap_lookup`), type `CAP_TYPE_SBUF`, and the requested READ/WRITE right
  present in the capability; missing right, dead slot, wrong type, zero-length
  or out-of-bounds window, and offset+len wrap are all denied. `CAP_TYPE_SBUF`
  is minted without DERIVE, so it cannot be widened or aliased.
- **Bounds / overflow**: `offset <= range_len` and `len <= range_len - offset`
  (the subtraction form cannot wrap); `object_ptr + offset` is re-checked for
  wrap and against the denial sentinel. Page alignment of `va`/`offset`/`len` is
  enforced at map time.
- **Owner isolation**: a buffer's `owner_cspace` is checked at map and destroy;
  a foreign CSpace holding a copy (were one ever minted) cannot map or destroy
  the buffer. Cross-CSpace test covers this.
- **UAF / stale handles**: the buffer is identified by its unique `base_pa`, and
  a cap can never be derived, so there is no fork-copy stale-handle aliasing.
  The gate uses generation-checked `cap_lookup`; `base_pa` is captured before a
  revoke frees the slot.
- **W^X**: all mapping goes through `mmu_map_user_page_prot`, which calls
  `phys_mapping_add` (rejects writable+executable and conflicting aliases). A
  writable shared buffer can never be executable.
- **SMP races**: `g_sbuf_lock` serializes buffer/map table access; it is never
  held with a CSpace lock, and a CSpace lock is never held with it, so the order
  is acyclic. The concurrent stress (8 threads × 4000 iterations) passes against
  ASan/UBSan.
- **Leaks**: create releases its reservation and frees pages on mint failure;
  destroy/purge unmap all mappings and free pages at refs==0; `SYS_SBUF_CREATE`
  rolls back on copy failure; service restart / task death purges the CSpace.

## Fuzzing

- **Standalone** (`make sbuf-stress`): deterministic regressions for the gate
  (bounds, offset==range_len, past-range, zero-length, UINT64_MAX wrap, DELEGATE
  right, READ|WRITE), the no-derive property, map/unmap refcount (free only at
  the last reference), misaligned window rejection, destroy, read-only buffer,
  whole-CSpace teardown after `cap_revoke_all`, the single-cap revoke sequence
  (capture → revoke → purge), cross-CSpace owner isolation, and an 8-thread
  concurrent create/map/unmap/destroy/purge stress
  (`-fsanitize=address,undefined`). All pass.
- **libFuzzer** (`make sbuf-fuzz`): a state machine that creates/maps/accesses/
  unmaps/destroys/purges with randomized lengths, offsets and rights, including
  whole-CSpace teardown mid-flight. **1,000,000 runs, 0 crashes, 0 leaks**
  (`-fsanitize=fuzzer,address,undefined`, `-max_len=128`).

## Next

Stage 6's core zero-copy route is complete: a capability-gated shared buffer
that a task maps and reads/writes directly with no kernel copy, ref-counted so
nothing dangles on revoke or death, and W^X-safe. The follow-up zero-copy SPSC
IPC ring channel subsystem (`CAP_TYPE_IPC_RING`, syscalls 82–88) is documented
in [`docs/ipc-ring-audit.md`](./ipc-ring-audit.md); it reuses the same
capability-gated pinned-page and unmap-on-revoke model while adding a shared
producer/consumer ring with doorbell/wait wakeups and peer-close EOF. Deferred
to a follow-up milestone (tracked, not implemented here):

- `mmap`-style dynamic window reservation and demand paging for large buffers
  (currently a buffer must be mapped in full at map time, and `len` is limited
  by `SBUF_MAX*PAGE`).
- Page-cache integration (backing large buffers with the page cache instead of
  pinning all pages up front).
- Cross-service delegation of an SBUF capability through `cap_mint_template` /
  the reincarnation supervisor (currently a buffer is single-owner and is not
  exported through a service template), so a service can hand a client exactly
  the shared window it needs.
