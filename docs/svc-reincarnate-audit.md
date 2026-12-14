# Service reincarnation supervisor (bounded authority + cascade revocation) — Stage 4

Date: 2026-12-14
Scope: `include/cap.h`, `src/cap.c`, `include/service.h`, `src/service.c`,
`src/sched.c`, `src/kernel.c`, `tests/svc_reincarnate_test.c`, `Makefile`.

## Result

Implemented a service reincarnation supervisor that restarts failed user-space
services with bounded authority and cascade-revokes a dying service's whole
CSpace. A restarted service is granted exactly its registered authority —
never more — and a crash cannot leave stale capabilities behind. The kernel
build is clean, the host suite passes **391 checks (0 fail)**, the concurrent
reincarnation stress passes, and libFuzzer reports **0 crashes / 0 leaks across
5,000,000 runs**.

## What was implemented

- **Bounded-authority template** (`include/cap.h`, `src/cap.c`): a service is
  registered with an immutable `svc_authority_t` (a set of `svc_cap_entry_t`
  capabilities and `svc_ipc_bind_t` IPC endpoint bindings). `cap_mint_template()`
  mints exactly that authority into a CSpace: it pre-validates every entry,
  requires the whole template to fit (atomic — a partial mint is rolled back),
  and never widens rights or ranges. `cap_revoke_all()` cascade-revokes every
  capability in a CSpace (revoking each root frees its inheritance subtree),
  leaving all handles stale and the CSpace usable again.
- **Supervisor bookkeeping** (`include/service.h`, `src/service.c`,
  `svc_inst_*`): tracks the current instance by `task_id` so a stale death
  report (a task that is not the current instance) is ignored and a duplicate
  death is a no-op; schedules a restart only within the restart budget
  (`max_restarts`, which bounds a crash loop); and claims a pending restart
  atomically so two CPUs cannot restart the same service twice.
- **Kernel wiring** (`src/service.c`, `src/sched.c`, `src/kernel.c`):
  `service_on_task_exit()` is called from `sched_mark_current_dead()` while the
  dying task is still alive (before it is reaped), so its CSpace is valid for
  cascade revocation. `service_poll()` runs from the idle loop and performs the
  restart: creates a fresh task, mints exactly the registered authority, and
  re-connects the IPC endpoint bindings (reusing the channel when peers still
  hold it, or allocating a fresh one). The console-in/out and VFS services are
  registered at boot with their bounded authority (their IPC endpoints).
- **Death attribution**: a task that faults (EL0 data/instruction abort) or
  exits cleanly both reach `sched_mark_current_dead()`, so both are treated as a
  service failure and restarted (bounded). The fault path yields immediately
  after marking dead, so the revoked CSpace is never used again.

## Audit

### Findings fixed

1. **Resource leak on restart** (`src/service.c`, `service_poll`): if a fresh
   IPC channel was allocated (`ipc_alloc`) but `task_install_ipc_endpoint` then
   failed, the channel was left `used` with no endpoint holding a reference and
   was never released. Fixed to `ipc_abort()` a freshly-allocated channel on the
   failure path (a reused channel is never aborted).
2. **Empty-template handling** (`src/cap.c`, `cap_mint_template`): a NULL
   template with `count == 0` was rejected instead of being a valid empty
   authority. Fixed to accept an empty template (mints nothing) before checking
   the pointer. Caught by the harness.

### Positive checks (no issue found)

- **Privilege escalation on restart**: the authority is immutable after
  registration (`svc_inst_init` copies it once; nothing mutates it), and
  `cap_mint_template` mints exactly the template's types, objects, ranges and
  rights. A restarted service can never hold more authority than it was
  registered with. The per-task bootstrap `CAP_TYPE_SERVICE` self-capability is
  kernel-granted per-task identity (same for every task), not a resource grant:
  `cap_resource_access` rejects non-MMIO/DMA types, so it cannot be used to
  touch device memory.
- **Stale authority on restart**: a dying service's whole CSpace is
  cascade-revoked in `svc_inst_on_exit` (before the task is destroyed), and
  `slot_free` preserves each slot's generation, so every handle into the old
  authority is stale. `cap_mint_template` mints into a fresh CSpace with new
  generations, so no old capability can be confused with a new one.
- **Use-after-free / dangling references**: the registry stores only a
  `task_id` (never a `task_t *`), and `service_on_task_exit` is called while the
  task is still alive (it is `current` and not yet `switched_out`, so a parent
  cannot reap it between the death mark and the hook). A stale or duplicate
  death report is a no-op, so a double exit or a death racing a restart cannot
  revoke an unrelated CSpace or restart twice.
- **Integer overflow**: counts are bounded by `SVC_CAP_TEMPLATE_MAX` /
  `SVC_IPC_BIND_MAX` / `SVC_MAX`; `restart_count` only increments while
  `< max_restarts`; the mint rollback `used -= n` is safe because `n <= used`;
  the Stage 3 gate's `offset+len` / `base+offset` checks remain overflow-safe.
- **Out-of-bounds**: all arrays (`g_services`, `argv`, `cur_ipc_idx`, `minted`,
  template `caps`/`ipc`) are indexed only after validating the corresponding
  count against its bound; `copy_name` writes at most `SVC_NAME_MAX-1` + NUL.
- **SMP/IPC races**: `g_service_lock` serializes the bookkeeping; a restart is
  claimed atomically so concurrent idle CPUs cannot double-restart; the lock
  order is acyclic (`g_service_lock -> CSpace` on teardown, and
  `service_poll` releases `g_service_lock` before `sched_add`, so it never holds
  `g_service_lock -> sched_lock`). IPC channel reuse/refcounts stay balanced
  (the old task's ref drops on reap; the new task holds its own ref).
- **Resource lifetime**: on any restart failure the fresh task is destroyed
  (CSpace, AS, cred, kernel stack freed); a fresh IPC channel is aborted; the
  old authority is revoked but its CSpace is freed on task destruction.

## Fuzzing

- **Standalone** (`make svc-reincarnate-stress`): deterministic regressions for
  exact template minting, atomic rollback on invalid entry and slot exhaustion,
  cascade revocation (empty CSpace, stale handles), the bounded-authority
  restart invariant (old authority revoked, new authority never escalated,
  still bounded by the authority range), stale/duplicate death reports, the
  restart budget (including `max_restarts == 0`), and an 8-thread concurrent
  stress (claim atomicity + gate access under revoke) matched against an
  independent reference model (`-fsanitize=address,undefined`). All pass.
- **libFuzzer** (`make svc-reincarnate-fuzz`): a state machine that churns a
  service instance (start / death / claim+restart) and two CSpaces (mint /
  revoke / gate), checking the bounded-authority invariant, the restart budget,
  and the running-instance invariant after every step. **5,000,000 runs, 0
  crashes, 0 leaks.**

## Next

Stage 5 remains. The remaining capability work is to route the existing IPC/VFS
descriptor rights through the CSpace (the console and VFS services currently
carry per-descriptor rights), so a service revocation cascades into its
endpoints; the supervisor implemented here is the orchestration layer that
drives that integration.
