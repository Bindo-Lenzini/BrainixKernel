// tests/cryptovault_test.c
//
// Host harness for the Crypto Vault (src/cryptovault.c): an isolated,
// capability-controlled key store and crypto engine. Keys are generated from an
// injected RNG and bound to a CAP_TYPE_CRYPTO_KEY capability in the owning
// task's CSpace; every operation is gated on that capability (live slot,
// matching generation, required right, matching owner CSpace).
//
// Two modes:
//
//   - STANDALONE (run by `make crypto-vault-stress`): deterministic regressions
//     for ChaCha20 (RFC 8439 vector), HMAC-SHA256 (RFC 4231 vector), MAC/verify
//     and encrypt/decrypt round-trips, right gating (deny without READ / WRITE /
//     REVOKE), stale handles after revoke+reuse, cross-CSpace isolation (a
//     forked copy of the capability cannot use or wipe the original key), the
//     whole-CSpace purge cascade (service death / restart), bounds/overflow
//     rejection, vault-full behaviour, and a multi-threaded concurrent stress.
//     Built with -fsanitize=address,undefined.
//
//   - default (libFuzzer, run by `make crypto-vault-fuzz`): a state machine
//     that generates/destroys/revokes keys across two CSpaces and compares every
//     vault output against an independent reference model (own ChaCha20 and
//     HMAC-SHA256, own key-derivation mirror) at every step. Built with
//     -fsanitize=fuzzer,address,undefined.
//
// The reference key derivation mirrors the vault's SplitMix64 exactly, and the
// test RNG is shared with the vault (injected via crypto_vault_init), so a
// generated key in the reference model is bit-identical to the vault's key.

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <pthread.h>

#include "cap.h"
#include "cryptovault.h"

// ---------------------------------------------------------------------------
// Test RNG (shared with the vault). Thread-local so concurrent workers keep
// independent, deterministic sequences.
// ---------------------------------------------------------------------------

static _Thread_local uint64_t tl_rng_state = 0x1234567890ABCDEFULL;

static uint64_t test_rng(void) {
    tl_rng_state = tl_rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return tl_rng_state;
}

static uint64_t test_rng_current(void) { return tl_rng_state; }

static void test_rng_seed(uint64_t s) { tl_rng_state = s; }

// ---------------------------------------------------------------------------
// Independent reference primitives (no dependency on src/sha256.c).
// ---------------------------------------------------------------------------

static uint32_t ref_rotr32(uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
}

static void ref_sha256_compress(uint32_t st[8], const uint8_t block[64]) {
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
        0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
        0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
        0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
        0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
        0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
        0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)block[4 * i] << 24 | (uint32_t)block[4 * i + 1] << 16 |
               (uint32_t)block[4 * i + 2] << 8 | (uint32_t)block[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ref_rotr32(w[i - 15], 7) ^ ref_rotr32(w[i - 15], 18) ^
                      (w[i - 15] >> 3);
        uint32_t s1 = ref_rotr32(w[i - 2], 17) ^ ref_rotr32(w[i - 2], 19) ^
                      (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    uint32_t e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ref_rotr32(e, 6) ^ ref_rotr32(e, 11) ^ ref_rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + K[i] + w[i];
        uint32_t S0 = ref_rotr32(a, 2) ^ ref_rotr32(a, 13) ^ ref_rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

static void ref_sha256(const uint8_t *data, uint32_t len, uint8_t out[32]) {
    uint32_t st[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    uint8_t block[64];
    uint64_t bitlen = (uint64_t)len * 8;
    uint32_t off = 0;
    while (len - off >= 64) {
        ref_sha256_compress(st, data + off);
        off += 64;
    }
    uint32_t rem = len - off;
    memset(block, 0, 64);
    memcpy(block, data + off, rem);
    block[rem] = 0x80;
    if (rem >= 56) {
        ref_sha256_compress(st, block);
        memset(block, 0, 64);
    }
    for (int i = 0; i < 8; i++)
        block[63 - i] = (uint8_t)(bitlen >> (8 * i));
    ref_sha256_compress(st, block);
    for (int i = 0; i < 8; i++) {
        out[4 * i]     = (uint8_t)(st[i] >> 24);
        out[4 * i + 1] = (uint8_t)(st[i] >> 16);
        out[4 * i + 2] = (uint8_t)(st[i] >> 8);
        out[4 * i + 3] = (uint8_t)st[i];
    }
}

static void ref_hmac_sha256(const uint8_t *key, uint32_t keylen,
                            const uint8_t *data, uint32_t datalen,
                            uint8_t out[32]) {
    uint8_t k[64];
    if (keylen > 64) {
        ref_sha256(key, keylen, k);
        memset(k + 32, 0, 32);
    } else {
        memset(k, 0, 64);
        memcpy(k, key, keylen);
    }
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; i++) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5c; }
    // SHA256(ipad || data), computed block by block.
    uint32_t st[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    uint8_t block[64];
    ref_sha256_compress(st, ipad);
    uint32_t off = 0;
    while (datalen - off >= 64) {
        ref_sha256_compress(st, data + off);
        off += 64;
    }
    uint32_t rem = datalen - off;
    memset(block, 0, 64);
    memcpy(block, data + off, rem);
    block[rem] = 0x80;
    if (rem >= 56) {
        ref_sha256_compress(st, block);
        memset(block, 0, 64);
    }
    uint64_t bitlen = 512 + (uint64_t)datalen * 8;
    for (int i = 0; i < 8; i++) block[63 - i] = (uint8_t)(bitlen >> (8 * i));
    ref_sha256_compress(st, block);
    uint8_t inner2[32];
    for (int i = 0; i < 8; i++) {
        inner2[4 * i]     = (uint8_t)(st[i] >> 24);
        inner2[4 * i + 1] = (uint8_t)(st[i] >> 16);
        inner2[4 * i + 2] = (uint8_t)(st[i] >> 8);
        inner2[4 * i + 3] = (uint8_t)st[i];
    }
    uint32_t st2[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    ref_sha256_compress(st2, opad);
    memcpy(block, inner2, 32);
    block[32] = 0x80;
    memset(block + 33, 0, 64 - 33);
    uint64_t bitlen2 = 512 + 256;
    for (int i = 0; i < 8; i++) block[63 - i] = (uint8_t)(bitlen2 >> (8 * i));
    ref_sha256_compress(st2, block);
    for (int i = 0; i < 8; i++) {
        out[4 * i]     = (uint8_t)(st2[i] >> 24);
        out[4 * i + 1] = (uint8_t)(st2[i] >> 16);
        out[4 * i + 2] = (uint8_t)(st2[i] >> 8);
        out[4 * i + 3] = (uint8_t)st2[i];
    }
}

static uint32_t ref_rotl32(uint32_t x, int n) {
    return (x << n) | (x >> (32 - n));
}

static uint32_t ref_load32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void ref_store32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void ref_chacha20_xor(const uint8_t key[32], const uint8_t nonce[12],
                             uint32_t counter, const uint8_t *in, uint32_t len,
                             uint8_t *out) {
    uint8_t ks[64];
    uint32_t off = 0;
    while (off < len) {
        uint32_t x[16], y[16];
        x[0] = 0x61707865u; x[1] = 0x3320646eu;
        x[2] = 0x79622d32u; x[3] = 0x6b206574u;
        for (int i = 0; i < 8; i++) x[4 + i] = ref_load32_le(key + 4 * i);
        x[12] = counter;
        for (int i = 0; i < 3; i++) x[13 + i] = ref_load32_le(nonce + 4 * i);
        for (int i = 0; i < 16; i++) y[i] = x[i];
        for (int i = 0; i < 10; i++) {
            // column + diagonal rounds
            #define QR(a,b,c,d) do { \
                y[a]+=y[b]; y[d]=ref_rotl32(y[d]^y[a],16); \
                y[c]+=y[d]; y[b]=ref_rotl32(y[b]^y[c],12); \
                y[a]+=y[b]; y[d]=ref_rotl32(y[d]^y[a],8); \
                y[c]+=y[d]; y[b]=ref_rotl32(y[b]^y[c],7); } while (0)
            QR(0,4,8,12); QR(1,5,9,13); QR(2,6,10,14); QR(3,7,11,15);
            QR(0,5,10,15); QR(1,6,11,12); QR(2,7,8,13); QR(3,4,9,14);
            #undef QR
        }
        for (int i = 0; i < 16; i++) ref_store32_le(ks + 4 * i, y[i] + x[i]);
        uint32_t chunk = len - off;
        if (chunk > 64) chunk = 64;
        for (uint32_t i = 0; i < chunk; i++) out[off + i] = in[off + i] ^ ks[i];
        off += chunk;
        counter++;
    }
}

// ---------------------------------------------------------------------------
// Reference key model: mirrors the vault's SplitMix64 key derivation.
// ---------------------------------------------------------------------------

// The vault derives: s0 = rng(); for i in 0..3: s += C; z = mix(s); ...  The
// mix is applied to the running `s` (which accumulates), so reproduce exactly:
static void ref_derive_key_vault(uint64_t s, uint8_t key[32]) {
    for (int i = 0; i < 4; i++) {
        s += 0x9E3779B97F4A7C15ULL;
        uint64_t z = s;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z = z ^ (z >> 31);
        key[8 * i + 0] = (uint8_t)z;
        key[8 * i + 1] = (uint8_t)(z >> 8);
        key[8 * i + 2] = (uint8_t)(z >> 16);
        key[8 * i + 3] = (uint8_t)(z >> 24);
        key[8 * i + 4] = (uint8_t)(z >> 32);
        key[8 * i + 5] = (uint8_t)(z >> 40);
        key[8 * i + 6] = (uint8_t)(z >> 48);
        key[8 * i + 7] = (uint8_t)(z >> 56);
    }
}

// ---------------------------------------------------------------------------
// STANDALONE deterministic regressions
// ---------------------------------------------------------------------------
#ifdef STANDALONE
static int g_failures = 0;

static void check(int cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        g_failures++;
    } else {
        printf("PASS: %s\n", msg);
    }
}

static void test_ref_vectors(void) {
    // RFC 4231 test case 1: HMAC-SHA256.
    uint8_t key[20];
    for (int i = 0; i < 20; i++) key[i] = 0x0b;
    const uint8_t data[] = "Hi There";
    uint8_t mac[32];
    ref_hmac_sha256(key, 20, data, 8, mac);
    static const uint8_t exp[] = {
        0xb0,0x34,0x4c,0x61,0xd8,0xdb,0x38,0x53,0x5c,0xa8,0xaf,0xce,0xaf,0x0b,0xf1,
        0x2b,0x88,0x1d,0xc2,0x00,0xc9,0x83,0x3d,0xa7,0x26,0xe9,0x37,0x6c,0x2e,
        0x32,0xcf,0xf7 };
    check(memcmp(mac, exp, 32) == 0, "RFC 4231 HMAC-SHA256 vector");
    // RFC 8439 ChaCha20 test block (counter=1).
    uint8_t ckey[32], cnonce[12];
    for (int i = 0; i < 32; i++) ckey[i] = (uint8_t)i;
    cnonce[0]=0; cnonce[1]=0; cnonce[2]=0; cnonce[3]=9;
    cnonce[4]=0; cnonce[5]=0; cnonce[6]=0; cnonce[7]=0x4a;
    cnonce[8]=0; cnonce[9]=0; cnonce[10]=0; cnonce[11]=0;
    uint8_t zero[64] = {0}, ks[64];
    ref_chacha20_xor(ckey, cnonce, 1, zero, 64, ks);
    static const uint8_t exp_ks[] = {
        0x10,0xf1,0xe7,0xe4,0xd1,0x3b,0x59,0x15,0x50,0x0f,0xdd,0x1f,0xa3,0x20,
        0x71,0xc4,0xc7,0xd1,0xf4,0xc7,0x33,0xc0,0x68,0x03,0x04,0x22,0xaa,0x9a,
        0xc3,0xd4,0x6c,0x4e,0xd2,0x82,0x64,0x46,0x07,0x9f,0xaa,0x09,0x14,0xc2,
        0xd7,0x05,0xd9,0x8b,0x02,0xa2,0xb5,0x12,0x9c,0xd1,0xde,0x16,0x4e,0xb9,
        0xcb,0xd0,0x83,0xe8,0xa2,0x50,0x3c,0x4e };
    check(memcmp(ks, exp_ks, 64) == 0, "RFC 8439 ChaCha20 block");
}

static void test_roundtrip(void) {
    cspace_t cs;
    cspace_init(&cs);
    crypto_vault_init(test_rng);
    test_rng_seed(0xCAFEBABEULL);

    crypto_handle_t h;
    check(crypto_vault_generate(&cs, CRYPTO_KEY_CHACHA, &h) == CRYPTO_OK,
          "generate ChaCha key");
    uint8_t nonce[CRYPTO_NONCE_SIZE] = {1,2,3,4,5,6,7,8,9,10,11,12};
    uint8_t msg[64], ct[64], pt[64];
    for (int i = 0; i < 64; i++) msg[i] = (uint8_t)(i * 7 + 3);
    check(crypto_vault_encrypt(&cs, &h, nonce, msg, 64, ct) == CRYPTO_OK,
          "encrypt 64 bytes");
    check(crypto_vault_decrypt(&cs, &h, nonce, ct, 64, pt) == CRYPTO_OK,
          "decrypt 64 bytes");
    check(memcmp(pt, msg, 64) == 0, "encrypt/decrypt round-trip");

    // MAC + verify.
    crypto_handle_t h2;
    check(crypto_vault_generate(&cs, CRYPTO_KEY_HMAC, &h2) == CRYPTO_OK,
          "generate HMAC key");
    uint8_t mac[CRYPTO_MAC_SIZE];
    check(crypto_vault_mac(&cs, &h2, msg, 64, mac) == CRYPTO_OK,
          "MAC 64 bytes");
    check(crypto_vault_verify(&cs, &h2, msg, 64, mac, CRYPTO_MAC_SIZE) == CRYPTO_OK,
          "verify matching MAC");
    mac[0] ^= 1;
    check(crypto_vault_verify(&cs, &h2, msg, 64, mac, CRYPTO_MAC_SIZE)
              == CRYPTO_EINVAL,
          "verify rejects tampered MAC");
    cspace_destroy(&cs);
}

static void test_rights_gating(void) {
    cspace_t cs;
    cspace_init(&cs);
    crypto_vault_init(test_rng);
    test_rng_seed(0xBEEFULL);

    crypto_handle_t h;
    check(crypto_vault_generate(&cs, CRYPTO_KEY_HMAC, &h) == CRYPTO_OK,
          "gen key for rights test");
    cap_t c;
    check(cap_lookup(&cs, h.index, &c) == 0 &&
              (c.rights & CAP_RIGHT_READ) && (c.rights & CAP_RIGHT_WRITE) &&
              (c.rights & CAP_RIGHT_REVOKE),
          "minted key carries READ|WRITE|REVOKE");

    // CRYPTO_KEY is a leaf: it cannot be derived (no DERIVE right), so a key
    // is never shared or attenuated through a child capability.
    uint32_t child;
    check(cap_derive(&cs, h.index, CAP_RIGHT_READ, &child) != 0,
          "CRYPTO_KEY capability cannot be derived (leaf)");

    uint8_t nonce[CRYPTO_NONCE_SIZE] = {0};
    uint8_t msg[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    uint8_t mac[CRYPTO_MAC_SIZE], out[16], dec[16];

    // The owner handle (full rights) succeeds for every operation.
    check(crypto_vault_mac(&cs, &h, msg, 16, mac) == CRYPTO_OK,
          "MAC ok with full-rights owner");
    check(crypto_vault_verify(&cs, &h, msg, 16, mac, CRYPTO_MAC_SIZE) == CRYPTO_OK,
          "verify ok with full-rights owner");
    check(crypto_vault_encrypt(&cs, &h, nonce, msg, 16, out) == CRYPTO_OK,
          "encrypt ok with full-rights owner");
    check(crypto_vault_decrypt(&cs, &h, nonce, out, 16, dec) == CRYPTO_OK &&
              memcmp(dec, msg, 16) == 0,
          "decrypt ok with full-rights owner");

    // A READ-only CRYPTO_KEY capability referencing the same slot is NOT the
    // owner. The rights gate rejects the missing WRITE (MAC/encrypt/destroy
    // need WRITE/REVOKE) and the owner gate rejects it for READ ops.
    uint32_t idx_ro;
    check(cspace_insert_ranged(&cs, CAP_TYPE_CRYPTO_KEY, c.object_ptr, 0,
                               CAP_RIGHT_READ, &idx_ro) == 0,
          "insert READ-only CRYPTO_KEY cap");
    crypto_handle_t h_ro = { idx_ro, 0 };
    cap_lookup(&cs, idx_ro, &c);
    h_ro.generation = c.generation;
    check(crypto_vault_mac(&cs, &h_ro, msg, 16, mac) == CRYPTO_EPERM,
          "MAC denied without WRITE (rights gate)");
    check(crypto_vault_encrypt(&cs, &h_ro, nonce, msg, 16, out) == CRYPTO_EPERM,
          "encrypt denied without WRITE (rights gate)");
    check(crypto_vault_destroy(&cs, &h_ro) == CRYPTO_EPERM,
          "destroy denied without REVOKE (rights gate)");
    check(crypto_vault_verify(&cs, &h_ro, msg, 16, mac, CRYPTO_MAC_SIZE)
              == CRYPTO_ENOENT,
          "READ-only foreign cap rejected by owner gate");

    // A capability of the wrong type at a live index is rejected (type gate).
    uint32_t idx_other;
    check(cspace_insert_ranged(&cs, CAP_TYPE_IPC_END, 0x99, 0,
                               CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                               &idx_other) == 0,
          "insert non-CRYPTO_KEY cap");
    cap_lookup(&cs, idx_other, &c);
    crypto_handle_t h_wrong = { idx_other, c.generation };
    check(crypto_vault_mac(&cs, &h_wrong, msg, 16, mac) == CRYPTO_EPERM,
          "wrong capability type rejected (type gate)");

    cspace_destroy(&cs);
}

static void test_stale_after_reuse(void) {
    cspace_t cs;
    cspace_init(&cs);
    crypto_vault_init(test_rng);
    test_rng_seed(0xDEADBEEFULL);

    crypto_handle_t h1, h2;
    check(crypto_vault_generate(&cs, CRYPTO_KEY_CHACHA, &h1) == CRYPTO_OK,
          "gen key 1");
    check(crypto_vault_destroy(&cs, &h1) == CRYPTO_OK, "destroy key 1");
    // Mint a second key; it may reuse the same slot but gets a new generation.
    check(crypto_vault_generate(&cs, CRYPTO_KEY_CHACHA, &h2) == CRYPTO_OK,
          "gen key 2");
    check(h2.index != h1.index || h2.generation != h1.generation,
          "reused slot has new generation");

    uint8_t nonce[12] = {0}, msg[16] = {1}, out[16];
    check(crypto_vault_encrypt(&cs, &h1, nonce, msg, 16, out) == CRYPTO_ENOENT,
          "stale handle rejected after revoke+reuse");
    check(crypto_vault_encrypt(&cs, &h2, nonce, msg, 16, out) == CRYPTO_OK,
          "fresh handle works after reuse");
    cspace_destroy(&cs);
}

static void test_cross_cspace(void) {
    cspace_t csA, csB;
    cspace_init(&csA);
    cspace_init(&csB);
    crypto_vault_init(test_rng);
    test_rng_seed(0xABCDEF01ULL);

    crypto_handle_t h;
    check(crypto_vault_generate(&csA, CRYPTO_KEY_HMAC, &h) == CRYPTO_OK,
          "gen key in A");
    // Fork-copy: csB gets an independent copy of csA's capability (same index,
    // generation, object slot). This is exactly what cspace_copy does on fork.
    check(cspace_copy(&csB, &csA) == 0, "fork-copy CSpace A into B");

    uint8_t msg[8] = {1,2,3,4,5,6,7,8}, mac[CRYPTO_MAC_SIZE];
    // The copy in B references A's key slot; the owner gate must reject it.
    check(crypto_vault_mac(&csB, &h, msg, 8, mac) == CRYPTO_ENOENT,
          "forked copy cannot MAC (owner CSpace mismatch)");
    // B cannot destroy A's key.
    check(crypto_vault_destroy(&csB, &h) == CRYPTO_ENOENT,
          "forked copy cannot destroy A's key");
    // A still owns and can use its key.
    check(crypto_vault_mac(&csA, &h, msg, 8, mac) == CRYPTO_OK,
          "original owner still uses key");
    // B revoking its copied capability must NOT wipe A's key slot.
    cap_t c;
    cap_lookup(&csB, h.index, &c);
    check(cap_revoke(&csB, h.index, 0) == 0, "B revokes its copy");
    crypto_vault_purge_slot(&csB, (uint32_t)c.object_ptr, h.index, c.generation);
    check(crypto_vault_mac(&csA, &h, msg, 8, mac) == CRYPTO_OK,
          "A's key survives B revoking its copy");
    cspace_destroy(&csA);
    cspace_destroy(&csB);
}

// A stale forked capability must never destroy a *different* live key that
// reused its slot: parent revokes its key (slot freed), child generates a new
// key (reuses the slot), then the child revokes its now-stale fork copy. The
// slot's owner handle has changed, so the revoke must be a no-op on the vault.
static void test_stale_fork_revoke(void) {
    cspace_t csA, csB;
    cspace_init(&csA);
    cspace_init(&csB);
    crypto_vault_init(test_rng);
    test_rng_seed(0x5EEDFACEULL);

    // 1. A generates a key (slot 0).
    crypto_handle_t h;
    check(crypto_vault_generate(&csA, CRYPTO_KEY_HMAC, &h) == CRYPTO_OK,
          "stale: A gen key");
    // 2. Fork-copy: B gets an independent copy at the same index/generation.
    check(cspace_copy(&csB, &csA) == 0, "stale: fork-copy A into B");
    // 3. A revokes its own capability -> slot 0 freed.
    cap_t ca;
    cap_lookup(&csA, h.index, &ca);
    check(cap_revoke(&csA, h.index, 0) == 0, "stale: A revokes its key");
    crypto_vault_purge_slot(&csA, (uint32_t)ca.object_ptr,
                            h.index, ca.generation);
    // 4. B generates a NEW key. It reuses the now-free slot 0, but B's stale
    //    fork copy still occupies h.index, so the new cap lands elsewhere.
    crypto_handle_t hB;
    check(crypto_vault_generate(&csB, CRYPTO_KEY_HMAC, &hB) == CRYPTO_OK,
          "stale: B gen new key");
    check(hB.index != h.index, "stale: B new handle at a different index");
    // 5. B revokes its stale fork copy (slot 0, old handle). This must NOT
    //    wipe B's live key that reused the slot.
    cap_t cb;
    cap_lookup(&csB, h.index, &cb);
    check(cap_revoke(&csB, h.index, 0) == 0, "stale: B revokes stale copy");
    crypto_vault_purge_slot(&csB, (uint32_t)cb.object_ptr,
                            h.index, cb.generation);
    uint8_t msg[8] = {9,8,7,6,5,4,3,2}, mac[CRYPTO_MAC_SIZE];
    check(crypto_vault_mac(&csB, &hB, msg, 8, mac) == CRYPTO_OK,
          "stale: B's new key survives revoking its stale copy");
    cspace_destroy(&csA);
    cspace_destroy(&csB);
}

static void test_purge_cspace(void) {
    cspace_t csA, csB;
    cspace_init(&csA);
    cspace_init(&csB);
    crypto_vault_init(test_rng);
    test_rng_seed(0xFEEDFACEULL);

    crypto_handle_t ha, hb;
    check(crypto_vault_generate(&csA, CRYPTO_KEY_CHACHA, &ha) == CRYPTO_OK,
          "gen key in A (purge)");
    check(crypto_vault_generate(&csB, CRYPTO_KEY_CHACHA, &hb) == CRYPTO_OK,
          "gen key in B (purge)");

    uint8_t nonce[12] = {0}, msg[8] = {9}, out[8];
    // Simulate B's service dying: revoke its whole CSpace, then purge.
    cap_revoke_all(&csB);
    crypto_vault_purge_cspace(&csB);
    check(crypto_vault_encrypt(&csB, &hb, nonce, msg, 8, out) == CRYPTO_ENOENT,
          "B's key gone after B purge");
    check(crypto_vault_encrypt(&csA, &ha, nonce, msg, 8, out) == CRYPTO_OK,
          "A's key survives B purge");
    // A dies too: its key must be wiped.
    cap_revoke_all(&csA);
    crypto_vault_purge_cspace(&csA);
    check(crypto_vault_encrypt(&csA, &ha, nonce, msg, 8, out) == CRYPTO_ENOENT,
          "A's key gone after A purge");
    cspace_destroy(&csA);
    cspace_destroy(&csB);
}

static void test_bounds(void) {
    cspace_t cs;
    cspace_init(&cs);
    crypto_vault_init(test_rng);
    test_rng_seed(0x1234567ULL);

    crypto_handle_t h;
    check(crypto_vault_generate(&cs, CRYPTO_KEY_HMAC, &h) == CRYPTO_OK,
          "gen key (bounds)");
    uint8_t big[CRYPTO_MAX_DATA + 1], out[CRYPTO_MAX_DATA];
    uint8_t mac[CRYPTO_MAC_SIZE];
    memset(big, 0, sizeof(big));
    check(crypto_vault_mac(&cs, &h, big, CRYPTO_MAX_DATA + 1, mac)
              == CRYPTO_EBIG,
          "MAC len over CRYPTO_MAX_DATA rejected");
    check(crypto_vault_verify(&cs, &h, big, CRYPTO_MAX_DATA, mac,
                              CRYPTO_MAC_SIZE - 1) == CRYPTO_EINVAL,
          "verify wrong maclen rejected");
    check(crypto_vault_verify(&cs, &h, big, CRYPTO_MAX_DATA + 1, mac,
                              CRYPTO_MAC_SIZE) == CRYPTO_EBIG,
          "verify msg len over CRYPTO_MAX_DATA rejected");
    check(crypto_vault_mac(&cs, &h, 0, 0, mac) == CRYPTO_EINVAL,
          "MAC NULL msg rejected");
    check(crypto_vault_encrypt(&cs, &h, 0, big, 1, out) == CRYPTO_EINVAL,
          "encrypt NULL nonce rejected");
    check(crypto_vault_encrypt(&cs, &h, (uint8_t[12]){0}, big,
                              CRYPTO_MAX_DATA + 1, out) == CRYPTO_EBIG,
          "encrypt len over CRYPTO_MAX_DATA rejected");
    crypto_handle_t bad = { CSPACE_SIZE + 5, 0 };
    check(crypto_vault_mac(&cs, &bad, big, 8, mac) == CRYPTO_EINVAL,
          "out-of-range handle index rejected");
    cspace_destroy(&cs);
}

static void test_vault_full(void) {
    cspace_t cs;
    cspace_init(&cs);
    crypto_vault_init(test_rng);
    test_rng_seed(0x7777ULL);

    crypto_handle_t hs[CRYPTO_MAX_KEYS];
    int made = 0;
    for (int i = 0; i < CRYPTO_MAX_KEYS; i++) {
        if (crypto_vault_generate(&cs, CRYPTO_KEY_HMAC, &hs[i]) == CRYPTO_OK)
            made++;
    }
    check(made == CRYPTO_MAX_KEYS, "vault fills to CRYPTO_MAX_KEYS");
    crypto_handle_t extra;
    check(crypto_vault_generate(&cs, CRYPTO_KEY_HMAC, &extra) == CRYPTO_EBUSY,
          "vault full rejected");
    // Freeing one key makes room again.
    check(crypto_vault_destroy(&cs, &hs[0]) == CRYPTO_OK, "free one key");
    check(crypto_vault_generate(&cs, CRYPTO_KEY_HMAC, &extra) == CRYPTO_OK,
          "vault accepts new key after free");
    cspace_destroy(&cs);
}

static void test_ref_crosscheck(void) {
    // Validate the vault against the independent reference model for a series of
    // keys and messages.
    cspace_t cs;
    cspace_init(&cs);
    crypto_vault_init(test_rng);
    test_rng_seed(0xDEADCAFEULL);

    for (int t = 0; t < 8; t++) {
        crypto_handle_t h;
        uint32_t type = (t & 1) ? CRYPTO_KEY_HMAC : CRYPTO_KEY_CHACHA;
        check(crypto_vault_generate(&cs, type, &h) == CRYPTO_OK, "gen (ref)");
        cap_t c;
        cap_lookup(&cs, h.index, &c);
        uint32_t slot = (uint32_t)c.object_ptr;
        // The vault consumed exactly one RNG value at commit; after generate
        // the thread-local state is the seed it used.
        uint8_t refkey[32];
        ref_derive_key_vault(test_rng_current(), refkey);
        (void)slot;

        uint8_t msg[CRYPTO_MAX_DATA];
        for (int i = 0; i < CRYPTO_MAX_DATA; i++)
            msg[i] = (uint8_t)(i * 13 + t * 7);
        uint32_t len = (uint32_t)(8 + (t * 23) % (CRYPTO_MAX_DATA - 8));

        if (type == CRYPTO_KEY_HMAC) {
            uint8_t vmac[CRYPTO_MAC_SIZE], rmac[CRYPTO_MAC_SIZE];
            check(crypto_vault_mac(&cs, &h, msg, len, vmac) == CRYPTO_OK,
                  "vault MAC (ref)");
            ref_hmac_sha256(refkey, 32, msg, len, rmac);
            check(memcmp(vmac, rmac, 32) == 0, "vault MAC == reference HMAC");
            check(crypto_vault_verify(&cs, &h, msg, len, rmac, 32) == CRYPTO_OK,
                  "vault verify accepts reference MAC");
        } else {
            uint8_t nonce[CRYPTO_NONCE_SIZE];
            for (int i = 0; i < CRYPTO_NONCE_SIZE; i++)
                nonce[i] = (uint8_t)(i + t);
            uint8_t vct[CRYPTO_MAX_DATA], rct[CRYPTO_MAX_DATA];
            check(crypto_vault_encrypt(&cs, &h, nonce, msg, len, vct)
                      == CRYPTO_OK, "vault encrypt (ref)");
            ref_chacha20_xor(refkey, nonce, 0, msg, len, rct);
            check(memcmp(vct, rct, len) == 0, "vault encrypt == reference");
            uint8_t dec[CRYPTO_MAX_DATA];
            check(crypto_vault_decrypt(&cs, &h, nonce, vct, len, dec)
                      == CRYPTO_OK, "vault decrypt (ref)");
            check(memcmp(dec, msg, len) == 0, "vault decrypt == original");
        }
    }
    cspace_destroy(&cs);
}

// ---- concurrent stress ---------------------------------------------------

#define CRYPTO_STRESS_THREADS 8
#define CRYPTO_STRESS_ITERS 3000

static void *crypto_worker(void *arg) {
    uintptr_t id = (uintptr_t)arg;
    test_rng_seed(0x9E3779B97F4A7C15ULL * (id + 1));
    cspace_t *cs = (cspace_t *)malloc(sizeof(cspace_t));
    if (!cs) return (void *)1;
    cspace_init(cs);
    uint8_t refkey[32];
    int have_key = 0;
    crypto_handle_t h;
    for (int it = 0; it < CRYPTO_STRESS_ITERS; it++) {
        if (!have_key || (it & 0x3F) == 0) {
            if (have_key) crypto_vault_destroy(cs, &h);
            uint32_t type = (it & 1) ? CRYPTO_KEY_HMAC : CRYPTO_KEY_CHACHA;
            if (crypto_vault_generate(cs, type, &h) != CRYPTO_OK) {
                free(cs);
                return (void *)1;
            }
            ref_derive_key_vault(test_rng_current(), refkey);
            have_key = 1;
        }
        uint8_t msg[32], out[32], refout[32], mac[32], refmac[32];
        for (int i = 0; i < 32; i++) msg[i] = (uint8_t)(it + i);
        uint32_t len = 32;
        if (crypto_vault_mac(cs, &h, msg, len, mac) != CRYPTO_OK) {
            free(cs);
            return (void *)1;
        }
        ref_hmac_sha256(refkey, 32, msg, len, refmac);
        if (memcmp(mac, refmac, 32) != 0) { fprintf(stderr, "MAC mismatch\n"); abort(); }
        if (crypto_vault_verify(cs, &h, msg, len, refmac, 32) != CRYPTO_OK) {
            fprintf(stderr, "verify mismatch\n"); abort();
        }
        uint8_t nonce[12] = { (uint8_t)id, 0,0,0,0,0,0,0,0,0,0,0 };
        if (crypto_vault_encrypt(cs, &h, nonce, msg, len, out) != CRYPTO_OK) {
            free(cs); return (void *)1;
        }
        ref_chacha20_xor(refkey, nonce, 0, msg, len, refout);
        if (memcmp(out, refout, len) != 0) { fprintf(stderr, "encrypt mismatch\n"); abort(); }
    }
    if (have_key) crypto_vault_destroy(cs, &h);
    cspace_destroy(cs);
    free(cs);
    return 0;
}

static void test_concurrent_stress(void) {
    crypto_vault_init(test_rng);
    pthread_t th[CRYPTO_STRESS_THREADS];
    for (uintptr_t i = 0; i < CRYPTO_STRESS_THREADS; i++)
        pthread_create(&th[i], 0, crypto_worker, (void *)i);
    int rc = 0;
    for (int i = 0; i < CRYPTO_STRESS_THREADS; i++) {
        void *r = 0;
        pthread_join(th[i], &r);
        if (r) rc = 1;
    }
    check(rc == 0, "concurrent crypto stress (8 threads x 3000 iters)");
}

int main(void) {
    test_ref_vectors();
    test_roundtrip();
    test_rights_gating();
    test_stale_after_reuse();
    test_cross_cspace();
    test_stale_fork_revoke();
    test_purge_cspace();
    test_bounds();
    test_vault_full();
    test_ref_crosscheck();
    test_concurrent_stress();
    if (g_failures) {
        fprintf(stderr, "CRYPTO_VAULT_TEST: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("CRYPTO_VAULT_TEST_OK\n");
    return 0;
}

#else  // !STANDALONE -> libFuzzer

// Reference model over two CSpaces (A and B) so cross-CSpace isolation is
// exercised. `owner` is 0 (A) or 1 (B).
typedef struct {
    int      used;
    uint8_t  type;
    uint8_t  key[32];
    int      owner;
    uint32_t owner_index;
    uint64_t owner_gen;
} refslot_t;

static cspace_t g_csA, g_csB;
static refslot_t g_ref[CRYPTO_MAX_KEYS];
static int g_inited = 0;

static char g_trace[8192];
static int g_trace_len = 0;
static void trace(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_trace + g_trace_len, sizeof(g_trace) - (size_t)g_trace_len,
                      fmt, ap);
    va_end(ap);
    if (n > 0) g_trace_len += n;
    if (g_trace_len > (int)sizeof(g_trace) - 64)
        g_trace_len = (int)sizeof(g_trace) - 64;
}

static void ensure_init(void) {
    if (g_inited) return;
    crypto_vault_init(test_rng);
    cspace_init(&g_csA);
    cspace_init(&g_csB);
    test_rng_seed(0x0BADF00DULL);
    memset(g_ref, 0, sizeof(g_ref));
    g_trace[0] = '\0';
    g_trace_len = 0;
    g_inited = 1;
}

static cspace_t *ref_cs(int owner) { return owner == 0 ? &g_csA : &g_csB; }

static int ref_find_slot_for(const crypto_handle_t *h, int owner) {
    for (int i = 0; i < CRYPTO_MAX_KEYS; i++) {
        if (g_ref[i].used && g_ref[i].owner == owner &&
            g_ref[i].owner_index == h->index && g_ref[i].owner_gen == h->generation)
            return i;
    }
    return -1;
}

static void ref_do_generate(int owner, uint32_t type) {
    cspace_t *cs = ref_cs(owner);
    crypto_handle_t h;
    if (crypto_vault_generate(cs, type, &h) != CRYPTO_OK) return;
    cap_t c;
    if (cap_lookup(cs, h.index, &c) != 0) return;
    uint32_t slot = (uint32_t)c.object_ptr;
    if (slot >= CRYPTO_MAX_KEYS) return;
    memset(&g_ref[slot], 0, sizeof(g_ref[slot]));
    g_ref[slot].used = 1;
    g_ref[slot].type = (uint8_t)type;
    g_ref[slot].owner = owner;
    g_ref[slot].owner_index = h.index;
    g_ref[slot].owner_gen = h.generation;
    ref_derive_key_vault(test_rng_current(), g_ref[slot].key);
    trace("GEN o%d s%u h(%u,%llu) ", owner, slot, h.index,
          (unsigned long long)h.generation);
}

static void ref_do_destroy(int owner, const crypto_handle_t *h) {
    cspace_t *cs = ref_cs(owner);
    int rc = crypto_vault_destroy(cs, h);
    if (rc == CRYPTO_OK) {
        int s = ref_find_slot_for(h, owner);
        if (s >= 0) memset(&g_ref[s], 0, sizeof(g_ref[s]));
        trace("DEL o%d h(%u,%llu) -> s%d ", owner, h->index,
              (unsigned long long)h->generation, s);
    } else {
        trace("DEL o%d h(%u,%llu) -> rc%d ", owner, h->index,
              (unsigned long long)h->generation, rc);
    }
    // ENOENT (foreign/stale) leaves the reference unchanged.
}

static void ref_do_purge_cspace(int owner) {
    // Mirrors svc_inst_on_exit: cap_revoke_all(cs) first (empties the CSpace),
    // then crypto_vault_purge_cspace(cs). This ordering is what prevents a
    // stale capability from outliving its purged key slot in the kernel.
    cap_revoke_all(ref_cs(owner));
    crypto_vault_purge_cspace(ref_cs(owner));
    for (int i = 0; i < CRYPTO_MAX_KEYS; i++)
        if (g_ref[i].used && g_ref[i].owner == owner)
            memset(&g_ref[i], 0, sizeof(g_ref[i]));
    trace("PURGE o%d ", owner);
}

static void ref_do_cap_revoke(int owner, uint32_t idx) {
    cspace_t *cs = ref_cs(owner);
    cap_t c;
    if (cap_lookup(cs, idx, &c) != 0) return;
    if (cap_revoke(cs, idx, 0) != 0) return;
    if (c.type == CAP_TYPE_CRYPTO_KEY) {
        // Mirrors sys_cap_revoke: purge only if this task owns the slot AND
        // the capability being revoked is exactly the slot's minted handle.
        crypto_vault_purge_slot(cs, (uint32_t)c.object_ptr, idx, c.generation);
        int wiped = 0;
        // Reference: wipe only the slot owned by `owner` with this cap.
        for (int i = 0; i < CRYPTO_MAX_KEYS; i++) {
            if (g_ref[i].used && g_ref[i].owner == owner &&
                g_ref[i].owner_index == idx && g_ref[i].owner_gen == c.generation) {
                memset(&g_ref[i], 0, sizeof(g_ref[i]));
                wiped = 1;
            }
        }
        trace("REV o%d idx%u obj%u gen%llu wipe%d ", owner, idx,
              (uint32_t)c.object_ptr, (unsigned long long)c.generation, wiped);
    }
}

// Cross-check: for a random live handle in `owner`, the vault must agree with
// the reference for MAC and encrypt, and reject stale/foreign handles.
static void ref_check(int owner, const crypto_handle_t *h, const uint8_t *msg,
                      uint32_t len, const uint8_t *nonce) {
    cspace_t *cs = ref_cs(owner);
    int slot = ref_find_slot_for(h, owner);
    int live = slot >= 0;
    trace("CHK o%d h(%u,%llu) live%d ", owner, h->index,
          (unsigned long long)h->generation, live);
    uint8_t mac[CRYPTO_MAC_SIZE], refmac[CRYPTO_MAC_SIZE];
    int vmac = crypto_vault_mac(cs, h, msg, len, mac);
    if (live) {
        ref_hmac_sha256(g_ref[slot].key, 32, msg, len, refmac);
        if (vmac != CRYPTO_OK || memcmp(mac, refmac, 32) != 0) {
            fprintf(stderr, "REF-MISMATCH live owner=%d idx=%u gen=%llu slot=%d vmac=%d\n",
                    owner, h->index, (unsigned long long)h->generation, slot, vmac);
            fprintf(stderr, "  g_ref slots: ");
            for (int i = 0; i < CRYPTO_MAX_KEYS; i++)
                if (g_ref[i].used)
                    fprintf(stderr, "[%d owner=%d idx=%u gen=%llu] ",
                            i, g_ref[i].owner, g_ref[i].owner_index,
                            (unsigned long long)g_ref[i].owner_gen);
            fprintf(stderr, "\n");
            for (int i = 0; i < CSPACE_SIZE; i++) {
                cap_t cc;
                if (cap_lookup(cs, (uint32_t)i, &cc) == 0 &&
                    cc.type == CAP_TYPE_CRYPTO_KEY)
                    fprintf(stderr, "  cs cap[%d] gen=%llu obj=%llu rights=%u\n",
                            i, (unsigned long long)cc.generation,
                            (unsigned long long)cc.object_ptr, cc.rights);
            }
            fprintf(stderr, "  TRACE: %s\n", g_trace);
            abort();
        }
        if (crypto_vault_verify(cs, h, msg, len, refmac, 32) != CRYPTO_OK) abort();
    } else {
        // Stale/foreign handle must be rejected by the gate (ENOENT/EPERM/
        // EINVAL), never silently succeed with a bogus MAC.
        if (vmac == CRYPTO_OK) {
            fprintf(stderr,
                    "REF-MISMATCH stale-but-accepted owner=%d idx=%u gen=%llu\n",
                    owner, h->index, (unsigned long long)h->generation);
            abort();
        }
    }
    uint8_t ct[CRYPTO_MAX_DATA], refct[CRYPTO_MAX_DATA];
    int venc = crypto_vault_encrypt(cs, h, nonce, msg, len, ct);
    if (live) {
        ref_chacha20_xor(g_ref[slot].key, nonce, 0, msg, len, refct);
        if (venc != CRYPTO_OK || memcmp(ct, refct, len) != 0) {
            fprintf(stderr,
                    "REF-MISMATCH enc live owner=%d idx=%u gen=%llu slot=%d venc=%d\n",
                    owner, h->index, (unsigned long long)h->generation, slot, venc);
            abort();
        }
        uint8_t dec[CRYPTO_MAX_DATA];
        if (crypto_vault_decrypt(cs, h, nonce, ct, len, dec) != CRYPTO_OK) abort();
        if (memcmp(dec, msg, len) != 0) abort();
    } else {
        if (venc == CRYPTO_OK) {
            fprintf(stderr,
                    "REF-MISMATCH stale-enc-accepted owner=%d idx=%u gen=%llu\n",
                    owner, h->index, (unsigned long long)h->generation);
            abort();
        }
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    // Need at least data[0] (op/len/owner/type) and data[1] (handle index or
    // nonce byte) before any indexing.
    if (size < 2) return 0;
    ensure_init();
    uint8_t msg[64], nonce[12];
    for (int i = 0; i < 64; i++) msg[i] = (uint8_t)(i + data[i % size]);
    for (int i = 0; i < 12; i++) nonce[i] = data[(i + 1) % size];
    uint32_t len = 8 + (uint32_t)(data[0] % 56);

    uint8_t op = data[0];
    int owner = (op >> 7) & 1;
    uint32_t type = (op & 1) ? CRYPTO_KEY_HMAC : CRYPTO_KEY_CHACHA;

    switch (op & 0x0F) {
    case 0: case 1:
        ref_do_generate(owner, type);
        break;
    case 2:
        // Destroy a live handle if one exists for `owner`.
        for (int i = 0; i < CRYPTO_MAX_KEYS; i++) {
            if (g_ref[i].used && g_ref[i].owner == owner) {
                crypto_handle_t h = { g_ref[i].owner_index, g_ref[i].owner_gen };
                ref_do_destroy(owner, &h);
                break;
            }
        }
        break;
    case 3:
        ref_do_purge_cspace(owner);
        break;
    case 4:
        // Revoke a live CRYPTO_KEY capability via the syscall path.
        for (int i = 0; i < CSPACE_SIZE; i++) {
            cap_t c;
            if (cap_lookup(ref_cs(owner), (uint32_t)i, &c) == 0 &&
                c.type == CAP_TYPE_CRYPTO_KEY) {
                ref_do_cap_revoke(owner, (uint32_t)i);
                break;
            }
        }
        break;
    default: {
        // Pick a handle: preferably a live one for `target_owner`, else a live
        // (foreign) one for the other owner, else a fabricated stale handle.
        int target_owner = (op & 0x40) ? 1 - owner : owner;
        crypto_handle_t h = { 0, 0 };
        int found = 0;
        for (int i = 0; i < CRYPTO_MAX_KEYS; i++) {
            if (g_ref[i].used && g_ref[i].owner == target_owner) {
                h.index = g_ref[i].owner_index;
                h.generation = g_ref[i].owner_gen;
                found = 1;
                break;
            }
        }
        if (!found) {
            int o2 = 1 - target_owner;
            for (int i = 0; i < CRYPTO_MAX_KEYS; i++) {
                if (g_ref[i].used && g_ref[i].owner == o2) {
                    h.index = g_ref[i].owner_index;
                    h.generation = g_ref[i].owner_gen;
                    found = 1;
                    break;
                }
            }
        }
        if (!found) {
            h.index = (uint32_t)(data[1] % CSPACE_SIZE);
            h.generation = 0x12345678ULL + data[1];
        }
        // ref_check treats the handle as live only if it matches a slot owned
        // by `target_owner`; a foreign or stale handle must be rejected.
        ref_check(target_owner, &h, msg, len, nonce);
        break;
    }
    }
    return 0;
}

#endif // STANDALONE
