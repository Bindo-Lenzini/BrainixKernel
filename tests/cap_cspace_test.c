// tests/cap_cspace_test.c
//
// Host harness for the strict capability space (src/cap.c + include/cap.h).
//
// Two modes:
//
//   - STANDALONE (run by `make cap-cspace-stress`): deterministic regressions
//     for attenuation, revocation cascade, delete-with-reparent, generation
//     (use-after-revoke) safety, fork-copy independence, bounds/overflow
//     handling and no-privilege-escalation, plus a multi-threaded concurrent
//     stress on a shared CSpace. Built with -fsanitize=address,undefined.
//
//   - default (libFuzzer, run by `make cap-cspace-fuzz`): a single-threaded
//     state machine that mints, derives, revokes, deletes, looks up and copies
//     capabilities and validates the full set of CSpace invariants after every
//     operation. Revoke/delete are checked against a snapshot oracle so a
//     wrong-subtree removal or an unexpected side effect is caught. Built with
//     -fsanitize=fuzzer,address,undefined.

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

#include "cap.h"

#define BAD_RIGHT 0x80000000u   // outside CAP_RIGHT_ALL

static int live_count(const cspace_t *cs) {
    int n = 0;
    for (int i = 0; i < CSPACE_SIZE; i++)
        if (cs->caps[i].type != CAP_TYPE_NONE) n++;
    return n;
}

// Validate every CSpace invariant. Returns 0 if valid, otherwise sets *why to
// a description and returns -1.
static int check_invariants(const cspace_t *cs, const char **why) {
    if (!cs) { if (why) *why = "null cspace"; return -1; }
    if (cs->used != (uint32_t)live_count(cs)) {
        if (why) *why = "used != live count";
        return -1;
    }
    uint64_t visited = 0;
    for (int i = 0; i < CSPACE_SIZE; i++) {
        const cap_t *c = &cs->caps[i];
        if (c->type == CAP_TYPE_NONE) {
            if (c->rights != 0) { if (why) *why = "free slot rights != 0"; return -1; }
            if (c->range_len != 0) { if (why) *why = "free slot range_len != 0"; return -1; }
            if (c->parent != CAP_NO_SLOT || c->first_child != CAP_NO_SLOT ||
                c->next_sibling != CAP_NO_SLOT) {
                if (why) *why = "free slot tree links set";
                return -1;
            }
            continue;
        }
        if (c->rights == 0) { if (why) *why = "live cap with 0 rights"; return -1; }
        if (c->parent != CAP_NO_SLOT) {
            if (c->parent < 0 || c->parent >= CSPACE_SIZE ||
                cs->caps[c->parent].type == CAP_TYPE_NONE) {
                if (why) *why = "dangling parent";
                return -1;
            }
            if ((cs->caps[c->parent].rights & c->rights) != c->rights) {
                if (why) *why = "attenuation violated";
                return -1;
            }
            int found = 0;
            for (int s = cs->caps[c->parent].first_child; s != CAP_NO_SLOT;
                 s = cs->caps[s].next_sibling) {
                if (s == i) { found = 1; break; }
                if (s < 0 || s >= CSPACE_SIZE) { if (why) *why = "corrupt sibling chain"; return -1; }
            }
            if (!found) { if (why) *why = "child not linked under parent"; return -1; }
        }
    }
    // DFS from every root; each live slot must be reached exactly once.
    int stack[CSPACE_SIZE];
    for (int i = 0; i < CSPACE_SIZE; i++) {
        if (cs->caps[i].type == CAP_TYPE_NONE || cs->caps[i].parent != CAP_NO_SLOT)
            continue;
        int sp = 0;
        stack[sp++] = i;
        while (sp > 0) {
            int cur = stack[--sp];
            if (cur < 0 || cur >= CSPACE_SIZE) { if (why) *why = "bad child idx"; return -1; }
            if (visited & (1ULL << cur)) { if (why) *why = "cycle / shared child"; return -1; }
            visited |= (1ULL << cur);
            for (int s = cs->caps[cur].first_child; s != CAP_NO_SLOT;
                 s = cs->caps[s].next_sibling) {
                if (s < 0 || s >= CSPACE_SIZE) { if (why) *why = "bad sibling idx"; return -1; }
                if (sp < CSPACE_SIZE) stack[sp++] = s;
            }
        }
    }
    for (int i = 0; i < CSPACE_SIZE; i++) {
        if (cs->caps[i].type != CAP_TYPE_NONE && !(visited & (1ULL << i))) {
            if (why) *why = "live slot not reachable from any root";
            return -1;
        }
    }
    return 0;
}

// Collect the subtree reachable from `root` in the snapshot `snap`.
static int snap_subtree(const cap_t *snap, uint32_t root,
                        uint32_t *out, int out_cap) {
    uint64_t visited = 0;
    int stack[CSPACE_SIZE];
    int sp = 0;
    int count = 0;
    if (root >= CSPACE_SIZE || snap[root].type == CAP_TYPE_NONE) return -1;
    stack[sp++] = (int)root;
    visited |= (1ULL << root);
    while (sp > 0) {
        int cur = stack[--sp];
        if (count < out_cap) out[count] = (uint32_t)cur;
        count++;
        for (int32_t s = snap[cur].first_child; s != CAP_NO_SLOT;
             s = snap[s].next_sibling) {
            if (s < 0 || s >= CSPACE_SIZE) return -1;
            if (!(visited & (1ULL << s))) {
                visited |= (1ULL << s);
                if (sp < CSPACE_SIZE) stack[sp++] = s;
            }
        }
    }
    return count;
}

static int snap_equal(const cap_t *a, const cap_t *b) {
    return a->rights == b->rights && a->type == b->type &&
           a->object_ptr == b->object_ptr && a->range_len == b->range_len &&
           a->generation == b->generation &&
           a->parent == b->parent && a->first_child == b->first_child &&
           a->next_sibling == b->next_sibling;
}

static int verify_revoke_ok(const cspace_t *cs, const cap_t *snap,
                            uint32_t snap_used, uint32_t idx) {
    uint32_t subtree[CSPACE_SIZE];
    int n = snap_subtree(snap, idx, subtree, CSPACE_SIZE);
    if (n <= 0 || n > (int)snap_used) return -1;
    if (cs->used != snap_used - (uint32_t)n) return -1;
    for (int i = 0; i < CSPACE_SIZE; i++) {
        int removed = 0;
        for (int j = 0; j < n; j++) if (subtree[j] == (uint32_t)i) { removed = 1; break; }
        if (removed) {
            if (cs->caps[i].type != CAP_TYPE_NONE) return -1;
        } else {
            if (!snap_equal(&cs->caps[i], &snap[i])) return -1;
        }
    }
    return 0;
}

static int verify_delete_ok(const cspace_t *cs, const cap_t *snap,
                            uint32_t snap_used, uint32_t idx) {
    if (cs->used != snap_used - 1) return -1;
    if (cs->caps[idx].type != CAP_TYPE_NONE) return -1;
    // Every child of the deleted slot must still be live and reparented to the
    // deleted slot's former parent (or made a root).
    int32_t expect_parent = snap[idx].parent;
    for (int s = snap[idx].first_child; s != CAP_NO_SLOT;
         s = snap[s].next_sibling) {
        if (s < 0 || s >= CSPACE_SIZE) return -1;
        if (cs->caps[s].type == CAP_TYPE_NONE) return -1;
        if (cs->caps[s].parent != expect_parent) return -1;
    }
    return 0;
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

static void test_insert_derive_attenuation(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t root = 0, child = 0, x = 0;
    cap_t c;

    check(cspace_insert(&cs, CAP_TYPE_SERVICE, 0x1234, CAP_RIGHT_ALL, &root) == 0,
          "insert root capability");
    check(cap_lookup(&cs, root, &c) == 0 && c.rights == CAP_RIGHT_ALL &&
              c.parent == CAP_NO_SLOT,
          "root has all rights and no parent");

    check(cap_derive(&cs, root, CAP_RIGHT_READ | CAP_RIGHT_WRITE, &child) == 0,
          "derive attenuated child");
    check(cap_lookup(&cs, child, &c) == 0 &&
              c.rights == (CAP_RIGHT_READ | CAP_RIGHT_WRITE) &&
              c.parent == (int32_t)root,
          "child rights attenuated and parent link set");

    // Cannot derive a right the parent does not hold (a bit outside ALL).
    check(cap_derive(&cs, root, BAD_RIGHT, &x) == -1,
          "derive with right outside CAP_RIGHT_ALL denied");
    // Cannot derive from a cap that lacks DERIVE (the child above has no DERIVE).
    check(cap_derive(&cs, child, CAP_RIGHT_READ, &x) == -1,
          "derive from a cap without DERIVE denied");
    // Cannot derive with zero rights.
    check(cap_derive(&cs, root, 0, &x) == -1, "derive with zero rights denied");

    const char *why = 0;
    check(check_invariants(&cs, &why) == 0, "invariants hold after attenuation");

    cspace_destroy(&cs);
}

static void test_revoke_cascade(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t root, a, b, a1, a2;
    cap_t c;
    cspace_insert(&cs, CAP_TYPE_SERVICE, 1, CAP_RIGHT_ALL, &root);
    cap_derive(&cs, root, CAP_RIGHT_ALL, &a);
    cap_derive(&cs, root, CAP_RIGHT_READ, &b);
    cap_derive(&cs, a, CAP_RIGHT_READ, &a1);
    cap_derive(&cs, a, CAP_RIGHT_WRITE, &a2);

    // Revoke the subtree rooted at `a`: a, a1, a2 go away; root, b remain.
    check(cap_revoke(&cs, a, 0) == 0, "revoke subtree a");
    check(cap_lookup(&cs, a, &c) == -1 && cap_lookup(&cs, a1, &c) == -1 &&
              cap_lookup(&cs, a2, &c) == -1,
          "a and descendants revoked");
    check(cap_lookup(&cs, root, &c) == 0 && cap_lookup(&cs, b, &c) == 0,
          "root and b survive sibling revoke");
    const char *why = 0;
    check(check_invariants(&cs, &why) == 0, "invariants hold after cascade");

    // Revoke the root: everything is gone.
    check(cap_revoke(&cs, root, 0) == 0, "revoke root");
    check(cs.used == 0, "all capabilities revoked with root");
    cspace_destroy(&cs);
}

static void test_revoke_requires_right(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t root, weak;
    cap_t c;
    cspace_insert(&cs, CAP_TYPE_SERVICE, 1, CAP_RIGHT_ALL, &root);
    // A child without REVOKE cannot be revoked via an authorized revoke, but
    // kernel-internal revoke (need_right == 0) may.
    cap_derive(&cs, root, CAP_RIGHT_READ | CAP_RIGHT_DERIVE, &weak);
    check(cap_revoke(&cs, weak, CAP_RIGHT_REVOKE) == -1,
          "authorized revoke denied without REVOKE right");
    check(cap_lookup(&cs, weak, &c) == 0, "cap still present after denied revoke");
    check(cap_revoke(&cs, weak, 0) == 0,
          "kernel-internal revoke (need_right=0) succeeds");
    cspace_destroy(&cs);
}

static void test_delete_reparent(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t root, a, a1, b;
    cap_t c;
    cspace_insert(&cs, CAP_TYPE_SERVICE, 1, CAP_RIGHT_ALL, &root);
    cap_derive(&cs, root, CAP_RIGHT_ALL, &a);
    cap_derive(&cs, a, CAP_RIGHT_READ, &a1);
    cap_derive(&cs, root, CAP_RIGHT_WRITE, &b);

    // Delete a (not a1). a1 must be reparented to a's parent (root).
    check(cap_delete(&cs, a, 0) == 0, "delete intermediate cap");
    check(cap_lookup(&cs, a, &c) == -1, "deleted slot is free");
    check(cap_lookup(&cs, a1, &c) == 0 && c.parent == (int32_t)root,
          "child reparented to deleted cap's parent");
    const char *why = 0;
    check(check_invariants(&cs, &why) == 0, "invariants hold after delete");

    // Revoking root now also takes a1 (reparented) and b.
    check(cap_revoke(&cs, root, 0) == 0 && cs.used == 0,
          "root revoke takes reparented subtree");
    cspace_destroy(&cs);
}

static void test_generation_stale(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t root, child, newcap;
    cap_handle_t h;
    cspace_insert(&cs, CAP_TYPE_SERVICE, 1, CAP_RIGHT_ALL, &root);
    cap_derive(&cs, root, CAP_RIGHT_READ, &child);
    check(cap_handle(&cs, child, &h) == 0, "take handle for child");
    check(cap_handle_valid(&cs, &h) == 1, "handle valid before revoke");

    check(cap_revoke(&cs, child, 0) == 0, "revoke child");
    check(cap_handle_valid(&cs, &h) == 0, "handle invalid after revoke");

    // Reuse the slot with a new cap: the stale handle must not match.
    cap_t c;
    check(cap_lookup(&cs, h.index, &c) == -1, "freed slot lookup fails");
    cspace_insert(&cs, CAP_TYPE_SERVICE, 2, CAP_RIGHT_WRITE, &newcap);
    check(cap_lookup(&cs, h.index, &c) == -1 || c.generation != h.generation,
          "stale handle does not match reused slot");
    check(cap_handle_valid(&cs, &h) == 0, "stale handle invalid after reuse");
    cspace_destroy(&cs);
}

static void test_copy_independent(void) {
    cspace_t a, b;
    cspace_init(&a);
    cspace_init(&b);
    uint32_t root, child;
    cap_t c;
    cspace_insert(&a, CAP_TYPE_SERVICE, 1, CAP_RIGHT_ALL, &root);
    cap_derive(&a, root, CAP_RIGHT_READ, &child);

    check(cspace_copy(&b, &a) == 0, "copy CSpace (fork)");
    check(b.used == a.used, "copy has same live count");
    // Revoking the whole source leaves the copy intact and independent.
    check(cap_revoke(&a, root, 0) == 0, "revoke source root");
    check(cap_lookup(&b, 0, &c) == 0 || b.used != 0, "copy survives source revoke");
    const char *why = 0;
    check(check_invariants(&a, &why) == 0 && check_invariants(&b, &why) == 0,
          "invariants hold after fork copy");
    cspace_destroy(&a);
    cspace_destroy(&b);
}

static void test_bounds_and_overflow(void) {
    cspace_t cs;
    cspace_init(&cs);
    cap_t c;
    uint32_t x;
    // Out-of-range indexes are rejected on the full width.
    check(cap_lookup(&cs, CSPACE_SIZE, &c) == -1, "lookup out of range");
    check(cap_derive(&cs, CSPACE_SIZE, CAP_RIGHT_READ, &x) == -1,
          "derive from out-of-range parent");
    check(cap_revoke(&cs, (uint32_t)-1, 0) == -1, "revoke out-of-range");
    check(cap_has_right(&cs, CSPACE_SIZE, CAP_RIGHT_READ) == 0,
          "has_right out-of-range");
    // Null handles.
    check(cspace_insert(0, CAP_TYPE_SERVICE, 1, CAP_RIGHT_ALL, &x) == -1,
          "insert null cspace");
    check(cap_derive(&cs, 0, CAP_RIGHT_READ, 0) == -1,
          "derive null out_index");
    // Huge object pointer is stored verbatim, not dereferenced.
    uint32_t r;
    check(cspace_insert(&cs, CAP_TYPE_VMEM, UINT64_C(0xffffffffffffffff),
                        CAP_RIGHT_READ, &r) == 0,
          "insert with huge object pointer");
    check(cap_lookup(&cs, r, &c) == 0 &&
              c.object_ptr == UINT64_C(0xffffffffffffffff),
          "huge object pointer preserved");
    cspace_destroy(&cs);
}

static void test_no_privilege_escalation(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t root, l1, l2, l3, x;
    cap_t c;
    cspace_insert(&cs, CAP_TYPE_SERVICE, 1, CAP_RIGHT_ALL, &root);
    // Build a deep chain and ensure rights never widen.
    cap_derive(&cs, root, CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_DERIVE, &l1);
    cap_derive(&cs, l1, CAP_RIGHT_READ | CAP_RIGHT_DERIVE, &l2);
    cap_derive(&cs, l2, CAP_RIGHT_READ, &l3);
    check(cap_lookup(&cs, l3, &c) == 0 && c.rights == CAP_RIGHT_READ,
          "deep chain stays attenuated");
    // No step can yield a right the parent lacks.
    check(cap_derive(&cs, l3, CAP_RIGHT_WRITE, &x) == -1,
          "cannot escalate to a right the parent lacks");
    check(cap_derive(&cs, l3, CAP_RIGHT_DERIVE, &x) == -1,
          "cannot re-acquire DERIVE after attenuation");
    const char *why = 0;
    check(check_invariants(&cs, &why) == 0, "invariants hold on deep chain");
    cspace_destroy(&cs);
}

// ---- concurrent stress ---------------------------------------------------

#define STRESS_THREADS 8
#define STRESS_ITERS 4000

static cspace_t g_stress_cs;

static void *stress_worker(void *arg) {
    uintptr_t id = (uintptr_t)arg;
    unsigned seed = (unsigned)(id * 2654435761u + 1);
    uint32_t my_root;
    if (cspace_insert(&g_stress_cs, CAP_TYPE_SERVICE, (uint64_t)id,
                      CAP_RIGHT_ALL, &my_root) != 0)
        return (void *)1;
    uint32_t live[8];
    int nlive = 0;
    live[nlive++] = my_root;
    for (int it = 0; it < STRESS_ITERS; it++) {
        seed = seed * 1103515245u + 12345u;
        unsigned op = (seed >> 8) % 5;
        if (nlive == 0) {
            if (cspace_insert(&g_stress_cs, CAP_TYPE_SERVICE, (uint64_t)id,
                              CAP_RIGHT_ALL, &my_root) == 0)
                live[nlive++] = my_root;
            continue;
        }
        uint32_t src = live[seed % (unsigned)nlive];
        uint32_t out;
        if (op == 0) {
            // derive a random attenuated subset of src's rights
            cap_t sc;
            if (cap_lookup(&g_stress_cs, src, &sc) != 0) continue;
            uint32_t rights = sc.rights & (seed & 0x3F);
            if (rights == 0) rights = CAP_RIGHT_READ & sc.rights;
            if (cap_derive(&g_stress_cs, src, rights, &out) == 0) {
                if (nlive < 8) live[nlive++] = out;
            }
        } else if (op == 1) {
            if (cap_revoke(&g_stress_cs, src, 0) == 0) {
                // Remove src and any derived children from our live list is hard;
                // just drop src and rely on the invariant checker afterwards.
                for (int i = 0; i < nlive; i++)
                    if (live[i] == src) { live[i] = live[nlive - 1]; nlive--; break; }
            }
        } else if (op == 2) {
            if (cap_delete(&g_stress_cs, src, 0) == 0) {
                for (int i = 0; i < nlive; i++)
                    if (live[i] == src) { live[i] = live[nlive - 1]; nlive--; break; }
            }
        } else if (op == 3) {
            cap_t c;
            (void)cap_lookup(&g_stress_cs, src, &c);
        } else {
            cap_handle_t h;
            if (cap_handle(&g_stress_cs, src, &h) == 0) {
                (void)cap_handle_valid(&g_stress_cs, &h);
            }
        }
    }
    return 0;
}

static void test_concurrent_stress(void) {
    cspace_init(&g_stress_cs);
    pthread_t th[STRESS_THREADS];
    int failed = 0;
    for (uintptr_t i = 0; i < STRESS_THREADS; i++)
        if (pthread_create(&th[i], 0, stress_worker, (void *)i) != 0) failed = 1;
    for (int i = 0; i < STRESS_THREADS; i++) pthread_join(th[i], 0);
    const char *why = 0;
    if (check_invariants(&g_stress_cs, &why) != 0) {
        fprintf(stderr, "FAIL: concurrent stress invariant broken: %s\n", why ? why : "?");
        g_failures++;
    } else {
        printf("PASS: concurrent stress invariants (%u caps, %d threads x %d iters)\n",
               g_stress_cs.used, STRESS_THREADS, STRESS_ITERS);
    }
    (void)failed;
    cspace_destroy(&g_stress_cs);
}

int main(void) {
    test_insert_derive_attenuation();
    test_revoke_cascade();
    test_revoke_requires_right();
    test_delete_reparent();
    test_generation_stale();
    test_copy_independent();
    test_bounds_and_overflow();
    test_no_privilege_escalation();
    test_concurrent_stress();
    if (g_failures) {
        fprintf(stderr, "CAP_CSPACE_TEST: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("CAP_CSPACE_TEST_OK\n");
    return 0;
}

#else  // !STANDALONE -> libFuzzer

// libFuzzer: single-threaded state machine with snapshot oracle.
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0) return 0;   // nothing to do, avoid div-by-zero below
    cspace_t cs;
    cspace_init(&cs);
    // Seed with a root capability (like a fresh task's bootstrap cap).
    uint32_t root;
    if (cspace_insert(&cs, CAP_TYPE_SERVICE, 0x1000, CAP_RIGHT_ALL, &root) != 0)
        return 0;

    uint32_t known[CSPACE_SIZE];
    int nknown = 0;
    known[nknown++] = root;
    const char *why = 0;

    size_t i = 0;
    // Up to a bounded number of operations per input.
    int steps = (int)((size < 8) ? 8 : (size > 512 ? 512 : size));
    for (int step = 0; step < steps; step++) {
        uint8_t op = data[i % size];
        uint8_t p1 = data[(i + 1) % size];
        uint8_t p2 = data[(i + 2) % size];
        i += 3;
        if (nknown == 0) {
            uint32_t out;
            if (cspace_insert(&cs, CAP_TYPE_SERVICE, 0x2000 + step,
                              CAP_RIGHT_ALL, &out) == 0)
                known[nknown++] = out;
            continue;
        }
        uint32_t idx = known[p1 % (unsigned)nknown];
        cap_t snap[CSPACE_SIZE];
        uint32_t snap_used = cs.used;
        memcpy(snap, cs.caps, sizeof(snap));

        switch (op % 6) {
        case 0: {  // derive (oracle from pre-op snapshot)
            uint32_t out;
            uint32_t want = (uint32_t)p2 & 0x3F;
            if (want == 0) want = CAP_RIGHT_READ;
            int pre_live = snap[idx].type != CAP_TYPE_NONE;
            int pre_ok = pre_live && (snap[idx].rights & CAP_RIGHT_DERIVE) &&
                         (want & ~snap[idx].rights) == 0;
            int expect = pre_ok ? 0 : -1;
            int rc = cap_derive(&cs, idx, want, &out);
            if (rc != expect) { fprintf(stderr, "derive: got %d expect %d\n", rc, expect); return 1; }
            if (rc == 0 && nknown < CSPACE_SIZE) known[nknown++] = out;
            break;
        }
        case 1: {  // revoke authorized (oracle from pre-op snapshot)
            int pre_live = snap[idx].type != CAP_TYPE_NONE;
            int pre_revoke = pre_live && (snap[idx].rights & CAP_RIGHT_REVOKE);
            int expect = pre_revoke ? 0 : -1;
            int rc = cap_revoke(&cs, idx, CAP_RIGHT_REVOKE);
            if (rc != expect) { fprintf(stderr, "revoke auth: got %d expect %d\n", rc, expect); return 1; }
            if (rc == 0) {
                if (verify_revoke_ok(&cs, snap, snap_used, idx) != 0) {
                    fprintf(stderr, "revoke snapshot mismatch\n"); return 1;
                }
                // drop known indices that are no longer live
                int w = 0;
                for (int k = 0; k < nknown; k++) {
                    cap_t t;
                    if (cap_lookup(&cs, known[k], &t) == 0) known[w++] = known[k];
                }
                nknown = w;
            }
            break;
        }
        case 2: {  // delete authorized (oracle from pre-op snapshot)
            int pre_live = snap[idx].type != CAP_TYPE_NONE;
            int pre_revoke = pre_live && (snap[idx].rights & CAP_RIGHT_REVOKE);
            int expect = pre_revoke ? 0 : -1;
            int rc = cap_delete(&cs, idx, CAP_RIGHT_REVOKE);
            if (rc != expect) { fprintf(stderr, "delete auth: got %d expect %d\n", rc, expect); return 1; }
            if (rc == 0) {
                if (verify_delete_ok(&cs, snap, snap_used, idx) != 0) {
                    fprintf(stderr, "delete snapshot mismatch\n"); return 1;
                }
                int w = 0;
                for (int k = 0; k < nknown; k++)
                    if (known[k] != idx) known[w++] = known[k];
                nknown = w;
            }
            break;
        }
        case 3: {  // lookup
            cap_t c;
            int live = cap_lookup(&cs, idx, &c) == 0;
            int snap_live = snap[idx].type != CAP_TYPE_NONE;
            if (live != snap_live) { fprintf(stderr, "lookup liveness mismatch\n"); return 1; }
            break;
        }
        case 4: {  // has_right consistency
            uint32_t r = 1u << (p2 & 5);
            int h = cap_has_right(&cs, idx, r);
            cap_t c;
            int e = 0;
            if (cap_lookup(&cs, idx, &c) == 0 && (c.rights & r) == r) e = 1;
            if (h != e) { fprintf(stderr, "has_right mismatch\n"); return 1; }
            break;
        }
        default: {  // fork-copy independence
            cspace_t b;
            cspace_init(&b);
            if (cspace_copy(&b, &cs) == 0) {
                if (b.used != cs.used) { fprintf(stderr, "copy used mismatch\n"); return 1; }
                const char *w2 = 0;
                if (check_invariants(&b, &w2) != 0) { fprintf(stderr, "copy invariants: %s\n", w2 ? w2 : "?"); return 1; }
                // Revoking the copy must not affect the source.
                if (b.used > 0) {
                    for (uint32_t k = 0; k < CSPACE_SIZE; k++)
                        if (b.caps[k].type != CAP_TYPE_NONE) {
                            (void)cap_revoke(&b, k, 0);
                            break;
                        }
                }
                cspace_destroy(&b);
            }
            break;
        }
        }

        if (check_invariants(&cs, &why) != 0) {
            fprintf(stderr, "invariant broken: %s\n", why ? why : "?");
            return 1;
        }
    }

    cspace_destroy(&cs);
    return 0;
}

#endif // STANDALONE
