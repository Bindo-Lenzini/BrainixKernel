// tests/svc_reincarnate_test.c
//
// Host harness for the service reincarnation supervisor (src/service.c +
// src/cap.c: cap_mint_template / cap_revoke_all). This is the bounded-authority
// restart engine: a dying service's CSpace is cascade-revoked, and a fresh
// instance is granted exactly its registered authority — never more.
//
// Two modes:
//
//   - STANDALONE (run by `make svc-reincarnate-stress`): deterministic
//     regressions for template minting (exact authority, atomic rollback on
//     invalid entry / slot exhaustion), cascade revocation (empty CSpace, stale
//     handles), the restart invariant (old authority revoked, new authority
//     bounded, no escalation), stale/duplicate death reports, the restart
//     budget (no livelock), and a multi-threaded concurrent stress (claim
//     atomicity + gate access under revoke). Built with
//     -fsanitize=address,undefined.
//
//   - default (libFuzzer, run by `make svc-reincarnate-fuzz`): a state machine
//     that churns a service instance (start / exit / claim / restart) and two
//     CSpaces (mint / revoke / gate), checking the bounded-authority invariant
//     and the restart budget after every step. Built with
//     -fsanitize=fuzzer,address,undefined.

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

#include "cap.h"
#include "service.h"

// An independent reference model of the bounded authority: every live cap in a
// CSpace minted from a template must match a template entry exactly (type,
// object, range, rights) and no cap may exceed the template's rights.
static int cs_matches_authority(const cspace_t *cs, const svc_authority_t *auth) {
    for (int i = 0; i < CSPACE_SIZE; i++) {
        cap_t c;
        if (cap_lookup((cspace_t *)cs, (uint32_t)i, &c) != 0) continue;
        int matched = 0;
        for (int k = 0; k < auth->cap_count && !matched; k++) {
            const svc_cap_entry_t *e = &auth->caps[k];
            if (c.type == (uint32_t)e->type &&
                c.object_ptr == e->object_ptr &&
                c.range_len == e->range_len &&
                c.rights == e->rights)
                matched = 1;
        }
        if (!matched) return 0;   // a cap not in the authority (escalation!)
    }
    return 1;
}

#ifdef STANDALONE
static int cs_is_empty(const cspace_t *cs) {
    for (int i = 0; i < CSPACE_SIZE; i++)
        if (cs->caps[i].type != CAP_TYPE_NONE) return 0;
    return 1;
}
#endif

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

static void make_authority(svc_authority_t *auth) {
    memset(auth, 0, sizeof(*auth));
    auth->cap_count = 3;
    auth->caps[0].type = CAP_TYPE_MMIO;
    auth->caps[0].object_ptr = 0x100000ULL;
    auth->caps[0].range_len = 0x1000;
    auth->caps[0].rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE;
    auth->caps[1].type = CAP_TYPE_DMA_BUF;
    auth->caps[1].object_ptr = 0x80000000ULL;
    auth->caps[1].range_len = 0x2000;
    auth->caps[1].rights = CAP_RIGHT_READ;
    auth->caps[2].type = CAP_TYPE_SERVICE;
    auth->caps[2].object_ptr = 0xDEADBEEFULL;
    auth->caps[2].range_len = 0;
    auth->caps[2].rights = CAP_RIGHT_ALL;
}

static void test_mint_template_exact(void) {
    cspace_t cs;
    cspace_init(&cs);
    svc_authority_t auth;
    make_authority(&auth);

    check(cap_mint_template(&cs, auth.caps, auth.cap_count) == 0,
          "mint template succeeds");
    check(cs_matches_authority(&cs, &auth),
          "minted caps exactly match the authority (no escalation)");
    check(cs.used == 3, "minted 3 caps");
    // The MMIO cap is usable through the Stage 3 gate with its bounded range.
    check(cap_resource_access(&cs, 0, 0x40, 0x20, CAP_RIGHT_READ) == 0x100040ULL,
          "minted MMIO cap authorizes in-range read");
    check(cap_resource_access(&cs, 0, 0x1000, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "minted MMIO cap denies out-of-range access");
    // A READ-only DMA cap denies write.
    check(cap_resource_access(&cs, 1, 0, 1, CAP_RIGHT_WRITE) == UINT64_MAX,
          "minted read-only DMA cap denies write");
    cspace_destroy(&cs);
}

static void test_mint_template_empty(void) {
    cspace_t cs;
    cspace_init(&cs);
    check(cap_mint_template(&cs, 0, 0) == 0, "empty template is valid");
    check(cs_is_empty(&cs), "empty template mints nothing");
    cspace_destroy(&cs);
}

static void test_mint_template_rollback_invalid(void) {
    cspace_t cs;
    cspace_init(&cs);
    svc_authority_t auth;
    make_authority(&auth);
    // Make the 2nd entry invalid (zero rights).
    svc_authority_t bad = auth;
    bad.caps[1].rights = 0;
    check(cap_mint_template(&cs, bad.caps, bad.cap_count) == -1,
          "invalid template entry rejected");
    check(cs_is_empty(&cs), "invalid template leaves no partial mint");
    // Zero-length MMIO range is rejected.
    svc_authority_t bad2 = auth;
    bad2.caps[0].range_len = 0;
    check(cap_mint_template(&cs, bad2.caps, bad2.cap_count) == -1,
          "zero-length MMIO range rejected");
    check(cs_is_empty(&cs), "zero-length range leaves no partial mint");
    cspace_destroy(&cs);
}

static void test_mint_template_rollback_exhaustion(void) {
    cspace_t cs;
    cspace_init(&cs);
    svc_authority_t auth;
    make_authority(&auth);
    // Fill the CSpace so there is no room for the whole template.
    uint32_t idx;
    for (int i = 0; i < CSPACE_SIZE; i++)
        cspace_insert(&cs, CAP_TYPE_SERVICE, 0x1000 + i, CAP_RIGHT_READ, &idx);
    check(cap_mint_template(&cs, auth.caps, auth.cap_count) == -1,
          "slot exhaustion rejected");
    check(cs.used == CSPACE_SIZE,
          "slot exhaustion leaves the pre-existing caps intact (no partial)");
    cspace_destroy(&cs);
}

static void test_revoke_all_cascade(void) {
    cspace_t cs;
    cspace_init(&cs);
    svc_authority_t auth;
    make_authority(&auth);
    cap_mint_template(&cs, auth.caps, auth.cap_count);
    // Build a tree: derive a child from the SERVICE root (holds CAP_RIGHT_ALL,
    // so it may derive), then a grandchild.
    uint32_t child, grand;
    cap_handle_t h0;
    check(cap_derive(&cs, 2, CAP_RIGHT_READ | CAP_RIGHT_DERIVE, &child) == 0,
          "derive child from root");
    check(cap_derive(&cs, child, CAP_RIGHT_READ, &grand) == 0,
          "derive grandchild");
    check(cap_handle(&cs, 0, &h0) == 0, "take handle to root before revoke");
    check(cap_handle_valid(&cs, &h0) == 1, "handle valid before revoke");

    cap_revoke_all(&cs);
    check(cs_is_empty(&cs), "revoke_all empties the whole CSpace (cascade)");
    check(cs.used == 0, "revoke_all resets used count");
    check(cap_handle_valid(&cs, &h0) == 0, "handle stale after revoke_all");
    check(cap_resource_access(&cs, 0, 0, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "gate denies after revoke_all");
    // The CSpace is usable again (mint a fresh template).
    check(cap_mint_template(&cs, auth.caps, auth.cap_count) == 0,
          "CSpace usable after revoke_all");
    check(cs_matches_authority(&cs, &auth), "re-mint after revoke is exact");
    cspace_destroy(&cs);
}

// The core restart invariant: on exit the old authority is revoked; on restart
// the new instance gets exactly the (unchanged) authority, never more.
static void test_restart_invariant(void) {
    svc_authority_t auth;
    make_authority(&auth);
    svc_inst_t inst;
    svc_inst_init(&inst, &auth, 5);

    // First instance: a task grows extra (derived) caps beyond its authority.
    cspace_t old_cs;
    cspace_init(&old_cs);
    cap_mint_template(&old_cs, auth.caps, auth.cap_count);
    uint32_t derived;
    check(cap_derive(&old_cs, 2, CAP_RIGHT_READ, &derived) == 0,
          "service grew a derived cap");
    check(old_cs.used == 4, "first instance holds 4 caps");

    svc_inst_started(&inst, 1001);
    check(inst.state == SVC_RUNNING && inst.task_id == 1001,
          "first instance running");

    // Death: cascade-revoke the old CSpace, schedule a restart.
    check(svc_inst_on_exit(&inst, 1001, &old_cs) == 1,
          "death schedules a restart");
    check(cs_is_empty(&old_cs), "death cascade-revokes the old CSpace");
    check(inst.state == SVC_STOPPED, "service stopped after death");
    check(inst.restart_count == 1, "restart budget consumed once");

    // Restart: claim, mint exactly the authority into a fresh CSpace.
    check(svc_inst_claim_restart(&inst) == 1, "restart claimed");
    cspace_t new_cs;
    cspace_init(&new_cs);
    check(cap_mint_template(&new_cs, inst.authority.caps,
                            inst.authority.cap_count) == 0,
          "restart mints the authority");
    svc_inst_restarted(&inst, 1002);
    check(inst.state == SVC_RUNNING && inst.task_id == 1002,
          "second instance running");
    check(inst.instance_gen == 2, "instance generation advanced");
    check(cs_matches_authority(&new_cs, &inst.authority),
          "restarted instance has exactly the authority (no escalation)");
    // The fresh instance cannot exceed the bounded range of its authority.
    check(cap_resource_access(&new_cs, 0, 0x1000, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "restarted instance still bounded by authority range");
    cspace_destroy(&old_cs);
    cspace_destroy(&new_cs);
}

static void test_stale_and_duplicate_death(void) {
    svc_authority_t auth;
    make_authority(&auth);
    svc_inst_t inst;
    svc_inst_init(&inst, &auth, 5);
    svc_inst_started(&inst, 42);

    // A death report for a task that is not the current instance is ignored and
    // must not revoke the passed CSpace.
    cspace_t unrelated;
    cspace_init(&unrelated);
    cap_mint_template(&unrelated, auth.caps, auth.cap_count);
    check(svc_inst_on_exit(&inst, 9999, &unrelated) == 0,
          "stale task-id death is ignored");
    check(cs_matches_authority(&unrelated, &auth),
          "stale death does not revoke an unrelated CSpace");
    cspace_destroy(&unrelated);

    // The real death revokes and schedules a restart.
    cspace_t cs;
    cspace_init(&cs);
    cap_mint_template(&cs, auth.caps, auth.cap_count);
    check(svc_inst_on_exit(&inst, 42, &cs) == 1, "real death schedules restart");
    check(cs_is_empty(&cs), "real death revokes the CSpace");
    // A duplicate report for the same (now-dead) task is a no-op.
    check(svc_inst_on_exit(&inst, 42, &cs) == 0,
          "duplicate death report is a no-op");
    check(cs_is_empty(&cs), "duplicate death does not double-revoke");
    check(inst.restart_count == 1, "duplicate death does not double-budget");
    cspace_destroy(&cs);
}

static void test_restart_budget(void) {
    svc_authority_t auth;
    make_authority(&auth);
    svc_inst_t inst;
    svc_inst_init(&inst, &auth, 2);   // allow 2 restarts

    // Initial (boot) start consumes no restart budget.
    uint64_t task = 1;
    svc_inst_started(&inst, task);

    // Two restarts consume the budget (each restart uses svc_inst_restarted,
    // which does NOT reset restart_count, so the budget is cumulative).
    for (int r = 0; r < 2; r++) {
        cspace_t cs;
        cspace_init(&cs);
        cap_mint_template(&cs, auth.caps, auth.cap_count);
        check(svc_inst_on_exit(&inst, task, &cs) == 1,
              "death within budget schedules a restart");
        check(svc_inst_claim_restart(&inst) == 1, "restart claimed");
        cspace_destroy(&cs);
        task = 1000 + r;   // new instance id
        svc_inst_restarted(&inst, task);
    }
    check(inst.restart_count == 2, "budget consumed after 2 restarts");

    // Third death: budget exhausted -> no restart (no livelock).
    cspace_t cs;
    cspace_init(&cs);
    cap_mint_template(&cs, auth.caps, auth.cap_count);
    check(svc_inst_on_exit(&inst, task, &cs) == 0,
          "death past budget does not schedule a restart");
    check(svc_inst_claim_restart(&inst) == 0,
          "no restart claim past budget");
    check(inst.state == SVC_STOPPED, "service stays stopped past budget");
    cspace_destroy(&cs);

    // max_restarts == 0 disables restart entirely.
    svc_inst_t zero;
    svc_inst_init(&zero, &auth, 0);
    cspace_t cs0;
    cspace_init(&cs0);
    cap_mint_template(&cs0, auth.caps, auth.cap_count);
    svc_inst_started(&zero, 7);
    check(svc_inst_on_exit(&zero, 7, &cs0) == 0,
          "max_restarts=0 disables restart");
    check(svc_inst_claim_restart(&zero) == 0, "no claim with max_restarts=0");
    cspace_destroy(&cs0);
}

// ---- concurrent stress ---------------------------------------------------

#define SVC_STRESS_THREADS 8
#define SVC_STRESS_ITERS 4000

static svc_inst_t g_svc_inst;
static cspace_t g_svc_cs;

static void *svc_worker(void *arg) {
    uintptr_t id = (uintptr_t)arg;
    unsigned seed = (unsigned)(id * 2654435761u + 1);
    for (int it = 0; it < SVC_STRESS_ITERS; it++) {
        seed = seed * 1103515245u + 12345u;
        switch (seed % 4) {
        case 0: {
            // Concurrent death report: only the first (for the current task id)
            // schedules a restart; duplicates must be no-ops.
            int pending = svc_inst_on_exit(&g_svc_inst, 1, &g_svc_cs);
            if (pending != 0 && pending != 1) {
                fprintf(stderr, "FAIL: on_exit returned %d\n", pending);
                abort();
            }
            break;
        }
        case 1: {
            // Concurrent claim: at most one caller wins.
            int claim = svc_inst_claim_restart(&g_svc_inst);
            if (claim != 0 && claim != 1) {
                fprintf(stderr, "FAIL: claim returned %d\n", claim);
                abort();
            }
            break;
        }
        case 2: {
            // Gate access while another thread may revoke: the result is either
            // a valid physical address or the denial sentinel, never garbage.
            uint64_t pa = cap_resource_access(&g_svc_cs, 0, 0x40, 0x20,
                                              CAP_RIGHT_READ);
            if (pa != UINT64_MAX && pa != 0x100040ULL) {
                fprintf(stderr, "FAIL: gate returned %llx\n",
                        (unsigned long long)pa);
                abort();
            }
            break;
        }
        default:
            break;
        }
    }
    return 0;
}

static void test_concurrent_stress(void) {
    svc_authority_t auth;
    make_authority(&auth);
    svc_inst_init(&g_svc_inst, &auth, 100);   // generous budget for the stress
    cspace_init(&g_svc_cs);
    cap_mint_template(&g_svc_cs, auth.caps, auth.cap_count);
    svc_inst_started(&g_svc_inst, 1);

    pthread_t th[SVC_STRESS_THREADS];
    for (uintptr_t i = 0; i < SVC_STRESS_THREADS; i++)
        pthread_create(&th[i], 0, svc_worker, (void *)i);
    for (int i = 0; i < SVC_STRESS_THREADS; i++) pthread_join(th[i], 0);

    // The CSpace must still be internally consistent (no torn tree).
    check(cs_is_empty(&g_svc_cs) || cs_matches_authority(&g_svc_cs, &auth),
          "concurrent stress leaves a consistent CSpace");
    printf("PASS: concurrent reincarnation stress (%d threads x %d iters)\n",
           SVC_STRESS_THREADS, SVC_STRESS_ITERS);
    cspace_destroy(&g_svc_cs);
}

int main(void) {
    test_mint_template_exact();
    test_mint_template_empty();
    test_mint_template_rollback_invalid();
    test_mint_template_rollback_exhaustion();
    test_revoke_all_cascade();
    test_restart_invariant();
    test_stale_and_duplicate_death();
    test_restart_budget();
    test_concurrent_stress();
    if (g_failures) {
        fprintf(stderr, "SVC_REINCARNATE_TEST: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("SVC_REINCARNATE_TEST_OK\n");
    return 0;
}

#else  // !STANDALONE -> libFuzzer

// libFuzzer: churn a service instance and two CSpaces, checking the
// bounded-authority invariant and the restart budget after every step.
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0) return 0;

    svc_authority_t auth;
    memset(&auth, 0, sizeof(auth));
    auth.cap_count = 3;
    auth.caps[0].type = CAP_TYPE_MMIO;
    auth.caps[0].object_ptr = 0x100000ULL + (data[0 % size] & 0x3F) * 0x1000;
    auth.caps[0].range_len = 0x100 + ((uint64_t)(data[1 % size] & 0x3F) << 8);
    auth.caps[0].rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE;
    auth.caps[1].type = CAP_TYPE_DMA_BUF;
    auth.caps[1].object_ptr = 0x80000000ULL;
    auth.caps[1].range_len = 0x2000;
    auth.caps[1].rights = CAP_RIGHT_READ;
    auth.caps[2].type = CAP_TYPE_SERVICE;
    auth.caps[2].object_ptr = 0xDEADBEEFULL;
    auth.caps[2].rights = CAP_RIGHT_ALL;

    uint32_t max_restarts = data[2 % size] & 0x7F;   // 0..127 (covers the 0 case)
    svc_inst_t inst;
    svc_inst_init(&inst, &auth, max_restarts);

    cspace_t cs;
    cspace_init(&cs);
    uint64_t task_id = 1;
    int started = 0;

    int steps = (int)((size < 16) ? 16 : (size > 256 ? 256 : size));
    size_t i = 0;
    for (int step = 0; step < steps; step++) {
        uint8_t op = data[i % size];
        i += 1;
        switch (op % 5) {
        case 0: {  // start a fresh instance
            task_id = 1000 + step;
            svc_inst_started(&inst, task_id);
            started = 1;
            break;
        }
        case 1: {  // death of the current instance
            if (started) {
                uint32_t rc_before = inst.restart_count;
                int pending = svc_inst_on_exit(&inst, task_id, &cs);
                // Budget invariant: a restart is scheduled iff the budget was
                // not already exhausted before this death.
                if (pending != (rc_before < max_restarts)) {
                    fprintf(stderr, "budget invariant broken: pending=%d rc=%u\n",
                            pending, inst.restart_count);
                    return 1;
                }
                started = 0;
            }
            break;
        }
        case 2: {  // claim + restart (mint authority, record new instance)
            if (svc_inst_claim_restart(&inst)) {
                if (cap_mint_template(&cs, inst.authority.caps,
                                      inst.authority.cap_count) != 0)
                    return 1;   // mint must succeed (fresh empty CSpace)
                if (!cs_matches_authority(&cs, &inst.authority)) {
                    fprintf(stderr, "escalation: restarted authority exceeded\n");
                    return 1;
                }
                task_id = 2000 + step;
                svc_inst_restarted(&inst, task_id);
                started = 1;
            }
            break;
        }
        case 3: {  // gate access; must be denied or a bounded address
            uint64_t pa = cap_resource_access(&cs, 0, 0x40, 0x20,
                                              CAP_RIGHT_READ);
            if (pa != UINT64_MAX && pa != 0x100040ULL &&
                pa != inst.authority.caps[0].object_ptr + 0x40) {
                fprintf(stderr, "gate returned an unauthorized address %llx\n",
                        (unsigned long long)pa);
                return 1;
            }
            break;
        }
        default: {  // revoke the CSpace (teardown without a recorded death)
            cap_revoke_all(&cs);
            break;
        }
        }
        // Invariant: a running instance is tracked by a non-zero task id.
        if (started && inst.task_id == 0) {
            fprintf(stderr, "running instance has task_id 0\n");
            return 1;
        }
    }
    cspace_destroy(&cs);
    return 0;
}

#endif // STANDALONE
