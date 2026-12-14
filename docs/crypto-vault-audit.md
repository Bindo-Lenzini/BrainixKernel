# Crypto Vault — isolated, capability-controlled cryptographic key service

Date: 2026-12-14
Scope: `src/cryptovault.c`, `src/cryptovault.h`, `src/sha256.c`, `src/syscall.c`,
`src/syscall.h`, `src/task.c`, `src/service.c`, `src/kernel.c`, `src/random.c`,
`include/cap.h`, `Makefile`, `tests/cryptovault_test.c`.

## Result

Added an isolated, capability-controlled key store and crypto engine to the
kernel. Keys live only in kernel memory, are generated from an injected entropy
source (`random_u64`, ARM `cntpct_el0` at boot; a deterministic PRNG in the host
harness), and are bound to a `CAP_TYPE_CRYPTO_KEY` capability in the owning
task's CSpace. Every operation is gated on that capability (live slot, matching
generation, correct type, required right) and on an owner CSpace check, so a
key can never be used, destroyed, or wiped by a foreign or forked capability.
Revoking the capability — `SYS_CRYPTO_DESTROY`, `SYS_CAP_REVOKE`/`SYS_CAP_DELETE`,
or a whole-CSpace revoke on service teardown/task death — zeroes the key
material. A restarted service mints fresh keys in a fresh CSpace; no key
material outlives its owner. The kernel build is clean; the host suite passes
**531 checks (0 fail)**, including the new Crypto Vault harness (**98 checks**),
and libFuzzer reports **0 crashes / 0 leaks across 5,000,000+ runs** of the
Crypto Vault state machine (multiple 5M campaigns, `-fsanitize=fuzzer,address,undefined`).

## What was implemented

- **ChaCha20 (RFC 8439, IETF 12-byte nonce / 32-bit counter)**
  (`src/cryptovault.c`): verified against the authoritative RFC 8439 test
  vector. The per-block key-loaded state (`x`/`y`) and the keystream buffer are
  zeroed on return so no key material lingers on the stack.
- **HMAC-SHA256** (`src/sha256.c`, reused): the one-shot `hmac_sha256` pads and
  XORs the key into `ipad`/`opad`, computes the inner/outer hashes, and zeroes
  `k`, `ipad`, `opad`, `inner` and the `sha256_ctx_t` after the final.
- **Key-slot table** (`g_keys[CRYPTO_MAX_KEYS]`, 16 slots): each slot records
  `used`, `type`, `key[32]`, `owner_cspace`, `owner_index`, `owner_gen`. The
  vault holds one global `g_vault_lock`; it is taken only when no CSpace lock is
  held (the gate uses `cap_lookup`, which takes and releases the CSpace lock
  first), so the lock order is acyclic.
- **Capability gate** (`key_slot_from_handle` + `slot_owned_locked`): resolves a
  handle to a slot only if the capability is live, the same generation that was
  minted, of type `CAP_TYPE_CRYPTO_KEY`, granting the required right, and the
  slot is still owned by the calling CSpace *with that exact index+generation*.
  This rejects stale handles (revoked-then-reused), foreign/forked copies, and
  a revoke-and-reuse racing the operation.
- **Key generation** (`crypto_vault_generate`): reserves a slot atomically,
  mints a `CAP_TYPE_CRYPTO_KEY` capability (`READ|WRITE|REVOKE`, no DERIVE —
  a leaf) with `object_ptr = slot index`, then commits the owner handle and
  derives 32 bytes from the entropy source (SplitMix64) only after the
  capability exists. A CSpace-full/mint failure releases the reservation.
- **Operations and rights**: `MAC`/`ENCRYPT` require `CAP_RIGHT_WRITE`;
  `VERIFY`/`DECRYPT` require `CAP_RIGHT_READ`; `DESTROY` requires
  `CAP_RIGHT_REVOKE`. `VERIFY` compares in constant time; the key is copied to
  the stack for ChaCha and zeroed afterwards.
- **Syscalls 49–54** (`SYS_CRYPTO_GEN/MAC/VERIFY/ENCRYPT/DECRYPT/DESTROY`) in
  `src/syscall.c`, dispatched from `syscall_dispatch` (6th arg via `f[5]`). The
  handlers bound-check `msglen`/`len` against `CRYPTO_MAX_DATA` and `maclen`
  against `CRYPTO_MAC_SIZE`, copy user data into fixed kernel buffers, and never
  export key material to user space (only the MAC, ciphertext, and nonce).
- **Purge cascade**:
  - `crypto_vault_purge_cspace(cs)` zeroes every slot whose `owner_cspace == cs`;
    called from `task_destroy` (before `cspace_destroy`) and `svc_inst_on_exit`
    (after `cap_revoke_all`). No CSpace lock is taken under `g_vault_lock`.
  - `crypto_vault_purge_slot(cs, slot, handle_index, handle_gen)` zeroes a slot
    only if `owner_cspace == cs` **and** `owner_index == handle_index` **and**
    `owner_gen == handle_gen`; called from `sys_cap_revoke`/`sys_cap_delete`
    (type+object captured before the revoke).

## Audit

### Findings fixed

1. **HIGH — stale capability could wipe a different live key**
   (`src/cryptovault.c`, `crypto_vault_purge_slot`, and `src/syscall.c`
   `sys_cap_revoke`/`sys_cap_delete`). `crypto_vault_purge_slot` wiped a slot on
   `owner_cspace == cs` alone. A forked capability copy that became stale (its
   slot freed when the parent revoked/destroyed the key, then reused by a new
   key owned by the *same* CSpace) would, when the holder revoked that stale
   copy, destroy the unrelated live key that had reused the slot — a
   stale-handle → wrong-slot purge. Fixed: `crypto_vault_purge_slot` now also
   takes the capability's index and generation and verifies `owner_index`/
   `owner_gen` match, so a stale or foreign capability can never wipe a slot it
   was not minted for. (Found via a libFuzzer reference-model divergence and
   confirmed with a deterministic regression, `test_stale_fork_revoke`.)
2. **MEDIUM — key-material stack leak in SHA-256**
   (`src/sha256.c`, `compress`). The 64-word message schedule `w[64]` carries
   the key-derived `ipad`/`opad` block for the HMAC's first compression and was
   not zeroed before return, leaving 256 bytes of key-derived material on the
   stack. Fixed: `mem_zero(w, sizeof(w))` at the end of `compress`.
3. **MEDIUM — generate reserve/commit window** (`src/cryptovault.c`,
   `crypto_vault_generate`). A slot is reserved (used/owner bound) before the
   capability is minted and committed only afterwards; a whole-CSpace purge in
   that window could wipe the reservation, and the commit would then write key
   material into a `used == 0` slot behind a live capability (a leak + an
   unusable key). Fixed: the commit re-checks that the slot is still reserved by
   this CSpace and, if not, revokes the just-minted capability and returns
   `CRYPTO_EBUSY` instead of leaving material behind.
4. **LOW — key + capability leak on undeliverable handle** (`src/syscall.c`,
   `sys_crypto_gen`). If `copy_to_user` of the returned index/generation failed,
   the freshly minted key and capability were leaked (unreachable by the caller,
   lingering until task death). Fixed: `crypto_vault_destroy` is called on the
   copy-failure path.
5. **Harness model fix** (`tests/cryptovault_test.c`, `ref_do_purge_cspace`).
   The fuzzer's reference model called `crypto_vault_purge_cspace` without first
   `cap_revoke_all`-ing the CSpace, leaving stale caps in the model that the
   kernel never has (the kernel always revokes the CSpace before/with the
   purge). The model now mirrors `svc_inst_on_exit`: `cap_revoke_all` then
   `purge_cspace`.

### Positive checks (no issue found)

- **Rights bypass**: every operation gates on the capability type, the required
  right, the minted generation, and the slot owner; MAC/ENCRYPT need WRITE,
  VERIFY/DECRYPT need READ, DESTROY needs REVOKE. `CAP_TYPE_CRYPTO_KEY` is
  minted without DERIVE, so it cannot be widened; a revoked token denies the
  operation. A forked copy (same index/generation, different owner CSpace) is
  rejected by the owner gate and cannot destroy or use the original key.
- **UAF / stale handles**: a handle is only index+generation (never a `cap_t *`
  or slot pointer). `key_slot_from_handle` compares the capability generation,
  and `slot_owned_locked` re-verifies `owner_cspace`/`owner_index`/`owner_gen`
  under the vault lock, so a revoke-and-reuse racing an operation is denied.
  `crypto_vault_destroy` zeroes the material before revoking the capability, so
  no key material survives a destroy.
- **Overflow / bounds**: `msglen`/`len` are checked against `CRYPTO_MAX_DATA`
  (240) before use; `maclen` must equal `CRYPTO_MAC_SIZE`; `slot` is checked
  against `CRYPTO_MAX_KEYS`; `h->index` against `CSPACE_SIZE`. ChaCha20's
  32-bit counter runs 0–3 for the max 240-byte message (no overflow). The
  syscall handlers copy into fixed `CRYPTO_MAX_DATA`-sized kernel buffers.
- **SMP races**: `g_vault_lock` serializes slot access; it is never held with a
  CSpace lock (the gate takes/releases `cs->lock` first), so the order is
  acyclic. `purge_cspace` compares owners under `g_vault_lock` alone. The
  concurrent stress (8 threads × 3000 iterations) passes against the reference.
- **Leaks**: `generate` releases its reservation on mint failure and revokes the
  minted capability if the commit finds the slot purged; `destroy` and the
  `purge_*` paths zero the key material; service restart frees the old CSpace
  (revoked) and mints fresh keys.

## Fuzzing

- **Standalone** (`make crypto-vault-stress`): 98 deterministic checks — RFC
  8439 ChaCha20 and RFC 4231 HMAC-SHA256 vectors, round-trip encrypt/decrypt,
  rights gating (each operation denied without the right), stale-handle
  rejection after revoke-and-reuse, cross-CSpace fork-copy isolation, stale
  fork-copy revoke that must not wipe a reused key, purge cascade, bounds
  (`CRYPTO_MAX_DATA+1` rejected), vault-full, an independent reference crosscheck
  for MAC/encrypt across both CSpaces, and an 8-thread concurrent stress
  matched against the reference model (`-fsanitize=address,undefined`). All
  pass.
- **libFuzzer** (`make crypto-vault-fuzz`): a state machine over two CSpaces
  that generates, destroys, purges, `cap_revoke`s and MAC/encrypts handles
  (live, foreign, or fabricated-stale), comparing every MAC/ciphertext against
  an independent reference model and asserting that stale/foreign handles are
  always rejected. **5,000,000 runs, 0 crashes, 0 leaks** (repeated over
  multiple campaigns with `-max_len=128`).

## Next

The Crypto Vault milestone is complete: an isolated key store that is gated by
the CSpace authority model, keyed to per-task capabilities, and cascade-purged
on service death/reincarnation. The next roadmap item is the zero-copy / shared
IPC buffer route (building on the descriptor capability binding and the
reincarnation supervisor to hand a service exactly the endpoints it needs).
