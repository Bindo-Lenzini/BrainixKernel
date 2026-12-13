# Capability CSpace audit — Stage 2

Date: 2026-12-14
Scope: `include/cap.h`, `src/cap.c`, `src/task.c`, `src/syscall.c`,
`tests/cap_cspace_test.c`, `Makefile`.

## Result

Implemented the strict capability model for per-task capability spaces
(CSpace): capability tokens with an explicit rights bitmask, per-task CSpace
tables, attenuation through derivation, and a cascade revocation over the
capability inheritance tree. The kernel build is clean, the host suite passes
**301 checks (0 fail)**, the concurrent CSpace stress passes, and libFuzzer
reports **0 crashes / 0 leaks across 5,000,000 runs** (plus a 250,000-run
confirmation with the stricter snapshot oracle).

## What was implemented

- **Capability model** (`include/cap.h`): `cap_t` carries a rights bitmask
  (`CAP_RIGHT_READ/WRITE/EXEC/DERIVE/REVOKE/DELEGATE`), an object reference,
  a per-slot `generation`, and inheritance-tree links (`parent`,
  `first_child`, `next_sibling`). A CSpace is a fixed `CSPACE_SIZE` (64) slot
  table guarded by an IRQ-safe spinlock.
- **Minting is kernel-only** (`cspace_insert`): user tasks obtain capabilities
  only by deriving attenuated children, so they can never mint a capability
  with rights they do not already hold.
- **Attenuation** (`cap_derive`): a child capability's rights must be a
  non-empty subset of the parent's rights and the parent must grant
  `CAP_RIGHT_DERIVE`. The child is linked into the parent's inheritance subtree.
- **Cascade revocation** (`cap_revoke`): revoking a capability transitively
  revokes every capability derived from it. The subtree is collected first
  (iterative DFS with a visited bitmap so a corrupt cycle cannot loop) and the
  root is detached from its parent before the slots are freed.
- **Single delete with reparenting** (`cap_delete`): removes one capability and
  reparents its children to its former parent, so no live capability is
  orphaned.
- **Use-after-revoke safety**: slots carry a monotonic `generation`; a
  `cap_handle_t` is `(index, generation)` and is validated by
  `cap_handle_valid`. A stale handle taken before a revoke never matches after
  the slot is reused.
- **Per-task CSpace** (`src/task.c`): every task gets a CSpace at creation,
  bootstrapped with a root authority capability for the task itself; fork
  deep-copies the CSpace into an independent CSpace (`cspace_copy`, no parent
  link into the source, so revocation in one task never reaches another); the
  CSpace is freed on task destroy.
- **Syscall surface** (`src/syscall.c`): `cap_derive`, `cap_revoke`,
  `cap_delete`, `cap_rights` operate on the calling task's own CSpace. They are
  the first consumer that demonstrates the capability model as the access
  authority: a task can only act on capabilities it holds and only within the
  rights it was granted (no `uid == 0` bypass path).

## Audit

### Findings fixed

1. **Resource leak on task-create failure** (`src/task.c`, `alloc_task`): the
   just-allocated CSpace was not freed when the kernel-stack page allocation
   failed. Fixed to destroy and free the CSpace on that error path.
2. **Silent 64→32-bit rights truncation** (`src/syscall.c`,
   `sys_cap_derive`): a user-supplied 64-bit rights value with high bits set
   (e.g. `0x1_0000_0001`) would be truncated to a different, still-valid rights
   set. Fixed to reject any value with bits outside `CAP_RIGHT_ALL` on the full
   width before truncation.

### Positive checks (no issue found)

- **Privilege escalation**: derivation is strictly attenuating
  (`child.rights ⊆ parent.rights`, `CAP_RIGHT_DERIVE` required); there is no
  operation that widens rights or mints a capability. Revoke/delete require
  `CAP_RIGHT_REVOKE` in the syscall path; the raw operations are kernel-internal
  and not reachable from a user task. The harness asserts deep chains never
  re-acquire a right the parent lacks.
- **Use-after-free / dangling references**: every slot access is bounds-checked
  against `CSPACE_SIZE`; the `generation` tag invalidates handles after revoke
  and after slot reuse. `cap_lookup` only returns live slots.
- **Integer overflow**: rights are `uint32_t` and validated against
  `CAP_RIGHT_ALL` before any bitwise use; the revocation visited bitmap uses a
  `uint64_t` guarded by a compile-time assert (`CSPACE_SIZE <= 64`); the `used`
  counter is guarded against underflow (`n <= used`) and is bounded by
  `CSPACE_SIZE`. Object pointers are opaque and never dereferenced by the model.
- **Out-of-bounds / corrupt tree**: `collect_subtree`, `unlink_child`, and
  `cap_delete` validate every child/sibling index before dereference and abort
  the operation on a corrupt link instead of walking out of bounds.
- **SMP races**: every operation holds the CSpace spinlock; `cspace_copy` locks
  the two CSpaces in address order so concurrent copies cannot deadlock. The
  CSpace lock is a leaf lock (no operation acquires any other lock), and the
  only callers under another lock (`task_destroy` after `sched_lock` is
  released, `task_fork_clone` with no lock held) keep the lock graph acyclic.
- **Resource lifetime**: fork copies are independent; failure paths in
  `task_fork_clone` release the CSpace, credentials, descriptors, and kernel
  stack; `task_destroy` frees the CSpace.

## Fuzzing

- **Standalone** (`make cap-cspace-stress`): deterministic regressions for
  attenuation, revocation cascade, delete-with-reparent, generation stale
  handles, fork-copy independence, bounds/overflow, and no-privilege-escalation,
  plus an 8-thread × 4000-iteration concurrent stress on a shared CSpace
  (`-fsanitize=address,undefined`). All pass.
- **libFuzzer** (`make cap-cspace-fuzz`): a single-threaded state machine that
  mints, derives, revokes, deletes, looks up, checks rights, and copies
  capabilities, validating the full invariant set after every step (used == live
  count, no cycles, bidirectional parent/child links, attenuation, reachability)
  and checking revoke/delete against a pre-op snapshot oracle so a wrong-subtree
  removal or unexpected side effect is caught. **5,000,000 runs, 0 crashes,
  0 leaks**; a 250,000-run confirmation with the stricter snapshot oracle also
  passes.

## Next

Stage 3 (user-space drivers) remains next. The remaining capability work is to
route existing IPC/VFS/syscall authorization through the CSpace (the IPC and VFS
paths currently carry their own per-descriptor rights), which is a follow-up
integration step rather than part of this model.
