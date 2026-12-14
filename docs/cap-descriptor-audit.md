# IPC/VFS descriptor capability binding and cascade revocation — Stage 5

Date: 2026-12-14
Scope: `include/cap.h`, `src/cap.c`, `include/task.h` (`src/task.h`), `src/task.c`,
`src/syscall.c`, `tests/cap_descriptor_test.c`, `Makefile`.

## Result

Bound IPC endpoints and VFS descriptors to capability tokens in the owning
task's CSpace so that revoking a capability — a single descriptor token, a
resource-scoped cascade, or a whole CSpace on service teardown — invalidates
the descriptor's use even while the descriptor itself stays open. A descriptor
operation requires its token to be live, the same generation that was minted
for it, of the matching type/resource, and to grant the required right; a
revoked token (service death, cascade, or explicit `cap_revoke`) makes the
bound descriptor fail closed immediately. The kernel build is clean, the host
suite passes **391 checks (0 fail)** plus the new descriptor harness, and
libFuzzer reports **0 crashes / 0 leaks across 5,000,000 runs** on the new
descriptor state machine.

## What was implemented

- **Descriptor capability tokens** (`include/cap.h`, `src/cap.c`): a new
  capability binding for the two descriptor kinds —
  `CAP_TYPE_IPC_END` (an IPC endpoint, resource id `(ipc_idx << 8) | endpoint`)
  and `CAP_TYPE_VFS_NODE` (a BKFS/initrd file or VFS proxy, resource id = the
  fd index). `cap_mint_descriptor()` mints a root token carrying a non-empty
  subset of `CAP_DESC_RIGHT_ALL` (READ/WRITE/DELEGATE); the token carries no
  DERIVE, so it is a leaf in the inheritance tree (it cannot derive children
  and is never a child). `cap_descriptor_authorized()` is the gate: it returns
  1 only for a live slot, the *same generation* that was minted, the matching
  type and resource id, and the required right. `cap_revoke_descriptors()`
  cascade-revokes every live token of a type/resource (the resource-scoped
  cascade primitive) and returns how many it freed.
- **Generation-tagged staleness** (`cap_descriptor_authorized`): the gate
  compares the token's slot generation against the generation captured at mint.
  A descriptor whose token was revoked and whose slot was reused is denied even
  if the new occupant happens to match the type and resource id, so a stale
  descriptor can never be confused with a new grant (dangling-descriptor
  detection on revoke/restart).
- **Per-descriptor binding** (`src/task.c`, `src/task.h`): every IPC endpoint
  (`task_install_ipc_endpoint`, `task_adopt_ipc_endpoint_at`, `sys_ipc_pair`)
  and VFS descriptor (`sys_open` for BKFS/initrd, `sys_vfs_fd` for a proxy,
  the file/endpoint receive path) is minted a token by `task_fd_mint_token()`,
  which records the slot index and generation in the fd and revokes any prior
  token (so an fd that transitions IPC -> VFS proxy, or whose rights are
  restricted, never leaves a stale token behind). `task_fd_release()` revokes
  the fd's token before releasing the underlying resource. `fork` clears the
  copied token index during the fd clone (so a retain-failure rollback cannot
  revoke a token the child does not yet own) and restores it after `cspace_copy`
  succeeds, giving the child an independent token at the same slot index;
  `dup2` mints a fresh token per duplicated descriptor so closing one fd cannot
  revoke the token the other uses.
- **Operation gates** (`src/syscall.c`, `task_fd_cap_ok`): IPC send/receive/map,
  endpoint/file/VFS transfers, VFS proxy read/write requests, and BKFS/initrd
  read/write all require the bound token to grant the mapped capability right
  (`SEND -> WRITE`, `RECEIVE/MAP -> READ`, `DELEGATE -> DELEGATE`,
  `FD_RIGHT_* -> READ/WRITE/DELEGATE`). Fds without a token (a mint that failed
  on slot exhaustion, or a non-descriptor resource such as a pipe/socket) fall
  back to their descriptor rights — never below the pre-Stage-5 behavior.
  `sys_fd_restrict` re-mints the token so restricting the fd rights also
  narrows the capability.
- **Cascade on service teardown** (`src/service.c`, `src/sched.c`): a dying
  service's CSpace is `cap_revoke_all`'d while it is still alive, which
  invalidates every one of its IPC endpoint and VFS descriptor tokens
  immediately (the fds stay open but fail closed on use). A restarted service
  mints fresh tokens in a fresh CSpace, so no old descriptor grant survives.

## Audit

### Findings fixed

1. **dup2 token aliasing** (`src/syscall.c`, `sys_dup2`): `*fnew = copy` copied
   the source fd's `cap_idx`, so the subsequent `task_fd_mint_token` revoked the
   *source* fd's token (breaking its CSpace gate) before minting a fresh one.
   Fixed to clear the copied token index and generation before minting, so the
   duplicate gets its own independent token and the source is untouched.
2. **Token leak on IPC -> VFS proxy transition** (`src/task.c`,
   `task_fd_mint_token`): an IPC fd marked as a VFS proxy was re-minted as a
   VFS_NODE token without revoking its existing IPC_END token, leaking a
   capability per transition. Fixed to revoke any existing token first.
3. **Dangling-descriptor confusion** (`src/cap.c`, `cap_descriptor_authorized`):
   the gate matched only type/resource/rights, so a stale fd whose token slot
   was freed and reused by a token of the same type/resource could be
   re-authorized. Hardened with a slot-generation check (captured at mint and
   compared on every gate) so a revoked-then-reused slot never re-authorizes a
   stale descriptor.

### Positive checks (no issue found)

- **Rights bypass**: every IPC/VFS operation is gated on the bound token AND the
  fd's descriptor rights, so a task cannot exceed either. Descriptor tokens are
  minted without DERIVE, so they cannot be used to derive a wider grant, and
  `cap_mint_descriptor` rejects any right outside `CAP_DESC_RIGHT_ALL`. A
  revoked token denies the operation even if the fd rights still grant it.
- **UAF / dangling references**: a descriptor holds only a slot index and
  generation (never a `cap_t *`); the slot generation is preserved on free and
  incremented on reuse, so `cap_descriptor_authorized` denies after revoke. The
  underlying IPC channel is kept alive by the fd's `ipc_ref`, so a resource id
  cannot be reused while a stale fd exists (channel reuse requires the old
  refcount to drop). `task_fd_release` revokes the token before closing the
  resource, and `cap_revoke_all` on service exit runs while the task is alive.
- **Overflow / bounds**: `resource_id` for IPC is `((uint64_t)(uint32_t)ipc_idx
  << 8) | endpoint` — no overflow (`ipc_idx` is bounded by `IPC_MAX`); for VFS
  it is the fd index (`< TASK_MAX_FDS`). All cap indices are checked against
  `CSPACE_SIZE`; all fd indices against `TASK_MAX_FDS`; rights masks against
  `CAP_DESC_RIGHT_ALL`.
- **SMP races**: `cap_mint_descriptor`, `cap_descriptor_authorized`,
  `cap_revoke_descriptors` and `cap_revoke_all` all take the CSpace lock; the
  descriptor token bookkeeping is per-task (accessed only by the owning task,
  except the fork copy, which clears the token index during the clone). The
  concurrent descriptor stress (8 threads) passes against a reference model.
- **Leaks**: `task_fd_mint_token` revokes a prior token before re-minting and
  revokes the fresh token if the generation capture fails; every fd setup
  failure path (`sys_ipc_pair` copy failure, `sys_ipc_recv_*` transfer failure,
  fork retain/copy failure) releases both the token and the resource; a
  service restart frees the old CSpace (revoked) and mints fresh tokens.

## Fuzzing

- **Standalone** (`make cap-descriptor-stress`): deterministic regressions for
  mint validation (type/rights/resource, resource-id 0 sentinel, slot
  exhaustion), the authorization gate (right/type/resource/generation
  mismatch/dead slot/out-of-range/NULL CSpace), resource-scoped cascade revoke
  (count, unaffected siblings), whole-CSpace revoke on service teardown (tokens
  invalid, CSpace reusable), the leaf property of descriptor tokens (no DERIVE,
  no subtree), and an 8-thread concurrent stress matched against an independent
  reference model (`-fsanitize=address,undefined`). All pass.
- **libFuzzer** (`make cap-descriptor-fuzz`): a state machine that mints,
  revokes, cascade-revokes and authorizes descriptor tokens, comparing the gate
  against an independent reference model built from `cap_lookup` (which mirrors
  the actual CSpace state, not the gate's internals) after every step.
  **5,000,000 runs, 0 crashes, 0 leaks.**

## Next

The capability/CSpace route for IPC and VFS descriptors is complete: IPC
endpoints and VFS descriptors are bound to capability tokens, operations are
gated, and revoke (single, cascade, service teardown) invalidates them. The
next roadmap item is the Crypto Vault milestone (an isolated,
capability-controlled cryptographic key service), which builds on the CSpace
authority model and the bounded-authority reincarnation supervisor to hand a
key service exactly the device resources and endpoints it needs.
