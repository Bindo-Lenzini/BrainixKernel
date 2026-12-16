# Zero-copy IPC ring channels — capability-gated shared-memory SPSC transport

Date: 2026-12-16
Scope: `src/ipc_ring.c`, `src/ipc_ring.h`, `include/ipc_ring_proto.h`,
`include/cap.h`, `src/cap.c`, `src/syscall.c`, `src/syscall.h`, `src/task.c`,
`src/service.c`, `src/kernel.c`, `Makefile`, `user/syscall.S`, `user/user.h`,
`user/ringdemo.c`, `tests/ipc_ring_test.c`.

## Result

Added a zero-copy single-producer/single-consumer (SPSC) IPC ring channel as
the first item of Roadmap 2.0. A ring is a contiguous region of pinned physical
pages shared between exactly two capability endpoints:

- producer endpoint: `CAP_TYPE_IPC_RING` with `CAP_RIGHT_WRITE | CAP_RIGHT_REVOKE`;
- consumer endpoint: `CAP_TYPE_IPC_RING` with `CAP_RIGHT_READ | CAP_RIGHT_REVOKE`.

Both endpoints carry the ring's unique object id in `object_ptr` and its total
mapped byte length in `range_len`. Neither capability carries
`CAP_RIGHT_DERIVE`, so an endpoint cannot be duplicated or widened by user
space. Every operation resolves the live capability through `cap_lookup`
(generation-checked), checks type, endpoint role, owning CSpace and bounded
range, and only then touches the ring.

The kernel never copies payload bytes on the data path. The control page
(`ipc_ring_hdr_t`: geometry, `head`/`tail`, doorbell, close flags, 64 slot
descriptors) is mapped read/write for both ends, while payload pages are mapped
read/write for the producer and **read-only** for the consumer. User space
writes/reads payloads directly through the shared mapping using the lock-free
SPSC helpers in `include/ipc_ring_proto.h`; `SYS_IPC_RING_NOTIFY` increments the
shared doorbell and wakes a peer blocked in `SYS_IPC_RING_WAIT`, which blocks
through the scheduler wait generation (`sched_block_retry_gen`) so a notify or
peer close cannot lose a wakeup.

Lifetime safety: closing an end (`SYS_IPC_RING_DESTROY`,
`SYS_CAP_REVOKE`/`SYS_CAP_DELETE`, or whole-CSpace teardown on task death /
service exit) unmaps that end's window, sets the peer-visible closed flag in the
shared header, and wakes waiters; the remaining end can drain already-published
data and then observes EOF (`IPC_RING_ECLOSED`). The physical pages are freed
only when both ends are closed. No mapping outlives its capability.

The kernel build is clean; `make host-test` passes **1227 checks (0 fail)**,
including the new IPC ring harness (**200 checks**), and libFuzzer drives the
ring API state machine for **250,000 runs with 0 crashes / 0 leaks** under
`-fsanitize=fuzzer,address,undefined`.

## What was implemented

- **Shared layout and protocol** (`include/ipc_ring_proto.h`):
  - Page 0 holds `ipc_ring_hdr_t` (magic `BKRING01`, version, geometry,
    `head`, `tail`, `doorbell`, `producer_closed`/`consumer_closed`,
    descriptors). Pages 1..N hold `entries` fixed-size slots of `slot_size`
    bytes.
  - Constants: `IPC_RING_MAX_ENTRIES = 64`,
    `IPC_RING_MAX_SLOT_SIZE = 1 MiB`, `IPC_RING_MAX_TOTAL_LEN = 16 MiB`.
  - Lock-free helpers: `ipc_ring_producer_begin` / `publish` (release store of
    `head`), `ipc_ring_consumer_begin` / `commit` (acquire load of `head`,
    release store of `tail`), with defensive validation of the shared header
    (entries/slot bounds, `data_offset`, monotonic `head`/`tail` and ring
    occupancy) so corrupted shared memory cannot drive out-of-bounds pointer
    arithmetic.
- **Kernel subsystem** (`src/ipc_ring.c`, `src/ipc_ring.h`):
  - `g_rings[IPC_RING_MAX=16]` guarded by `g_ring_lock`; unique ring id
    generation. `ipc_ring_init()` at boot near `sbuf_init()`.
  - **Create** (`ipc_ring_create`): validates geometry/total length
    (overflow-safe), allocates contiguous pages (`phys_alloc_pages`) and zeroes
    them before exposure, reserves a ring slot atomically
    (`publishing=1` sentinel so concurrent purge hooks skip a not-yet-published
    ring), then mints the producer and consumer capabilities with
    `cspace_insert_ranged` (atomic rollback on failure, freeing pages and
    clearing descriptors). Supports `prod_cs == cons_cs` and cross-CSpace
    creation (`prod_cs != cons_cs`).
  - **Map/unmap** (`ipc_ring_map`, `ipc_ring_unmap`): requires page-aligned VA
    in `[USER_CODE_BASE, USER_VA_LIMIT)` with the ring fitting below the limit,
    and the endpoint not already mapped (one window per endpoint). Control page
    `VM_READ|VM_WRITE`; data pages `VM_READ|VM_WRITE` for producer and
    `VM_READ` for consumer, installed with `mmu_map_user_page_prot` (W^X
    enforced) and per-page `phys_inc_ref`. MMU/phys calls run **outside**
    `g_ring_lock`, matching `sbuf.c`'s lock discipline; an in-flight mapping is
    pinned by `io_refs`/`map_state` so a racing close cannot free pages under
    it. Map failure rolls back and clears state.
  - **Info / notify / wait probe**: `ipc_ring_info` reports role, geometry,
    doorbell and `IPC_RING_INFO_PEER_CLOSED`; `ipc_ring_notify` increments the
    shared doorbell; `ipc_ring_wait_probe` returns `IPC_RING_READY` when the
    producer has a free slot / consumer has data, `IPC_RING_AGAIN` when the
    caller would block, `IPC_RING_ECLOSED` when the peer is gone and no data
    remains (consumer drains queued data first; producer sees closure even when
    full), and `IPC_RING_EPROTO` if shared queue indices are corrupt.
  - **Destroy / purge cascade**:
    - `ipc_ring_destroy`: requires `CAP_RIGHT_REVOKE`, revokes the capability
      first, then `ipc_ring_purge_slot`.
    - `ipc_ring_purge_slot(cs, ring_id, role)`: teardown for
      `SYS_CAP_REVOKE`/`SYS_CAP_DELETE`, taking `object_ptr` and role captured
      before the slot is freed; closes only if `cs` still owns that end.
    - `ipc_ring_purge_cspace(cs)`: whole-CSpace teardown; closes every end
      owned by `cs`.
    - Closing an end marks mapped windows orphaned (`map_orphan`) and
      `ring_drain_orphans()` unmaps them outside the lock; pages are freed only
      when both ends are inactive, no in-flight mapping exists, and no orphan
      remains.
- **Capability model** (`include/cap.h`, `src/cap.c`, `src/service.c`):
  - `CAP_TYPE_IPC_RING` appended to `cap_type_t` (no existing enum value
    shifted).
  - `cspace_insert_ranged`, `cspace_insert_ranged_locked`,
    `cap_mint_template`, and `service.c:authority_valid` treat
    `CAP_TYPE_IPC_RING` as a bounded resource requiring non-zero `range_len`
    (same rule as MMIO/DMA/SBUF).
  - Role derivation (`ipc_ring_role_from_rights`): exactly one of READ/WRITE is
    required; ambiguous `READ|WRITE` rights are rejected by every operation.
- **Syscalls 82–88** (`src/syscall.c`, `src/syscall.h`):
  - `SYS_IPC_RING_CREATE`: creates both endpoints in the caller's CSpace and
    copies the two slot indices to user space; rolls both endpoints back if
    `copy_to_user` fails.
  - `SYS_IPC_RING_MAP/UNMAP/INFO/NOTIFY/WAIT/DESTROY`: capability-gated
    wrappers. `NOTIFY` calls `sched_wake_blocked()` after a successful doorbell.
    `WAIT` returns the probe result; `IPC_RING_AGAIN` takes the scheduler
    blocking path with `sched_block_retry_gen(sp, wait_generation)` (ELR rewind
    on wake race; the original argument register is preserved for retry).
  - `sys_cap_revoke`/`sys_cap_delete` capture the capability before revoking,
    then route `CAP_TYPE_IPC_RING` to `ipc_ring_purge_slot` and wake blocked
    peers when an end actually closed.
- **Lifetime integration**: `ipc_ring_purge_cspace` in `task_destroy`
  **before** `mmu_destroy_user_as` (so unmaps use the live page tables), and in
  `svc_inst_on_exit` alongside `sbuf_purge_cspace`; `ipc_ring_init()` at boot;
  `src/ipc_ring.c` added to kernel sources and the service host harness.
- **User ABI/demo**: stubs in `user/syscall.S`, declarations in `user/user.h`,
  and `user/ringdemo.c` in `USER_PROGS` — maps producer/consumer endpoints at
  distinct VAs, round-trips payloads directly through shared memory, exercises
  info/doorbell/wait, verifies peer-close EOF, and tears down (manual demo,
  not in the smoke path).
- **Host harness** (`tests/ipc_ring_test.c`, `-DIPC_RING_HOST_TEST
  -DMMU_HOST_TEST`): kernel allocation/MMU calls are substituted with heap
  memory and a simulated mapping table so the same gate/lifetime/protocol logic
  is exercised identically; introspection helpers verify mapped protections,
  aliasing and page/region accounting.

## Audit

### Positive checks (no issue found)

- **Capability gate**: every operation goes through `cap_lookup`
  (generation-checked) → type check → unambiguous role → owning-CSpace check →
  live/active endpoint → `range_len == ring total_len`. A forked CSpace copy
  holding a copy of the endpoint capability can revoke only its own local copy
  and can never map, query, notify, wait on, or destroy the parent's ring
  (cross-CSpace test).
- **No-derive**: endpoints are minted without `CAP_RIGHT_DERIVE`, so they are
  leaves in the CSpace inheritance tree and cannot be duplicated/widened.
- **Bounds / overflow**: `entries × slot_size` and total page length are
  checked for overflow before allocation; map requires page alignment, VA in
  the user range, and `total_len <= USER_VA_LIMIT - va`; head/tail protocol
  checks reject `tail > head` and `head - tail > entries` (`EPROTO`), and
  consumer descriptor lengths are clamped to `slot_size`.
- **Zero-copy**: both endpoints alias the same pinned pages (the host test
  confirms producer/consumer payload pointers resolve to the identical backing
  memory); the kernel performs no payload copy on the data path, only
  allocation, mapping, capability validation and wakeups.
- **Protections / W^X**: producer control+data pages are RW; consumer control
  page is RW (to update `tail`) while consumer data pages are R-only, enforced
  through `mmu_map_user_page_prot`. No executable alias is created.
- **Revocation / lifetime**: destroying or revoking one end unmaps its window,
  marks the shared header closed, and wakes blocked peers; the peer can drain
  queued data and then observes `ECLOSED`. Pages stay alive until both ends are
  closed, then both window mappings and backing pages are freed (inventory
  checks in every test and in the fuzzer). `task_destroy` purges before
  destroying the address space; `svc_inst_on_exit` purges before the old CSpace
  is discarded.
- **SMP / locking**: `g_ring_lock` protects ring state; CSpace locks are
  acquired/released inside `cap_lookup` before `g_ring_lock` is taken (acyclic
  order); MMU/phys calls occur outside the ring lock with `io_refs`/`map_state`
  pinning the ring, and orphan-window unmapping drains outside the lock. A
  4-thread concurrent create/map/notify/destroy stress and a two-thread
  5000-message SPSC stream pass under ASan/UBSan.
- **Lost-wakeup safety**: `SYS_IPC_RING_WAIT` uses the scheduler wait
  generation; `NOTIFY`, `DESTROY`, and cap revoke/delete purge call
  `sched_wake_blocked()`. On a wake race the ELR is rewound and the syscall is
  retried with its original argument register preserved.

### Known limits / deferred (tracked, not implemented here)

1. **Cross-task endpoint transfer / delegation**: the kernel API
   `ipc_ring_create(prod_cs, cons_cs, ...)` supports creating a ring across two
   CSpaces, and the syscall creates both endpoints in the caller's CSpace.
   There is not yet a user-visible syscall to delegate/transfer a ring endpoint
   capability to another task's CSpace (nor a `cap_mint_template`-based service
   authority path for ring endpoints). That is the next Roadmap 2.0 item for
   zero-copy IPC; cross-service delegation is intentionally deferred rather
   than exposed without a complete transfer/attenuation design. (The same
   single-owner boundary applies to `sbuf`.)
2. **Large/dynamic buffers**: a ring is pinned in full at create time up to
   16 MiB and mapped in full through one window per endpoint; `mmap`/demand
   paging/page-cache backing is a later memory-management item.
3. **Ring event/wakeup**: `SYS_IPC_RING_WAIT` blocks through the scheduler and
   wakes on any wake-generation bump; targeted per-ring wait queues and
   multi-ring polling/`epoll`-style select are future work.

## Fuzzing

- **Standalone** (`make ipc-ring-stress`): 200 checks over capability gate
  validation (bounds, role ambiguity, wrong type, owner isolation, no-derive),
  ring table exhaustion/reuse, mapping validation and rollback, mapped page
  protections and pointer aliasing, SPSC fill/drain/wrap/descriptor semantics,
  wait-probe READY/AGAIN/ECLOSED/EPROTO, notify/doorbell, revoke/delete/purge
  slot & CSpace teardown with page/mapping accounting, same-CSpace syscall
  shape, a 4×150 concurrent create/map/destroy stress, and a two-thread
  5000-message zero-copy stream (`-fsanitize=address,undefined`).
- **libFuzzer** (`make ipc-ring-fuzz`): a state machine over two CSpaces and
  the fixed user VAs that creates (random valid/invalid geometry, same or cross
  CSpace), maps, unmaps, queries, notifies, waits, destroys, revokes/deletes
  and purges, asserting after every step that
  `alloc_regions == active`, `mapped_regions <= 2*active`, and that zero active
  rings implies zero mapped windows and zero allocated pages. **250,000 runs,
  0 crashes, 0 leaks** (`-fsanitize=fuzzer,address,undefined`, `-max_len=128`).
