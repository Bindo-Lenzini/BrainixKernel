// tests/sbuf_test.c
//
// Host harness for the Stage 6 shared zero-copy buffer subsystem (src/sbuf.c,
// src/cap.c). Exercises the CAP_TYPE_SBUF capability gate (bounds, rights,
// type, lifetime), the ref-counted buffer lifetime (free only at the last
// reference), the revoke/teardown hooks (SYS_SBUF_DESTROY / purge-slot /
// purge-cspace unmap every mapping and drop refs so no mapped buffer
// outlives its owner), the no-derive property of an SBUF capability, and a
// multi-threaded concurrent create/map/unmap/destroy stress.
//
// Built with -DSBUF_HOST_TEST (host heap for the buffer pages, no-op MMU map)
// and -DSTANDALONE. Uses -fsanitize=address,undefined so a dangling buffer or
// a use-after-free in the gate/lifetime logic is caught.

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

#include "cap.h"
#include "sbuf.h"

#define TEST_VA   0x0000000040000000ULL
#define TEST_ASID 1
#define TEST_AS   0x0000000080000000ULL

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

static int64_t access_ok(cspace_t *cs, uint32_t cap_idx, uint64_t off,
                         uint64_t len, uint32_t right) {
    return sbuf_access(cs, cap_idx, off, len, right);
}

static void test_gate_and_lifetime(void) {
    cspace_t cs;
    cspace_init(&cs);
    sbuf_init();

    // Create a 16 KB buffer.
    uint32_t cap = 0;
    check(sbuf_create(&cs, 16384, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                      &cap) == SBUF_OK, "create buffer");
    check(cap < CSPACE_SIZE, "create returns a valid cap slot");

    // The gate authorizes a window inside [0, range_len).
    int64_t base = access_ok(&cs, cap, 0, 4096, CAP_RIGHT_READ);
    check(base >= 0, "gate authorizes in-range read window");
    check(access_ok(&cs, cap, 0, 4096, CAP_RIGHT_WRITE) == base,
          "gate authorizes in-range write window (same base)");
    check(access_ok(&cs, cap, 4096, 8192, CAP_RIGHT_READ) == base + 4096,
          "gate base advances by offset");

    // Bounds: offset+len must lie inside range_len (overflow-safe).
    check(access_ok(&cs, cap, 16384, 1, CAP_RIGHT_READ) < 0,
          "gate rejects offset == range_len");
    check(access_ok(&cs, cap, 16384 - 1, 2, CAP_RIGHT_READ) < 0,
          "gate rejects window past range_len");
    check(access_ok(&cs, cap, 0, 16384 + 1, CAP_RIGHT_READ) < 0,
          "gate rejects len past range_len");
    check(access_ok(&cs, cap, 0, 0, CAP_RIGHT_READ) < 0,
          "gate rejects zero-length window");
    // Overflow: offset near UINT64_MAX must not wrap into a valid window.
    check(access_ok(&cs, cap, UINT64_MAX - 4096, 4096, CAP_RIGHT_READ) < 0,
          "gate rejects offset+len wrap");
    check(access_ok(&cs, cap, UINT64_MAX, 1, CAP_RIGHT_READ) < 0,
          "gate rejects offset at UINT64_MAX");

    // Rights: only READ/WRITE are valid; a missing right is denied.
    check(access_ok(&cs, cap, 0, 4096, CAP_RIGHT_DELEGATE) < 0,
          "gate rejects DELEGATE access right");
    check(access_ok(&cs, cap, 0, 4096, CAP_RIGHT_READ | CAP_RIGHT_WRITE) == base,
          "gate authorizes READ|WRITE window");

    // The buffer is not derivable (no CAP_RIGHT_DERIVE in the minted rights).
    uint32_t child = 0;
    check(cap_derive(&cs, cap, CAP_RIGHT_READ, &child) != 0,
          "SBUF capability cannot be derived");
    check(cap_lookup(&cs, cap, &(cap_t){0}) == 0, "SBUF capability stays live");

    // Map/unmap refcount: free only at the last reference.
    uint64_t out_va = 0;
    check(sbuf_map(&cs, cap, TEST_VA, 0, 4096, CAP_RIGHT_READ,
                   TEST_AS, TEST_ASID, &out_va) == SBUF_OK,
          "map 4 KB window");
    check(out_va == TEST_VA, "map returns the requested VA");
    uint64_t out_va2 = 0;
    check(sbuf_map(&cs, cap, TEST_VA + 0x10000, 4096, 4096, CAP_RIGHT_READ,
                   TEST_AS, TEST_ASID, &out_va2) == SBUF_OK,
          "map a second window");
    check(sbuf_unmap(&cs, TEST_VA) == SBUF_OK, "unmap first window");
    check(sbuf_unmap(&cs, TEST_VA + 0x10000) == SBUF_OK, "unmap second window");
    check(sbuf_unmap(&cs, TEST_VA) == SBUF_ENOENT, "unmap unknown VA rejected");

    // Misaligned window is rejected.
    check(sbuf_map(&cs, cap, TEST_VA, 1, 4096, CAP_RIGHT_READ,
                   TEST_AS, TEST_ASID, &out_va) == SBUF_EINVAL,
          "map rejects misaligned offset");
    check(sbuf_map(&cs, cap, TEST_VA + 1, 0, 4096, CAP_RIGHT_READ,
                   TEST_AS, TEST_ASID, &out_va) == SBUF_EINVAL,
          "map rejects misaligned VA");

    // Destroy (the minted capability always carries REVOKE) tears the buffer
    // down; a destroyed cap is dead so the gate denies any further access.
    uint32_t cap_rw = 0;
    check(sbuf_create(&cs, 4096, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                      &cap_rw) == SBUF_OK, "create second buffer");
    check(sbuf_destroy(&cs, cap_rw) == SBUF_OK, "destroy second buffer");
    check(access_ok(&cs, cap_rw, 0, 4096, CAP_RIGHT_READ) < 0,
          "gate denies access after destroy (cap revoked)");

    // A read-only buffer denies WRITE but the owner can still destroy it.
    uint32_t cap_ro = 0;
    check(sbuf_create(&cs, 4096, CAP_RIGHT_READ, &cap_ro) == SBUF_OK,
          "create read-only buffer");
    check(access_ok(&cs, cap_ro, 0, 4096, CAP_RIGHT_WRITE) < 0,
          "read-only buffer denies WRITE access");
    check(sbuf_destroy(&cs, cap_ro) == SBUF_OK,
          "owner can destroy a read-only buffer (REVOKE present)");

    // Teardown (service death / task destroy) = cap_revoke_all then
    // sbuf_purge_cspace: every owned buffer is torn down and its capability
    // slots are dead afterwards.
    uint32_t cap3 = 0;
    check(sbuf_create(&cs, 4096, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                      &cap3) == SBUF_OK, "create third buffer");
    uint64_t out_va3 = 0;
    check(sbuf_map(&cs, cap3, TEST_VA, 0, 4096, CAP_RIGHT_READ,
                   TEST_AS, TEST_ASID, &out_va3) == SBUF_OK,
          "map third buffer");
    cap_revoke_all(&cs);          // whole-CSpace revoke (teardown)
    sbuf_purge_cspace(&cs);       // free the buffer's pages, drop refs
    check(access_ok(&cs, cap3, 0, 4096, CAP_RIGHT_READ) < 0,
          "gate denies access after teardown");
    cap_t c;
    check(cap_lookup(&cs, cap3, &c) != 0 || c.type != CAP_TYPE_SBUF,
          "teardown invalidates owned SBUF capabilities");
    check(cap_lookup(&cs, cap, &c) != 0 || c.type != CAP_TYPE_SBUF,
          "teardown invalidates every owned SBUF capability");

    cspace_destroy(&cs);
}

// Mirror exactly what sys_cap_revoke / sys_cap_delete do for a CAP_TYPE_SBUF:
// cap_lookup captures the buffer base (object_ptr) *before* cap_revoke frees
// the slot, then sbuf_purge_slot tears the buffer down. Regression for the bug
// where sbuf_purge_slot re-looked-up the cap *after* the revoke (slot already
// freed), so the buffer's pages were never freed.
static void test_single_cap_revoke(void) {
    cspace_t cs;
    cspace_init(&cs);
    sbuf_init();

    uint32_t cap = 0;
    check(sbuf_create(&cs, 8192, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                      &cap) == SBUF_OK, "create buffer for single revoke");
    uint64_t out_va = 0;
    check(sbuf_map(&cs, cap, TEST_VA, 0, 4096, CAP_RIGHT_READ,
                   TEST_AS, TEST_ASID, &out_va) == SBUF_OK,
          "map before single revoke");

    // sys_cap_revoke path: capture object_ptr, then revoke (frees the slot),
    // then sbuf_purge_slot tears down the buffer.
    cap_t c;
    check(cap_lookup(&cs, cap, &c) == 0, "capture cap before revoke");
    uint64_t base_pa = c.object_ptr;
    check(cap_revoke(&cs, cap, CAP_RIGHT_REVOKE) == 0,
          "cap_revoke frees the SBUF capability slot");
    sbuf_purge_slot(&cs, base_pa);   // sys_cap_revoke calls this after revoke

    // The cap slot is dead and the buffer's mapping was unmapped + freed.
    check(access_ok(&cs, cap, 0, 4096, CAP_RIGHT_READ) < 0,
          "gate denies access after single-cap revoke");
    check(cap_lookup(&cs, cap, &c) != 0,
          "revoked SBUF capability slot is dead");
    check(sbuf_unmap(&cs, TEST_VA) == SBUF_ENOENT,
          "single revoke unmapped the buffer window");

    cspace_destroy(&cs);
}

static void test_cross_cspace(void) {
    cspace_t a, b;
    cspace_init(&a);
    cspace_init(&b);
    sbuf_init();

    uint32_t cap = 0;
    check(sbuf_create(&a, 4096, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                      &cap) == SBUF_OK, "create buffer in cspace A");

    // A buffer owned by A cannot be mapped or destroyed by B (owner check).
    uint64_t out_va = 0;
    check(sbuf_map(&b, cap, TEST_VA, 0, 4096, CAP_RIGHT_READ,
                   TEST_AS, TEST_ASID, &out_va) == SBUF_ENOENT,
          "non-owner cannot map another CSpace's buffer");
    check(sbuf_destroy(&b, cap) == SBUF_ENOENT,
          "non-owner cannot destroy another CSpace's buffer");

    // A can map and destroy its own.
    check(sbuf_map(&a, cap, TEST_VA, 0, 4096, CAP_RIGHT_READ,
                   TEST_AS, TEST_ASID, &out_va) == SBUF_OK,
          "owner can map its own buffer");
    check(sbuf_destroy(&a, cap) == SBUF_OK, "owner can destroy its own buffer");

    cspace_destroy(&a);
    cspace_destroy(&b);
}

// Concurrent stress: separate CSpaces each create/map/unmap/destroy buffers,
// and periodically purge, while other threads exercise gates. ASan/UBSan catch
// any cross-thread lifetime bug (dangling buffer, use-after-free, lost ref).
typedef struct {
    int id;
    int iters;
} stress_args_t;

static void *stress_thread(void *arg) {
    stress_args_t *a = (stress_args_t *)arg;
    cspace_t cs;
    cspace_init(&cs);
    for (int i = 0; i < a->iters; i++) {
        uint32_t cap = 0;
        if (sbuf_create(&cs, 4096 + (uint64_t)(i % 4) * 4096,
                        CAP_RIGHT_READ | CAP_RIGHT_WRITE, &cap) == SBUF_OK) {
            uint64_t out_va = 0;
            if (sbuf_map(&cs, cap, TEST_VA, 0, 4096, CAP_RIGHT_READ,
                         TEST_AS, TEST_ASID, &out_va) == SBUF_OK)
                sbuf_unmap(&cs, TEST_VA);
            int64_t b = sbuf_access(&cs, cap, 0, 4096, CAP_RIGHT_READ);
            (void)b;
            sbuf_destroy(&cs, cap);
        }
    }
    sbuf_purge_cspace(&cs);
    cspace_destroy(&cs);
    return NULL;
}

static void test_concurrent_stress(void) {
    enum { N = 8, ITERS = 4000 };
    pthread_t th[N];
    stress_args_t args[N];
    for (int i = 0; i < N; i++) {
        args[i].id = i;
        args[i].iters = ITERS;
        pthread_create(&th[i], NULL, stress_thread, &args[i]);
    }
    for (int i = 0; i < N; i++)
        pthread_join(th[i], NULL);
    check(1, "concurrent sbuf stress (8 threads x 4000 iters)");
}

int main(void) {
    sbuf_init();
    test_gate_and_lifetime();
    test_single_cap_revoke();
    test_cross_cspace();
    test_concurrent_stress();

    if (g_failures == 0) {
        printf("SBUF_TEST_OK\n");
        return 0;
    }
    printf("SBUF_TEST_FAIL (%d)\n", g_failures);
    return 1;
}

#else  // !STANDALONE -> libFuzzer

// libFuzzer: churn shared buffers (create/map/unmap/access/destroy/purge) with
// randomized lengths, offsets and rights. ASan/UBSan catch any lifetime bug
// (dangling buffer, use-after-free, lost ref, out-of-bounds gate).
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0) return 0;
    cspace_t cs;
    cspace_init(&cs);
    sbuf_init();

    size_t pos = 0;
    // A handful of ops per input, driven by the fuzzer bytes.
    for (int op = 0; op < 8 && pos < size; op++) {
        uint8_t cmd = data[pos++];
        switch (cmd & 7) {
        case 0: {   // create
            uint64_t len = 4096 + (uint64_t)(data[pos % size] & 0x3F) * 4096;
            uint32_t rights = (data[pos % size] & 1) ? CAP_RIGHT_READ
                                                     : CAP_RIGHT_READ | CAP_RIGHT_WRITE;
            uint32_t cap = 0;
            sbuf_create(&cs, len, rights, &cap);
            break;
        }
        case 1: {   // map/unmap a window of a random slot
            uint32_t cap = data[pos % size] % CSPACE_SIZE;
            uint64_t off = (uint64_t)(data[pos % size] & 0xF) * 4096;
            uint64_t len = 4096;
            uint64_t out_va = 0;
            if (sbuf_map(&cs, cap, TEST_VA, off, len, CAP_RIGHT_READ,
                         TEST_AS, TEST_ASID, &out_va) == SBUF_OK)
                sbuf_unmap(&cs, TEST_VA);
            break;
        }
        case 2: {   // access a random window (gate)
            uint32_t cap = data[pos % size] % CSPACE_SIZE;
            uint64_t off = (uint64_t)(data[pos % size] & 0xFF) * 4096;
            uint64_t len = (uint64_t)(data[(pos + 1) % size] & 0x3F) * 4096;
            sbuf_access(&cs, cap, off, len, CAP_RIGHT_READ);
            break;
        }
        case 3: {   // destroy a random slot
            uint32_t cap = data[pos % size] % CSPACE_SIZE;
            sbuf_destroy(&cs, cap);
            break;
        }
        case 4:     // unmap a (likely bogus) VA
            sbuf_unmap(&cs, (uint64_t)(data[pos % size] & 0x3) * TEST_VA);
            break;
        case 5:     // whole-CSpace teardown mid-flight
            cap_revoke_all(&cs);
            sbuf_purge_cspace(&cs);
            cspace_destroy(&cs);
            cspace_init(&cs);
            break;
        default:    // access with WRITE / bogus rights
            sbuf_access(&cs, data[pos % size] % CSPACE_SIZE, 0, 4096,
                        CAP_RIGHT_WRITE);
            break;
        }
        pos++;
    }
    cap_revoke_all(&cs);
    sbuf_purge_cspace(&cs);
    cspace_destroy(&cs);
    return 0;
}

#endif // STANDALONE
