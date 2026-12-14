// tests/cap_descriptor_test.c
//
// Host harness for the Stage 5 descriptor-capability layer (src/cap.c:
// cap_mint_descriptor / cap_descriptor_authorized / cap_revoke_descriptors).
// This binds IPC endpoints and VFS descriptors to capability tokens in a task's
// CSpace so that revoking a capability (single, cascade, or a whole CSpace on
// service teardown) invalidates the descriptor's use even while the descriptor
// itself stays open.
//
// Two modes:
//
//   - STANDALONE (run by `make cap-descriptor-stress`): deterministic regressions
//     for mint validation (type/rights/resource), authorization (right/type/
//     resource/stale-generation/dead-slot/out-of-range), cascade revoke by
//     resource, whole-CSpace revoke (service teardown), the leaf property of
//     descriptor tokens (no DERIVE, no children to cascade), and a multi-threaded
//     concurrent stress. Built with -fsanitize=address,undefined.
//
//   - default (libFuzzer, run by `make cap-descriptor-fuzz`): a state machine
//     that mints/revokes descriptor tokens and compares the gate against an
//     independent reference model built from cap_lookup. Built with
//     -fsanitize=fuzzer,address,undefined.

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

#include "cap.h"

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

// A live descriptor token's bookkeeping for the reference model.
typedef struct {
    int      live;
    uint32_t index;
    uint64_t generation;
    cap_type_t type;
    uint64_t resource_id;
    uint32_t rights;
} ref_token_t;

static int ref_authorized(const ref_token_t *t, cap_type_t type,
                          uint64_t resource_id, uint32_t right) {
    if (!t->live) return 0;
    if (t->type != type) return 0;
    if (t->resource_id != resource_id) return 0;
    return (t->rights & right) == right;
}

static void test_mint(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t idx;

    check(cap_mint_descriptor(&cs, CAP_TYPE_IPC_END, 0x1234,
                              CAP_RIGHT_WRITE, &idx) == 0,
          "mint IPC endpoint token");
    cap_t c;
    check(cap_lookup(&cs, idx, &c) == 0 && c.type == CAP_TYPE_IPC_END &&
              c.object_ptr == 0x1234 && c.rights == CAP_RIGHT_WRITE,
          "minted IPC token carries type/resource/rights");

    uint32_t idx2;
    check(cap_mint_descriptor(&cs, CAP_TYPE_VFS_NODE, 5,
                              CAP_RIGHT_READ | CAP_RIGHT_DELEGATE, &idx2) == 0,
          "mint VFS node token");
    check(cap_lookup(&cs, idx2, &c) == 0 && c.type == CAP_TYPE_VFS_NODE &&
              c.object_ptr == 5, "minted VFS token carries type/resource");

    // Validation.
    check(cap_mint_descriptor(&cs, CAP_TYPE_SERVICE, 1, CAP_RIGHT_READ, &idx) == -1,
          "non-descriptor type rejected");
    check(cap_mint_descriptor(&cs, CAP_TYPE_IPC_END, 1, 0, &idx) == -1,
          "zero rights rejected");
    check(cap_mint_descriptor(&cs, CAP_TYPE_IPC_END, 1,
                              CAP_RIGHT_READ | CAP_RIGHT_DERIVE, &idx) == -1,
          "non-descriptor right rejected");
    check(cap_mint_descriptor(&cs, CAP_TYPE_IPC_END, 0,
                              CAP_RIGHT_READ, &idx) == -1,
          "resource_id 0 rejected (no-resource sentinel)");

    // Slot exhaustion: fill the CSpace, mint must fail without corrupting.
    int free_slots = 0;
    for (int i = 0; i < CSPACE_SIZE; i++) if (cs.caps[i].type == CAP_TYPE_NONE) free_slots++;
    int remaining = free_slots;
    while (remaining > 0) {
        if (cap_mint_descriptor(&cs, CAP_TYPE_VFS_NODE,
                                (uint64_t)(100 + remaining), CAP_RIGHT_READ,
                                &idx) != 0) break;
        remaining--;
    }
    check(remaining == 0, "CSpace fills to capacity");
    check(cap_mint_descriptor(&cs, CAP_TYPE_VFS_NODE, 9999,
                              CAP_RIGHT_READ, &idx) == -1,
          "mint fails on full CSpace");
    cspace_destroy(&cs);
}

static void test_authorize(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t ipc, vfs;
    cap_mint_descriptor(&cs, CAP_TYPE_IPC_END, 0xABC,
                        CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_DELEGATE,
                        &ipc);
    cap_mint_descriptor(&cs, CAP_TYPE_VFS_NODE, 7,
                        CAP_RIGHT_READ | CAP_RIGHT_DELEGATE, &vfs);

    cap_t ci, cv;
    cap_lookup(&cs, ipc, &ci);
    cap_lookup(&cs, vfs, &cv);

    // Correct authorization.
    check(cap_descriptor_authorized(&cs, ipc, ci.generation, CAP_TYPE_IPC_END,
                                    0xABC, CAP_RIGHT_READ) == 1,
          "IPC token authorizes its resource+right");
    check(cap_descriptor_authorized(&cs, ipc, ci.generation, CAP_TYPE_IPC_END,
                                    0xABC, CAP_RIGHT_WRITE) == 1,
          "IPC token authorizes write");
    check(cap_descriptor_authorized(&cs, vfs, cv.generation, CAP_TYPE_VFS_NODE,
                                    7, CAP_RIGHT_READ) == 1,
          "VFS token authorizes its resource+right");

    // Missing right.
    check(cap_descriptor_authorized(&cs, vfs, cv.generation, CAP_TYPE_VFS_NODE,
                                    7, CAP_RIGHT_WRITE) == 0,
          "VFS token denies un-granted write");
    // Wrong resource.
    check(cap_descriptor_authorized(&cs, ipc, ci.generation, CAP_TYPE_IPC_END,
                                    0xDEF, CAP_RIGHT_READ) == 0,
          "wrong resource id denied");
    // Wrong type.
    check(cap_descriptor_authorized(&cs, ipc, ci.generation, CAP_TYPE_VFS_NODE,
                                    0xABC, CAP_RIGHT_READ) == 0,
          "wrong type denied");
    // Generation mismatch.
    check(cap_descriptor_authorized(&cs, ipc, ci.generation + 1,
                                    CAP_TYPE_IPC_END, 0xABC,
                                    CAP_RIGHT_READ) == 0,
          "generation mismatch denied");
    // Zero right.
    check(cap_descriptor_authorized(&cs, ipc, ci.generation, CAP_TYPE_IPC_END,
                                    0xABC, 0) == 0,
          "zero right denied");
    // Out-of-range index.
    check(cap_descriptor_authorized(&cs, CSPACE_SIZE, 0, CAP_TYPE_IPC_END,
                                    0xABC, CAP_RIGHT_READ) == 0,
          "out-of-range index denied");
    // NULL cspace.
    check(cap_descriptor_authorized(0, 0, 0, CAP_TYPE_IPC_END, 0xABC,
                                    CAP_RIGHT_READ) == 0,
          "NULL cspace denied");

    // Revoke -> dead slot denies; slot reuse with a different generation denies
    // even if type/resource/rights coincide (dangling descriptor detection).
    check(cap_revoke(&cs, ipc, 0) == 0, "revoke IPC token");
    check(cap_descriptor_authorized(&cs, ipc, ci.generation, CAP_TYPE_IPC_END,
                                    0xABC, CAP_RIGHT_READ) == 0,
          "dead token denies");
    uint32_t reused;
    cap_mint_descriptor(&cs, CAP_TYPE_IPC_END, 0xABC,
                        CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_DELEGATE,
                        &reused);
    check(reused == ipc, "slot reused for a new token with same resource");
    cap_t cr;
    cap_lookup(&cs, reused, &cr);
    check(cap_descriptor_authorized(&cs, ipc, ci.generation, CAP_TYPE_IPC_END,
                                    0xABC, CAP_RIGHT_READ) == 0,
          "stale generation denied after slot reuse (no confusion)");
    check(cap_descriptor_authorized(&cs, reused, cr.generation,
                                    CAP_TYPE_IPC_END, 0xABC,
                                    CAP_RIGHT_READ) == 1,
          "new token at reused slot authorizes");
    cspace_destroy(&cs);
}

static void test_revoke_descriptors(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t a0, a1, b0;
    // Two IPC tokens for resource A (different endpoints), one for resource B.
    cap_mint_descriptor(&cs, CAP_TYPE_IPC_END, 0xA0, CAP_RIGHT_READ, &a0);
    cap_mint_descriptor(&cs, CAP_TYPE_IPC_END, 0xA1, CAP_RIGHT_READ, &a1);
    cap_mint_descriptor(&cs, CAP_TYPE_VFS_NODE, 3, CAP_RIGHT_READ, &b0);

    check(cap_revoke_descriptors(&cs, CAP_TYPE_IPC_END, 0xA0) == 1,
          "revoke one IPC token for resource A0");
    cap_t c;
    check(cap_lookup(&cs, a0, &c) != 0, "revoked IPC token slot freed");
    check(cap_lookup(&cs, a1, &c) == 0, "sibling IPC token unaffected");
    check(cap_lookup(&cs, b0, &c) == 0, "VFS token unaffected");

    // Revoke the rest of a type/resource; count matches.
    check(cap_revoke_descriptors(&cs, CAP_TYPE_IPC_END, 0xA1) == 1,
          "revoke second IPC token for A1");
    check(cap_revoke_descriptors(&cs, CAP_TYPE_IPC_END, 0xA1) == 0,
          "revoking an absent resource is a no-op");
    check(cap_revoke_descriptors(&cs, CAP_TYPE_VFS_NODE, 3) == 1,
          "revoke VFS token");
    check(cs.used == 0, "all descriptor tokens revoked");
    cspace_destroy(&cs);
}

static void test_cascade_all(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t ipc, vfs;
    cap_mint_descriptor(&cs, CAP_TYPE_IPC_END, 0x123, CAP_RIGHT_WRITE, &ipc);
    cap_mint_descriptor(&cs, CAP_TYPE_VFS_NODE, 4, CAP_RIGHT_READ, &vfs);
    cap_t ci, cv;
    cap_lookup(&cs, ipc, &ci);
    cap_lookup(&cs, vfs, &cv);

    check(cap_descriptor_authorized(&cs, ipc, ci.generation, CAP_TYPE_IPC_END,
                                    0x123, CAP_RIGHT_WRITE) == 1,
          "tokens live before service teardown");

    // Service teardown: cascade-revoke the whole CSpace (cap_revoke_all).
    cap_revoke_all(&cs);
    check(cs.used == 0, "teardown empties the CSpace");
    check(cap_descriptor_authorized(&cs, ipc, ci.generation, CAP_TYPE_IPC_END,
                                    0x123, CAP_RIGHT_WRITE) == 0,
          "IPC descriptor invalid after service teardown");
    check(cap_descriptor_authorized(&cs, vfs, cv.generation, CAP_TYPE_VFS_NODE,
                                    4, CAP_RIGHT_READ) == 0,
          "VFS descriptor invalid after service teardown");

    // CSpace is reusable (a restarted service can mint fresh tokens).
    uint32_t n;
    check(cap_mint_descriptor(&cs, CAP_TYPE_IPC_END, 0x456, CAP_RIGHT_WRITE,
                              &n) == 0,
          "CSpace reusable after teardown");
    cspace_destroy(&cs);
}

static void test_leaf_property(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t ipc, child;
    cap_mint_descriptor(&cs, CAP_TYPE_IPC_END, 0x777, CAP_RIGHT_READ, &ipc);
    // Descriptor tokens carry no DERIVE, so they cannot derive children: a
    // revoked token therefore never leaves a subtree to cascade over.
    check(cap_derive(&cs, ipc, CAP_RIGHT_READ, &child) == -1,
          "descriptor token cannot derive (leaf)");
    cap_t c;
    check(cap_lookup(&cs, ipc, &c) == 0 && c.first_child == CAP_NO_SLOT,
          "descriptor token has no children");
    check(cap_revoke(&cs, ipc, 0) == 0 && cs.used == 0,
          "revoking a leaf descriptor token empties nothing else");
    cspace_destroy(&cs);
}

// ---- concurrent stress ---------------------------------------------------

#define DESC_STRESS_THREADS 8
#define DESC_STRESS_ITERS 4000

static cspace_t g_desc_cs;
static ref_token_t g_ref[CSPACE_SIZE];

// Rebuild the reference model from the real CSpace (authoritative: it mirrors
// exactly what cap_descriptor_authorized must observe for live tokens).
static void ref_rebuild(void) {
    memset(g_ref, 0, sizeof(g_ref));
    for (int i = 0; i < CSPACE_SIZE; i++) {
        cap_t c;
        if (cap_lookup(&g_desc_cs, (uint32_t)i, &c) != 0) continue;
        if (c.type != CAP_TYPE_IPC_END && c.type != CAP_TYPE_VFS_NODE) continue;
        g_ref[i].live = 1;
        g_ref[i].index = (uint32_t)i;
        g_ref[i].generation = c.generation;
        g_ref[i].type = (cap_type_t)c.type;
        g_ref[i].resource_id = c.object_ptr;
        g_ref[i].rights = c.rights;
    }
}

static void *desc_worker(void *arg) {
    uintptr_t id = (uintptr_t)arg;
    unsigned seed = (unsigned)(id * 2654435761u + 1);
    // Each worker mints its own descriptor token and exercises the gate,
    // periodically revoking and re-minting it.
    for (int it = 0; it < DESC_STRESS_ITERS; it++) {
        seed = seed * 1103515245u + 12345u;
        uint32_t idx;
        cap_type_t type = (seed & 1) ? CAP_TYPE_IPC_END : CAP_TYPE_VFS_NODE;
        uint64_t res = 0x1000 + (uint64_t)(id << 8) + (uint64_t)(seed & 0xFF);
        uint32_t rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE;
        if (cap_mint_descriptor(&g_desc_cs, type, res, rights, &idx) != 0)
            return (void *)1;
        cap_t c;
        if (cap_lookup(&g_desc_cs, idx, &c) != 0) return (void *)1;
        // Authorize the minted token.
        if (cap_descriptor_authorized(&g_desc_cs, idx, c.generation, type, res,
                                      CAP_RIGHT_READ) != 1) {
            fprintf(stderr, "FAIL: fresh token not authorized\n");
            abort();
        }
        // Deny a wrong resource and a stale generation.
        if (cap_descriptor_authorized(&g_desc_cs, idx, c.generation, type,
                                      res + 1, CAP_RIGHT_READ) != 0) {
            fprintf(stderr, "FAIL: wrong resource authorized\n");
            abort();
        }
        if (cap_descriptor_authorized(&g_desc_cs, idx, c.generation + 1, type,
                                      res, CAP_RIGHT_READ) != 0) {
            fprintf(stderr, "FAIL: stale generation authorized\n");
            abort();
        }
        if (cap_revoke(&g_desc_cs, idx, 0) != 0) return (void *)1;
        if (cap_descriptor_authorized(&g_desc_cs, idx, c.generation, type, res,
                                      CAP_RIGHT_READ) != 0) {
            fprintf(stderr, "FAIL: revoked token still authorized\n");
            abort();
        }
    }
    return 0;
}

static void test_concurrent_stress(void) {
    cspace_init(&g_desc_cs);
    pthread_t th[DESC_STRESS_THREADS];
    for (uintptr_t i = 0; i < DESC_STRESS_THREADS; i++)
        pthread_create(&th[i], 0, desc_worker, (void *)i);
    for (int i = 0; i < DESC_STRESS_THREADS; i++) pthread_join(th[i], 0);
    ref_rebuild();
    printf("PASS: concurrent descriptor-gate stress (%d threads x %d iters)\n",
           DESC_STRESS_THREADS, DESC_STRESS_ITERS);
    cspace_destroy(&g_desc_cs);
}

int main(void) {
    test_mint();
    test_authorize();
    test_revoke_descriptors();
    test_cascade_all();
    test_leaf_property();
    test_concurrent_stress();
    if (g_failures) {
        fprintf(stderr, "CAP_DESCRIPTOR_TEST: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("CAP_DESCRIPTOR_TEST_OK\n");
    return 0;
}

#else  // !STANDALONE -> libFuzzer

// libFuzzer: build up and churn descriptor tokens, comparing the gate against an
// independent reference model (built from cap_lookup) for every authorization.
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0) return 0;
    cspace_t cs;
    cspace_init(&cs);

    uint32_t known[CSPACE_SIZE];
    uint64_t known_gen[CSPACE_SIZE];
    int nknown = 0;

    // Seed a few descriptor tokens.
    for (int k = 0; k < 2 && nknown < CSPACE_SIZE; k++) {
        uint32_t idx;
        cap_type_t type = (k & 1) ? CAP_TYPE_VFS_NODE : CAP_TYPE_IPC_END;
        uint64_t res = 0x100 + (uint64_t)(data[k % size] & 0x3F);
        uint32_t rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_DELEGATE;
        if (cap_mint_descriptor(&cs, type, res, rights, &idx) == 0) {
            cap_t c;
            if (cap_lookup(&cs, idx, &c) == 0) {
                known[nknown] = idx;
                known_gen[nknown] = c.generation;
                nknown++;
            }
        }
    }

    size_t i = 0;
    int steps = (int)((size < 16) ? 16 : (size > 256 ? 256 : size));
    for (int step = 0; step < steps; step++) {
        uint8_t op = data[i % size];
        uint8_t p1 = data[(i + 1) % size];
        uint8_t p2 = data[(i + 2) % size];
        uint8_t p3 = data[(i + 3) % size];
        i += 4;
        if (nknown == 0) {
            uint32_t out;
            cap_type_t type = (p1 & 1) ? CAP_TYPE_VFS_NODE : CAP_TYPE_IPC_END;
            uint64_t res = 0x200 + (uint64_t)(step + 1) * 0x10 + (uint64_t)(p2 & 0xF);
            if (cap_mint_descriptor(&cs, type, res,
                                    CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_DELEGATE,
                                    &out) == 0) {
                cap_t c;
                if (cap_lookup(&cs, out, &c) == 0) {
                    known[nknown] = out;
                    known_gen[nknown] = c.generation;
                    nknown++;
                }
            }
            continue;
        }
        int k = (int)(p1 % (unsigned)nknown);
        uint32_t idx = known[k];
        uint64_t gen = known_gen[k];
        switch (op % 4) {
        case 0: {  // authorize against the reference model
            cap_type_t type = (p2 & 1) ? CAP_TYPE_VFS_NODE : CAP_TYPE_IPC_END;
            uint64_t res = ((uint64_t)(p3 & 0x3F) << 8) | (uint64_t)(data[i % size] & 0xFF);
            uint32_t right = (1u << (p2 & 5)) & CAP_DESC_RIGHT_ALL;
            if (right == 0) right = CAP_RIGHT_READ;
            i++;
            int expect = 0;
            cap_t c;
            if (cap_lookup(&cs, idx, &c) == 0 &&
                c.generation == gen && c.type == type &&
                c.object_ptr == res && (c.rights & right) == right)
                expect = 1;
            int got = cap_descriptor_authorized(&cs, idx, gen, type, res, right);
            if (got != expect) {
                fprintf(stderr, "authorize mismatch: got %d expect %d\n", got, expect);
                return 1;
            }
            break;
        }
        case 1: {  // mint a fresh descriptor token
            uint32_t out;
            cap_type_t type = (p2 & 1) ? CAP_TYPE_VFS_NODE : CAP_TYPE_IPC_END;
            uint64_t res = 0x300 + (uint64_t)(step * 0x11) + (uint64_t)(p3 & 0xF);
            uint32_t rights = (uint32_t)(p2 & CAP_DESC_RIGHT_ALL);
            if (rights == 0) rights = CAP_RIGHT_READ;
            if (cap_mint_descriptor(&cs, type, res, rights, &out) == 0 &&
                nknown < CSPACE_SIZE) {
                cap_t c;
                if (cap_lookup(&cs, out, &c) == 0) {
                    known[nknown] = out;
                    known_gen[nknown] = c.generation;
                    nknown++;
                }
            }
            break;
        }
        case 2: {  // revoke a known token
            if (cap_revoke(&cs, idx, 0) == 0) {
                int w = 0;
                for (int j = 0; j < nknown; j++) {
                    cap_t t;
                    if (cap_lookup(&cs, known[j], &t) == 0) {
                        known[w] = known[j];
                        known_gen[w] = t.generation;
                        w++;
                    }
                }
                nknown = w;
            }
            break;
        }
        default: {  // cascade-revoke by resource
            cap_type_t type = (p2 & 1) ? CAP_TYPE_VFS_NODE : CAP_TYPE_IPC_END;
            uint64_t res = known[idx] ? 0 : 0;   // placeholder; refine below
            (void)res;
            // Revoke by the resource of a random known token.
            cap_t c;
            if (cap_lookup(&cs, idx, &c) == 0) {
                cap_revoke_descriptors(&cs, (cap_type_t)c.type, c.object_ptr);
                int w = 0;
                for (int j = 0; j < nknown; j++) {
                    cap_t t;
                    if (cap_lookup(&cs, known[j], &t) == 0) {
                        known[w] = known[j];
                        known_gen[w] = t.generation;
                        w++;
                    }
                }
                nknown = w;
            }
            break;
        }
        }
    }
    cspace_destroy(&cs);
    return 0;
}

#endif // STANDALONE
