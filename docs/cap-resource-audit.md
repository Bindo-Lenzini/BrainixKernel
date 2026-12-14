# Capability-gated device resource access (MMIO/DMA) — Stage 3

Date: 2026-12-14
Scope: `include/cap.h`, `src/cap.c`, `src/syscall.c`, `src/task.c`,
`tests/cap_resource_test.c`, `Makefile`.

## Result

Implemented the capability-controlled boundary for user-space device drivers:
device resources (MMIO windows and DMA buffers) are represented as bounded
capabilities, and any access is validated by a strict MMIO/DMA capability gate
that enforces the capability's rights and its bounded byte range. The kernel
build is clean, the host suite passes **335 checks (0 fail)**, the concurrent
resource-gate stress passes, and libFuzzer reports **0 crashes / 0 leaks across
5,000,000 runs**.

## What was implemented

- **Bounded device-resource capabilities** (`include/cap.h`, `src/cap.c`):
  new `CAP_TYPE_MMIO` and `CAP_TYPE_DMA_BUF` capability types carry a
  `range_len` (the bounded byte length of the resource) in addition to the
  physical base (`object_ptr`) and rights. `cspace_insert_ranged()` mints a
  resource capability (rejecting a zero-length range); derivation copies the
  range and never widens the rights, so an attenuated driver capability is
  still bounded by its parent's range.
- **MMIO/DMA capability gate** (`cap_resource_access`): given a capability
  index, an offset, a length, and an access right (READ and/or WRITE), it
  validates that the capability is live, is an MMIO/DMA resource, grants the
  access right, and that `[offset, offset+len)` lies entirely inside
  `[0, range_len)` (overflow-safe: `offset <= range_len` then
  `len <= range_len - offset`). On success it returns the authorized physical
  address `base + offset`; on any denial it returns `UINT64_MAX` and does not
  touch the resource. A driver can therefore only touch the device bytes its
  capability covers, with only the rights it was granted.
- **Syscall authorization through the CSpace** (`src/syscall.c`):
  `sys_dev_access(cap, offset, len, access_right)` runs the gate against the
  calling task's own CSpace, so access is granted only if the task holds the
  matching capability. Out-of-range indexes and non-READ/WRITE rights are
  rejected on the full 64-bit width before truncation.
- **Kernel grant path** (`src/task.c`, `src/task.h`):
  `task_grant_device_cap(task, type, base, len, rights)` mints a bounded
  device-resource capability into a task's CSpace — how the kernel hands a
  driver task its device resources. The driver then accesses the device only
  through the capability gate.

## Audit

### Findings fixed

1. **Denial-sentinel collision** (`src/cap.c`, `cap_resource_access`): a valid
   access whose computed physical address equals `UINT64_MAX` was
   indistinguishable from a denial. Fixed to reject `base + offset == UINT64_MAX`
   as denied, so a successful access always returns a value below the sentinel.
2. **Harness out-of-bounds read** (`tests/cap_resource_test.c`): the seed setup
   read `data[1]` on a 1-byte fuzz input. Fixed to index with `% size` like the
   rest of the harness (caught by ASan during the fuzz run).

### Positive checks (no issue found)

- **Out-of-bounds MMIO/DMA**: `offset + len > range_len`, `offset > range_len`,
  and zero-length accesses are all denied; the boundary case
  `offset + len == range_len` is allowed. `offset`/`len` are attacker-controlled
  64-bit values and the overflow-safe form `len <= range_len - offset` is used.
- **Privilege escalation**: access requires a live MMIO/DMA capability that
  grants the requested right; a non-resource capability, a dead (revoked)
  capability, and a reused non-resource slot are all denied. Derivation is
  attenuating, so a derived driver capability cannot widen rights or range.
- **Use-after-revoke / dangling**: a revoked capability denies access; the slot
  generation guards against stale handles.
- **Integer overflow**: `base + offset` wrap is rejected, as is
  `offset + len` wrap. The sentinel collision is closed.
- **SMP/IPC races**: the gate runs under the CSpace spinlock (a leaf lock); the
  concurrent stress (8 threads × 6000 iterations) matches the reference model
  on every access.
- **Resource lifetime**: device-resource capabilities are freed with the CSpace
  on task teardown; no resource mapping is leaked.

## Fuzzing

- **Standalone** (`make cap-resource-stress`): deterministic regressions for
  in-range/boundary access, out-of-range and missing-right denial, dead/stale
  and wrong-type capabilities, `offset+len` and `base+offset` overflow, the
  sentinel-collision rule, and derivation attenuation, plus a multi-threaded
  concurrent stress that matches every access against an independent reference
  model (`-fsanitize=address,undefined`). All pass.
- **libFuzzer** (`make cap-resource-fuzz`): a state machine that churns
  device-resource capabilities (mint/derive/revoke) and compares every access
  against an independent reference model, with random 64-bit offsets, lengths,
  and rights. **5,000,000 runs, 0 crashes, 0 leaks**.

## Next

Stage 4 (reincarnation: supervise and restart failed user-space services with
bounded authority) remains next. The remaining capability work is to route the
existing IPC/VFS descriptor rights through the CSpace (the console and VFS
services currently carry per-descriptor rights) so a service revocation
cascades into its endpoints; the device-resource access boundary implemented
here is the model for that integration.
