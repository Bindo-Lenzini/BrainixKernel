// BrainixKernel — cryptovault.h
//
// Crypto Vault: an isolated, capability-controlled cryptographic key store
// and crypto engine. Keys live in kernel memory (never exported to user
// space), are generated from kernel entropy, and are bound to a
// CAP_TYPE_CRYPTO_KEY capability in the owning task's CSpace. Every operation
// is gated on that capability (live slot, matching generation, the required
// right), and revoking it (SYS_CRYPTO_DESTROY, SYS_CAP_REVOKE, or a whole-
// CSpace revoke on service teardown) wipes the key material immediately, so a
// revoked or restarted service never leaves key material behind.
//
// Locking: the vault uses a single spinlock (g_vault_lock) around slot access.
// It is never held while taking a CSpace lock and a CSpace lock is never held
// while taking it (the capability gate uses cap_lookup, which takes and
// releases the CSpace lock before the vault lock is taken), so the lock order
// is acyclic.

#ifndef BRAINIX_CRYPTOVAULT_H
#define BRAINIX_CRYPTOVAULT_H

#include <stdint.h>
#include "cap.h"

// Key material size (32 bytes: HMAC-SHA256 key or ChaCha20 key).
#define CRYPTO_KEY_SIZE    32
// Number of key slots in the vault.
#define CRYPTO_MAX_KEYS    16
// ChaCha20 nonce size (RFC 8439, IETF 12-byte nonce / 32-bit counter).
#define CRYPTO_NONCE_SIZE  12
// HMAC-SHA256 output size.
#define CRYPTO_MAC_SIZE    32
// Maximum message / plaintext / ciphertext length for a single op.
#define CRYPTO_MAX_DATA    240

// Key types.
#define CRYPTO_KEY_HMAC    1u
#define CRYPTO_KEY_CHACHA  2u

// Result codes (0 = OK, negative = error).
#define CRYPTO_OK     0
#define CRYPTO_EINVAL (-1)   // bad argument (null, out-of-range, bad type)
#define CRYPTO_EPERM  (-2)   // capability missing / wrong type / missing right
#define CRYPTO_ENOENT (-3)   // dead / stale handle (revoked or slot reused)
#define CRYPTO_EBUSY  (-4)   // vault full
#define CRYPTO_EBIG   (-5)   // message / output length out of bounds

// A user-visible handle to a key: the capability slot index plus the slot's
// generation at mint time. A handle taken before a revoke never matches after
// the slot is reused (the gate checks both), so a stale handle cannot address
// a key it does not own.
typedef struct {
    uint32_t index;
    uint64_t generation;
} crypto_handle_t;

// A kernel key slot (opaque to callers; owned by the vault).
typedef struct {
    uint8_t  used;
    uint8_t  type;                  // CRYPTO_KEY_HMAC or CRYPTO_KEY_CHACHA
    uint8_t  key[CRYPTO_KEY_SIZE];  // secret material (zeroed on free)
    cspace_t *owner_cspace;         // CSpace that owns the minted capability
    uint32_t owner_index;           // owning capability slot index
    uint64_t owner_gen;             // owning capability generation
    uint64_t generation;            // slot generation (defense in depth)
} crypto_key_t;

// Read-only telemetry for the Crypto Vault UI. Reports slot occupancy and
// operation counters only: key material is never exposed.
typedef struct {
    uint32_t keys_used;
    uint32_t keys_max;
    uint32_t generate;
    uint32_t mac;
    uint32_t verify;
    uint32_t encrypt;
    uint32_t decrypt;
    uint32_t destroy;
    uint32_t denied;      // capability-gate denials / stale handles
} crypto_vault_stats_t;

void crypto_vault_stats(crypto_vault_stats_t *out);

// Per-slot telemetry: occupancy, key type, slot generation and an opaque owner
// identifier (the owning CSpace address). No key material is exposed.
typedef struct {
    uint32_t used;
    uint32_t type;          // CRYPTO_KEY_HMAC / CRYPTO_KEY_CHACHA / 0
    uint64_t generation;
    uint64_t owner;         // opaque CSpace identifier (0 when free)
} crypto_vault_slot_t;

// Copy up to `max` slots (index 0..CRYPTO_MAX_KEYS-1). Returns the number
// copied.
uint32_t crypto_vault_slots(crypto_vault_slot_t *out, uint32_t max);

// Initialize the vault with the entropy source `rng` (must return 64 bits of
// unpredictable value; the kernel passes random_u64, the host harness a test
// PRNG). Safe to call once at boot.
void crypto_vault_init(uint64_t (*rng)(void));

// Generate a fresh key of `type` into the vault, minting a
// CAP_TYPE_CRYPTO_KEY capability (READ|WRITE|REVOKE) in `cs` that authorizes
// it. On success stores the handle in *out and returns CRYPTO_OK; on invalid
// type, full vault, or CSpace exhaustion returns a negative error and leaves
// the vault unchanged (a slot is never allocated without a capability).
int crypto_vault_generate(cspace_t *cs, uint32_t type, crypto_handle_t *out);

// MAC a message (HMAC-SHA256). Requires CAP_RIGHT_WRITE.
int crypto_vault_mac(cspace_t *cs, const crypto_handle_t *h,
                     const uint8_t *msg, uint32_t msglen,
                     uint8_t out[CRYPTO_MAC_SIZE]);

// Verify a MAC (constant-time). Requires CAP_RIGHT_READ. Returns CRYPTO_OK on
// match, CRYPTO_EINVAL on mismatch, a negative error on gate/bounds failure.
int crypto_vault_verify(cspace_t *cs, const crypto_handle_t *h,
                        const uint8_t *msg, uint32_t msglen,
                        const uint8_t *mac, uint32_t maclen);

// Encrypt (ChaCha20). Requires CAP_RIGHT_WRITE. `in` and `out` may alias
// (in-place). Returns CRYPTO_OK or a negative error.
int crypto_vault_encrypt(cspace_t *cs, const crypto_handle_t *h,
                         const uint8_t nonce[CRYPTO_NONCE_SIZE],
                         const uint8_t *in, uint32_t len, uint8_t *out);

// Decrypt (ChaCha20). Requires CAP_RIGHT_READ. `in` and `out` may alias.
int crypto_vault_decrypt(cspace_t *cs, const crypto_handle_t *h,
                         const uint8_t nonce[CRYPTO_NONCE_SIZE],
                         const uint8_t *in, uint32_t len, uint8_t *out);

// Wipe a key slot and revoke its capability. Requires CAP_RIGHT_REVOKE. The
// key material is zeroed before the capability is revoked, so no revoked key
// material remains in kernel memory.
int crypto_vault_destroy(cspace_t *cs, const crypto_handle_t *h);

// Wipe every key slot owned by `cs` (service teardown / task death). The
// material is zeroed, so a revoked or restarted service's keys never survive
// it. Safe to call on an already-revoked CSpace.
void crypto_vault_purge_cspace(cspace_t *cs);

// Wipe a single slot by index if (and only if) it is owned by `cs` AND the
// capability being revoked is exactly the handle the slot was minted for
// (handle_index/handle_generation). Used when a CAP_TYPE_CRYPTO_KEY capability
// is revoked or deleted by index: a revoke must only wipe a slot the revoking
// task actually owns and whose owner handle matches the revoked capability, so
// a copied or stale capability can never wipe another task's key or a different
// key that reused the slot. No-op if the slot is free, owned by a different
// CSpace, or bound to a different handle.
void crypto_vault_purge_slot(cspace_t *cs, uint32_t slot,
                             uint32_t handle_index, uint64_t handle_generation);

#endif // BRAINIX_CRYPTOVAULT_H
