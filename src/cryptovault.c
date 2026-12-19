// BrainixKernel — cryptovault.c
//
// Crypto Vault: an isolated, capability-controlled cryptographic key store
// and crypto engine. See cryptovault.h for the model.
//
// The vault holds keys in kernel memory. A key is generated from kernel
// entropy and bound to a CAP_TYPE_CRYPTO_KEY capability in the owning task's
// CSpace (object_ptr = key slot index). Every operation is gated on that
// capability: the caller must hold a live capability of the right type, the
// same generation that was minted, and the required right. Revoking the
// capability (SYS_CRYPTO_DESTROY, SYS_CAP_REVOKE, or a whole-CSpace revoke on
// service teardown) wipes the key material, so a revoked or restarted service
// never leaves key material behind.
//
// Locking: g_vault_lock serializes slot access. It is taken only when no
// CSpace lock is held (the gate uses cap_lookup, which takes and releases the
// CSpace lock before the vault lock is taken), and the CSpace lock is never
// taken while it is held, so the lock order is acyclic.

#include "cryptovault.h"
#include "sha256.h"
#include "spinlock.h"

static crypto_key_t g_keys[CRYPTO_MAX_KEYS];
static spinlock_t   g_vault_lock = SPINLOCK_INIT;

// Telemetry counters (relaxed atomics: the UI only needs approximate totals).
static volatile uint32_t g_op_generate;
static volatile uint32_t g_op_mac;
static volatile uint32_t g_op_verify;
static volatile uint32_t g_op_encrypt;
static volatile uint32_t g_op_decrypt;
static volatile uint32_t g_op_destroy;
static volatile uint32_t g_op_denied;

static inline void vault_count(volatile uint32_t *counter) {
    __atomic_add_fetch(counter, 1, __ATOMIC_RELAXED);
}
static inline void vault_denied(void) { vault_count(&g_op_denied); }
static uint64_t (*g_rng)(void);

// ---------------------------------------------------------------------------
// ChaCha20 (RFC 8439, IETF 12-byte nonce / 32-bit counter).
// ---------------------------------------------------------------------------

static uint32_t rotl32(uint32_t x, int n) {
    return (x << n) | (x >> (32 - n));
}

static uint32_t load32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void store32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void chacha_qr(uint32_t *x, int a, int b, int c, int d) {
    x[a] += x[b]; x[d] = rotl32(x[d] ^ x[a], 16);
    x[c] += x[d]; x[b] = rotl32(x[b] ^ x[c], 12);
    x[a] += x[b]; x[d] = rotl32(x[d] ^ x[a], 8);
    x[c] += x[d]; x[b] = rotl32(x[b] ^ x[c], 7);
}

static void chacha_block(const uint8_t key[32], uint32_t counter,
                         const uint8_t nonce[12], uint8_t out[64]) {
    uint32_t x[16], y[16];
    x[0] = 0x61707865u; x[1] = 0x3320646eu;
    x[2] = 0x79622d32u; x[3] = 0x6b206574u;
    for (int i = 0; i < 8; i++) x[4 + i] = load32_le(key + 4 * i);
    x[12] = counter;
    for (int i = 0; i < 3; i++) x[13 + i] = load32_le(nonce + 4 * i);
    for (int i = 0; i < 16; i++) y[i] = x[i];
    for (int i = 0; i < 10; i++) {
        chacha_qr(y, 0, 4, 8, 12);  chacha_qr(y, 1, 5, 9, 13);
        chacha_qr(y, 2, 6, 10, 14); chacha_qr(y, 3, 7, 11, 15);
        chacha_qr(y, 0, 5, 10, 15); chacha_qr(y, 1, 6, 11, 12);
        chacha_qr(y, 2, 7, 8, 13);  chacha_qr(y, 3, 4, 9, 14);
    }
    for (int i = 0; i < 16; i++) {
        y[i] += x[i];
        store32_le(out + 4 * i, y[i]);
    }
    // Wipe the key-loaded state so no key material lingers on the stack.
    for (int i = 0; i < 16; i++) { x[i] = 0; y[i] = 0; }
}

static void chacha20_xor(const uint8_t key[32], const uint8_t nonce[12],
                         const uint8_t *in, uint32_t len, uint8_t *out) {
    uint8_t ks[64];
    uint32_t counter = 0;
    uint32_t off = 0;
    while (off < len) {
        chacha_block(key, counter, nonce, ks);
        uint32_t chunk = len - off;
        if (chunk > 64) chunk = 64;
        for (uint32_t i = 0; i < chunk; i++) out[off + i] = in[off + i] ^ ks[i];
        off += chunk;
        counter++;
    }
    for (int i = 0; i < 64; i++) ks[i] = 0;
}

// ---------------------------------------------------------------------------
// Key slot management.
// ---------------------------------------------------------------------------

static int find_free_slot(void) {
    for (int i = 0; i < CRYPTO_MAX_KEYS; i++) {
        if (!g_keys[i].used) return i;
    }
    return -1;
}

static void wipe_slot_locked(uint32_t slot) {
    if (slot >= CRYPTO_MAX_KEYS) return;
    for (int i = 0; i < CRYPTO_KEY_SIZE; i++) g_keys[slot].key[i] = 0;
    g_keys[slot].used = 0;
    g_keys[slot].type = 0;
    g_keys[slot].owner_cspace = 0;
    g_keys[slot].owner_index = 0;
    g_keys[slot].owner_gen = 0;
    g_keys[slot].generation++;
}

// ---------------------------------------------------------------------------
// Capability gate.
// ---------------------------------------------------------------------------

// Resolve a handle to a live, authorized key slot. Returns CRYPTO_OK and the
// slot index, or a negative error. Does not take the vault lock (only the
// CSpace lock, via cap_lookup); the caller takes the vault lock before using
// the slot and re-verifies the owner there.
static void wipe_slot_locked(uint32_t slot);
static void release_reserved(cspace_t *cs, uint32_t slot);

static int key_slot_from_handle(cspace_t *cs, const crypto_handle_t *h,
                                uint32_t right, uint32_t *slot_out) {
    if (!cs || !h || !slot_out) return CRYPTO_EINVAL;
    if (h->index >= CSPACE_SIZE) { vault_denied(); return CRYPTO_EINVAL; }
    cap_t c;
    if (cap_lookup(cs, h->index, &c) != 0) { vault_denied(); return CRYPTO_ENOENT; }
    if (c.generation != h->generation) { vault_denied(); return CRYPTO_ENOENT; }
    if (c.type != CAP_TYPE_CRYPTO_KEY) { vault_denied(); return CRYPTO_EPERM; }
    if ((c.rights & right) != right) { vault_denied(); return CRYPTO_EPERM; }
    uint32_t slot = (uint32_t)c.object_ptr;
    if (slot >= CRYPTO_MAX_KEYS) { vault_denied(); return CRYPTO_EINVAL; }
    *slot_out = slot;
    return CRYPTO_OK;
}

// Verify (under the vault lock) that `slot` is still owned by the handle's
// capability in `cs` (index + generation). Guards against a concurrent
// revoke-and-reuse racing this operation and against a foreign capability
// (e.g. a forked copy) referencing a slot it does not own.
static int slot_owned_locked(cspace_t *cs, const crypto_handle_t *h,
                             uint32_t slot) {
    if (!cs || slot >= CRYPTO_MAX_KEYS) return 0;
    return g_keys[slot].used &&
           g_keys[slot].owner_cspace == cs &&
           g_keys[slot].owner_index == h->index &&
           g_keys[slot].owner_gen == h->generation;
}

// ---------------------------------------------------------------------------
// Public API.
// ---------------------------------------------------------------------------

uint32_t crypto_vault_slots(crypto_vault_slot_t *out, uint32_t max) {
    if (!out) return 0;
    uint32_t n = 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_vault_lock);
    for (uint32_t i = 0; i < CRYPTO_MAX_KEYS && n < max; i++) {
        out[n].used = g_keys[i].used ? 1u : 0u;
        out[n].type = g_keys[i].used ? g_keys[i].type : 0u;
        out[n].generation = g_keys[i].generation;
        out[n].owner = g_keys[i].used
            ? (uint64_t)(uintptr_t)g_keys[i].owner_cspace : 0;
        n++;
    }
    spinlock_unlock_irqrestore(&g_vault_lock, st);
    return n;
}

void crypto_vault_stats(crypto_vault_stats_t *out) {
    if (!out) return;
    uint32_t used = 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_vault_lock);
    for (int i = 0; i < CRYPTO_MAX_KEYS; i++)
        if (g_keys[i].used) used++;
    spinlock_unlock_irqrestore(&g_vault_lock, st);
    out->keys_used = used;
    out->keys_max = CRYPTO_MAX_KEYS;
    out->generate = __atomic_load_n(&g_op_generate, __ATOMIC_RELAXED);
    out->mac = __atomic_load_n(&g_op_mac, __ATOMIC_RELAXED);
    out->verify = __atomic_load_n(&g_op_verify, __ATOMIC_RELAXED);
    out->encrypt = __atomic_load_n(&g_op_encrypt, __ATOMIC_RELAXED);
    out->decrypt = __atomic_load_n(&g_op_decrypt, __ATOMIC_RELAXED);
    out->destroy = __atomic_load_n(&g_op_destroy, __ATOMIC_RELAXED);
    out->denied = __atomic_load_n(&g_op_denied, __ATOMIC_RELAXED);
}

void crypto_vault_init(uint64_t (*rng)(void)) {
    g_rng = rng;
    for (int i = 0; i < CRYPTO_MAX_KEYS; i++) {
        g_keys[i].used = 0;
        g_keys[i].type = 0;
        for (int k = 0; k < CRYPTO_KEY_SIZE; k++) g_keys[i].key[k] = 0;
        g_keys[i].owner_cspace = 0;
        g_keys[i].owner_index = 0;
        g_keys[i].owner_gen = 0;
        g_keys[i].generation = 0;
    }
}

int crypto_vault_generate(cspace_t *cs, uint32_t type, crypto_handle_t *out) {
    if (!cs || !out) return CRYPTO_EINVAL;
    if (type != CRYPTO_KEY_HMAC && type != CRYPTO_KEY_CHACHA)
        return CRYPTO_EINVAL;

    // Reserve a slot atomically (mark it used, bind the owner CSpace) before
    // minting the capability, so two concurrent generates cannot pick the same
    // slot and a concurrent purge of another CSpace cannot touch it. If the
    // capability mint fails, release the reservation.
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_vault_lock);
    int slot = find_free_slot();
    if (slot < 0) {
        spinlock_unlock_irqrestore(&g_vault_lock, st);
        return CRYPTO_EBUSY;
    }
    g_keys[slot].used = 1;
    g_keys[slot].type = (uint8_t)type;
    g_keys[slot].owner_cspace = cs;
    g_keys[slot].generation++;
    spinlock_unlock_irqrestore(&g_vault_lock, st);

    // Mint the capability before committing the key material, so a CSpace-full
    // failure leaves the vault unchanged (the reservation is released).
    uint32_t cap_idx;
    uint32_t rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_REVOKE;
    if (cspace_insert_ranged(cs, CAP_TYPE_CRYPTO_KEY, (uint64_t)slot, 0,
                             rights, &cap_idx) != 0) {
        release_reserved(cs, (uint32_t)slot);
        return CRYPTO_EBUSY;   // CSpace full / invalid
    }

    cap_t c;
    if (cap_lookup(cs, cap_idx, &c) != 0) {
        cap_revoke(cs, cap_idx, 0);
        release_reserved(cs, (uint32_t)slot);
        return CRYPTO_EBUSY;
    }

    // Commit the slot now that a capability owns it: bind the owner handle and
    // derive the key material from entropy. The slot must still be reserved by
    // this CSpace — a concurrent whole-CSpace purge (task death / service
    // teardown) may have wiped it while the capability was being minted. In
    // that case abort cleanly (revoke the just-minted capability) rather than
    // leaving key material in a dead slot behind a live capability.
    spinlock_irq_state_t st2 = spinlock_lock_irqsave(&g_vault_lock);
    if (!g_keys[slot].used || g_keys[slot].owner_cspace != cs) {
        spinlock_unlock_irqrestore(&g_vault_lock, st2);
        cap_revoke(cs, cap_idx, 0);
        return CRYPTO_EBUSY;
    }
    g_keys[slot].owner_index = cap_idx;
    g_keys[slot].owner_gen = c.generation;
    // Derive 32 bytes of key material from the entropy seed (SplitMix64).
    uint64_t s = g_rng ? g_rng() : 0;
    for (int i = 0; i < 4; i++) {
        s += 0x9E3779B97F4A7C15ULL;
        uint64_t z = s;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z = z ^ (z >> 31);
        g_keys[slot].key[8 * i + 0] = (uint8_t)z;
        g_keys[slot].key[8 * i + 1] = (uint8_t)(z >> 8);
        g_keys[slot].key[8 * i + 2] = (uint8_t)(z >> 16);
        g_keys[slot].key[8 * i + 3] = (uint8_t)(z >> 24);
        g_keys[slot].key[8 * i + 4] = (uint8_t)(z >> 32);
        g_keys[slot].key[8 * i + 5] = (uint8_t)(z >> 40);
        g_keys[slot].key[8 * i + 6] = (uint8_t)(z >> 48);
        g_keys[slot].key[8 * i + 7] = (uint8_t)(z >> 56);
    }
    spinlock_unlock_irqrestore(&g_vault_lock, st2);

    out->index = cap_idx;
    out->generation = c.generation;
    vault_count(&g_op_generate);
    return CRYPTO_OK;
}

int crypto_vault_mac(cspace_t *cs, const crypto_handle_t *h,
                     const uint8_t *msg, uint32_t msglen,
                     uint8_t out[CRYPTO_MAC_SIZE]) {
    if (!h || !msg || !out) return CRYPTO_EINVAL;
    if (msglen > CRYPTO_MAX_DATA) return CRYPTO_EBIG;
    uint32_t slot;
    int rc = key_slot_from_handle(cs, h, CAP_RIGHT_WRITE, &slot);
    if (rc != CRYPTO_OK) return rc;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_vault_lock);
    if (!slot_owned_locked(cs, h, slot)) {
        spinlock_unlock_irqrestore(&g_vault_lock, st);
        return CRYPTO_ENOENT;
    }
    hmac_sha256(g_keys[slot].key, CRYPTO_KEY_SIZE, msg, msglen, out);
    spinlock_unlock_irqrestore(&g_vault_lock, st);
    vault_count(&g_op_mac);
    return CRYPTO_OK;
}

// Constant-time equality: 1 if a and b (len bytes) are equal.
static int ct_equal(const uint8_t *a, const uint8_t *b, uint32_t len) {
    uint8_t d = 0;
    for (uint32_t i = 0; i < len; i++) d |= (uint8_t)(a[i] ^ b[i]);
    return d == 0;
}

int crypto_vault_verify(cspace_t *cs, const crypto_handle_t *h,
                        const uint8_t *msg, uint32_t msglen,
                        const uint8_t *mac, uint32_t maclen) {
    if (!h || !msg || !mac) return CRYPTO_EINVAL;
    if (msglen > CRYPTO_MAX_DATA) return CRYPTO_EBIG;
    if (maclen != CRYPTO_MAC_SIZE) return CRYPTO_EINVAL;
    uint32_t slot;
    int rc = key_slot_from_handle(cs, h, CAP_RIGHT_READ, &slot);
    if (rc != CRYPTO_OK) return rc;

    uint8_t expect[CRYPTO_MAC_SIZE];
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_vault_lock);
    if (!slot_owned_locked(cs, h, slot)) {
        spinlock_unlock_irqrestore(&g_vault_lock, st);
        return CRYPTO_ENOENT;
    }
    hmac_sha256(g_keys[slot].key, CRYPTO_KEY_SIZE, msg, msglen, expect);
    spinlock_unlock_irqrestore(&g_vault_lock, st);

    int ok = ct_equal(expect, mac, CRYPTO_MAC_SIZE);
    for (int i = 0; i < CRYPTO_MAC_SIZE; i++) expect[i] = 0;
    if (!ok) { vault_denied(); return CRYPTO_EINVAL; }
    vault_count(&g_op_verify);
    return CRYPTO_OK;
}

static int chacha_op(cspace_t *cs, const crypto_handle_t *h,
                     const uint8_t nonce[CRYPTO_NONCE_SIZE],
                     const uint8_t *in, uint32_t len, uint8_t *out,
                     uint32_t right) {
    if (!h || !nonce || !in || !out) return CRYPTO_EINVAL;
    if (len > CRYPTO_MAX_DATA) return CRYPTO_EBIG;
    uint32_t slot;
    int rc = key_slot_from_handle(cs, h, right, &slot);
    if (rc != CRYPTO_OK) return rc;

    uint8_t key[CRYPTO_KEY_SIZE];
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_vault_lock);
    if (!slot_owned_locked(cs, h, slot)) {
        spinlock_unlock_irqrestore(&g_vault_lock, st);
        return CRYPTO_ENOENT;
    }
    for (int i = 0; i < CRYPTO_KEY_SIZE; i++) key[i] = g_keys[slot].key[i];
    spinlock_unlock_irqrestore(&g_vault_lock, st);

    chacha20_xor(key, nonce, in, len, out);
    for (int i = 0; i < CRYPTO_KEY_SIZE; i++) key[i] = 0;
    if (right == CAP_RIGHT_WRITE) vault_count(&g_op_encrypt);
    else vault_count(&g_op_decrypt);
    return CRYPTO_OK;
}

int crypto_vault_encrypt(cspace_t *cs, const crypto_handle_t *h,
                         const uint8_t nonce[CRYPTO_NONCE_SIZE],
                         const uint8_t *in, uint32_t len, uint8_t *out) {
    return chacha_op(cs, h, nonce, in, len, out, CAP_RIGHT_WRITE);
}

int crypto_vault_decrypt(cspace_t *cs, const crypto_handle_t *h,
                         const uint8_t nonce[CRYPTO_NONCE_SIZE],
                         const uint8_t *in, uint32_t len, uint8_t *out) {
    return chacha_op(cs, h, nonce, in, len, out, CAP_RIGHT_READ);
}

int crypto_vault_destroy(cspace_t *cs, const crypto_handle_t *h) {
    if (!cs || !h) return CRYPTO_EINVAL;
    uint32_t slot;
    int rc = key_slot_from_handle(cs, h, CAP_RIGHT_REVOKE, &slot);
    if (rc != CRYPTO_OK) return rc;

    // Wipe the material first (under the vault lock), then revoke the
    // capability. No key material survives a destroy. If the caller does not
    // actually own this slot (e.g. a forked copy of the capability), do not
    // touch it or the capability: the caller never owned the key.
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_vault_lock);
    int owned = slot_owned_locked(cs, h, slot);
    if (owned) wipe_slot_locked(slot);
    spinlock_unlock_irqrestore(&g_vault_lock, st);

    if (!owned) { vault_denied(); return CRYPTO_ENOENT; }
    cap_revoke(cs, h->index, 0);
    vault_count(&g_op_destroy);
    return CRYPTO_OK;
}

void crypto_vault_purge_cspace(cspace_t *cs) {
    if (!cs) return;
    // Wipe every slot owned by `cs`. The slot records its owning CSpace at
    // generate time, so a whole-CSpace revoke (service teardown / task death)
    // only ever wipes that task's own keys — never another task's, even if
    // that task holds a copied capability. No CSpace lock is taken here (the
    // owner is compared under g_vault_lock alone), so the lock order with the
    // CSpace lock remains acyclic.
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_vault_lock);
    for (int i = 0; i < CRYPTO_MAX_KEYS; i++) {
        if (g_keys[i].used && g_keys[i].owner_cspace == cs)
            wipe_slot_locked((uint32_t)i);
    }
    spinlock_unlock_irqrestore(&g_vault_lock, st);
}

// Release an un-committed slot reservation made by crypto_vault_generate when
// capability minting failed. The reservation has owner_cspace bound but not yet
// owner_index/owner_gen, so it is released on the owner CSpace alone.
static void release_reserved(cspace_t *cs, uint32_t slot) {
    if (!cs || slot >= CRYPTO_MAX_KEYS) return;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_vault_lock);
    if (g_keys[slot].used && g_keys[slot].owner_cspace == cs)
        wipe_slot_locked(slot);
    spinlock_unlock_irqrestore(&g_vault_lock, st);
}

void crypto_vault_purge_slot(cspace_t *cs, uint32_t slot,
                             uint32_t handle_index, uint64_t handle_generation) {
    if (!cs || slot >= CRYPTO_MAX_KEYS) return;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_vault_lock);
    // Only wipe if this task actually owns the slot AND the capability being
    // revoked is exactly the one the slot was minted for. A copied (forked)
    // capability carries the same index/generation but a different owner
    // CSpace; a stale capability (its slot freed and reused by a new key)
    // no longer matches the slot's owner handle. Revoking such a capability
    // must never wipe a different, live key that reused the slot.
    if (g_keys[slot].used &&
        g_keys[slot].owner_cspace == cs &&
        g_keys[slot].owner_index == handle_index &&
        g_keys[slot].owner_gen == handle_generation)
        wipe_slot_locked(slot);
    spinlock_unlock_irqrestore(&g_vault_lock, st);
}
