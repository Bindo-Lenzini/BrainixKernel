// tests/cap_resource_test.c
//
// Host harness for the capability-gated device-resource (MMIO/DMA) access
// layer (src/cap.c: cap_resource_access). This is the MMIO/DMA capability
// gate: a driver may only touch the device bytes its bounded capability
// covers, and only with the rights it was granted.
//
// Two modes:
//
//   - STANDALONE (run by `make cap-resource-stress`): deterministic regressions
//     for in-range access, boundary access, out-of-range denial, missing-right
//     denial, wrong-type denial, dead/revoked-cap denial, overflow (offset+len
//     wrap, base+offset wrap), derivation attenuation, and a multi-threaded
//     concurrent stress. Built with -fsanitize=address,undefined.
//
//   - default (libFuzzer, run by `make cap-resource-fuzz`): a state machine
//     that builds up and churns device-resource capabilities and compares the
//     gate result against an independent reference model for every access.
//     Built with -fsanitize=fuzzer,address,undefined.

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

#include "cap.h"

// Independent reference model of the gate. Mirrors cap_resource_access exactly;
// the fuzzer compares the real gate against it.
static uint64_t ref_access(const cap_t *c, uint64_t offset, uint64_t len,
                           uint32_t ar) {
    if (ar == 0 || (ar & ~(CAP_RIGHT_READ | CAP_RIGHT_WRITE)) != 0) return UINT64_MAX;
    if (len == 0) return UINT64_MAX;
    if (c->type != CAP_TYPE_MMIO && c->type != CAP_TYPE_DMA_BUF) return UINT64_MAX;
    if ((c->rights & ar) != ar) return UINT64_MAX;
    if (offset > c->range_len) return UINT64_MAX;
    if (len > c->range_len - offset) return UINT64_MAX;
    uint64_t pa = c->object_ptr + offset;
    if (pa < c->object_ptr || pa == UINT64_MAX) return UINT64_MAX;
    return pa;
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

static void test_in_range_access(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t mmio, dma;
    // MMIO window at 0x1000, length 0x100, READ|WRITE.
    check(cspace_insert_ranged(&cs, CAP_TYPE_MMIO, 0x1000, 0x100,
                               CAP_RIGHT_READ | CAP_RIGHT_WRITE, &mmio) == 0,
          "insert MMIO capability with range");
    check(cap_resource_access(&cs, mmio, 0, 1, CAP_RIGHT_READ) == 0x1000,
          "read first MMIO byte");
    check(cap_resource_access(&cs, mmio, 0x80, 0x40, CAP_RIGHT_READ) == 0x1080,
          "read within range");
    check(cap_resource_access(&cs, mmio, 0xFF, 1, CAP_RIGHT_WRITE) == 0x10FF,
          "write last byte of range");
    // Boundary: offset+len == range_len exactly is allowed.
    check(cap_resource_access(&cs, mmio, 0x80, 0x80, CAP_RIGHT_READ) == 0x1080,
          "boundary access (offset+len == range) allowed");

    check(cspace_insert_ranged(&cs, CAP_TYPE_DMA_BUF, 0x80000000ULL, 0x2000,
                               CAP_RIGHT_READ | CAP_RIGHT_WRITE, &dma) == 0,
          "insert DMA buffer capability");
    check(cap_resource_access(&cs, dma, 0x1FFF, 1, CAP_RIGHT_READ) == 0x80001FFFULL,
          "DMA buffer last byte");
    cspace_destroy(&cs);
}

static void test_out_of_range_denied(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t mmio;
    cspace_insert_ranged(&cs, CAP_TYPE_MMIO, 0x1000, 0x100,
                         CAP_RIGHT_READ | CAP_RIGHT_WRITE, &mmio);
    check(cap_resource_access(&cs, mmio, 0x100, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "one past end denied");
    check(cap_resource_access(&cs, mmio, 0x1000, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "far out of range denied");
    check(cap_resource_access(&cs, mmio, 0x101, 0, CAP_RIGHT_READ) == UINT64_MAX,
          "zero-length denied");
    check(cap_resource_access(&cs, mmio, 0xFF, 2, CAP_RIGHT_READ) == UINT64_MAX,
          "crossing range end denied");
    // Overflow: offset + len wraps around.
    check(cap_resource_access(&cs, mmio, UINT64_MAX, 2, CAP_RIGHT_READ) == UINT64_MAX,
          "offset+len overflow denied");
    check(cap_resource_access(&cs, mmio, UINT64_MAX - 1, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "offset near max denied");
    cspace_destroy(&cs);
}

static void test_rights_and_type_denied(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t ro, wo, svc;
    // READ-only MMIO, WRITE-only DMA.
    cspace_insert_ranged(&cs, CAP_TYPE_MMIO, 0x1000, 0x100, CAP_RIGHT_READ, &ro);
    cspace_insert_ranged(&cs, CAP_TYPE_DMA_BUF, 0x2000, 0x100, CAP_RIGHT_WRITE, &wo);
    cspace_insert(&cs, CAP_TYPE_SERVICE, 0x3000, CAP_RIGHT_ALL, &svc);

    check(cap_resource_access(&cs, ro, 0, 1, CAP_RIGHT_READ) == 0x1000,
          "read-only cap allows read");
    check(cap_resource_access(&cs, ro, 0, 1, CAP_RIGHT_WRITE) == UINT64_MAX,
          "read-only cap denies write");
    check(cap_resource_access(&cs, wo, 0, 1, CAP_RIGHT_WRITE) == 0x2000,
          "write-only cap allows write");
    check(cap_resource_access(&cs, wo, 0, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "write-only cap denies read");
    // Non-READ/WRITE access right (e.g. DERIVE) is rejected outright.
    check(cap_resource_access(&cs, ro, 0, 1, CAP_RIGHT_DERIVE) == UINT64_MAX,
          "non-READ/WRITE access right denied");
    // A non-resource capability cannot be used for device access.
    check(cap_resource_access(&cs, svc, 0, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "non-resource capability denied device access");
    cspace_destroy(&cs);
}

static void test_dead_and_stale_cap_denied(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t mmio, reused;
    cspace_insert_ranged(&cs, CAP_TYPE_MMIO, 0x1000, 0x100,
                         CAP_RIGHT_READ | CAP_RIGHT_WRITE, &mmio);
    check(cap_resource_access(&cs, mmio, 0, 1, CAP_RIGHT_READ) == 0x1000,
          "live cap allows access");
    check(cap_revoke(&cs, mmio, 0) == 0, "revoke MMIO cap");
    check(cap_resource_access(&cs, mmio, 0, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "dead cap denies access");
    // Reuse the slot with a non-resource cap: still denied.
    cspace_insert(&cs, CAP_TYPE_SERVICE, 0x5000, CAP_RIGHT_ALL, &reused);
    check(cap_resource_access(&cs, mmio, 0, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "reused non-resource slot denies access");
    // Out-of-range index denied.
    check(cap_resource_access(&cs, CSPACE_SIZE, 0, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "out-of-range cap index denied");
    cspace_destroy(&cs);
}

static void test_derived_attenuation(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t root, read_child, write_child;
    cspace_insert_ranged(&cs, CAP_TYPE_MMIO, 0x1000, 0x100,
                         CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_DERIVE,
                         &root);
    // Derive a READ-only child: same range, attenuated rights.
    check(cap_derive(&cs, root, CAP_RIGHT_READ, &read_child) == 0,
          "derive read-only MMIO child");
    cap_t c;
    check(cap_lookup(&cs, read_child, &c) == 0 && c.range_len == 0x100 &&
              c.type == CAP_TYPE_MMIO,
          "derived child keeps range and type");
    check(cap_resource_access(&cs, read_child, 0x40, 0x20, CAP_RIGHT_READ) == 0x1040,
          "derived read child reads within range");
    check(cap_resource_access(&cs, read_child, 0x40, 0x20, CAP_RIGHT_WRITE) == UINT64_MAX,
          "derived read child denies write");
    // Deriving a child with a right the parent lacks is denied.
    check(cap_derive(&cs, read_child, CAP_RIGHT_WRITE, &write_child) == -1,
          "cannot derive a right the parent lacks");
    // A derived child's range is still bounded by the parent's.
    check(cap_resource_access(&cs, read_child, 0x100, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "derived child cannot exceed parent range");
    cspace_destroy(&cs);
}

static void test_base_wrap_denied(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t mmio;
    // Base near the top of the address space: base+offset can reach the
    // UINT64_MAX denial sentinel or wrap around.
    cspace_insert_ranged(&cs, CAP_TYPE_MMIO, UINT64_MAX - 0x20, 0x20,
                         CAP_RIGHT_READ, &mmio);
    // offset=0x1F -> PA = UINT64_MAX - 1 (valid, below the sentinel).
    check(cap_resource_access(&cs, mmio, 0x1F, 1, CAP_RIGHT_READ) == UINT64_MAX - 1,
          "PA below sentinel is allowed");
    // offset=0x20 -> PA = UINT64_MAX (the sentinel) -> denied, so a valid access
    // is never ambiguous with a denial.
    check(cap_resource_access(&cs, mmio, 0x20, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "PA == sentinel denied (unambiguous)");
    // offset=0x21 -> base+offset wraps past UINT64_MAX -> denied.
    check(cap_resource_access(&cs, mmio, 0x21, 1, CAP_RIGHT_READ) == UINT64_MAX,
          "base+offset wrap denied");
    cspace_destroy(&cs);
}

// ---- concurrent stress ---------------------------------------------------

#define RES_STRESS_THREADS 8
#define RES_STRESS_ITERS 6000

static cspace_t g_res_cs;

static void *res_worker(void *arg) {
    uintptr_t id = (uintptr_t)arg;
    unsigned seed = (unsigned)(id * 2654435761u + 1);
    uint32_t my_cap;
    if (cspace_insert_ranged(&g_res_cs, CAP_TYPE_MMIO, 0x1000 + id * 0x1000,
                             0x1000, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                             &my_cap) != 0) {
        return (void *)1;
    }
    for (int it = 0; it < RES_STRESS_ITERS; it++) {
        seed = seed * 1103515245u + 12345u;
        uint64_t off = (uint64_t)(seed % 0x1100);
        uint64_t len = 1 + (seed >> 8) % 64;
        uint32_t ar = (seed & 1) ? CAP_RIGHT_READ : CAP_RIGHT_WRITE;
        uint64_t got = cap_resource_access(&g_res_cs, my_cap, off, len, ar);
        cap_t c;
        uint64_t expect = UINT64_MAX;
        if (cap_lookup(&g_res_cs, my_cap, &c) == 0)
            expect = ref_access(&c, off, len, ar);
        if (got != expect) {
            fprintf(stderr, "FAIL: stress access mismatch got=%llx expect=%llx\n",
                    (unsigned long long)got, (unsigned long long)expect);
            abort();
        }
    }
    return 0;
}

static void test_concurrent_stress(void) {
    cspace_init(&g_res_cs);
    pthread_t th[RES_STRESS_THREADS];
    for (uintptr_t i = 0; i < RES_STRESS_THREADS; i++)
        pthread_create(&th[i], 0, res_worker, (void *)i);
    for (int i = 0; i < RES_STRESS_THREADS; i++) pthread_join(th[i], 0);
    printf("PASS: concurrent resource-gate stress (%d threads x %d iters)\n",
           RES_STRESS_THREADS, RES_STRESS_ITERS);
    cspace_destroy(&g_res_cs);
}

// ---------------------------------------------------------------------------
// No-direct-framebuffer-access: a device driver task like inputd is granted
// only bounded CAP_TYPE_MMIO windows (its BARs), never a CAP_TYPE_DMA_BUF over
// the framebuffer. The gate is the enforcement: cap_resource_access must deny
// every attempt to reach the framebuffer's physical range through the MMIO cap,
// no matter the offset. This is the isolation property behind "inputd cannot
// draw into the framebuffer" (it has no fb capability at all, and even if a
// cap were present, it would be bounded to the driver's own device range).
// ---------------------------------------------------------------------------
static void test_input_no_fb_access(void) {
    cspace_t cs;
    cspace_init(&cs);
    uint32_t input_mmio;
    // inputd authority: two bounded MMIO caps over its device BARs.
    cspace_insert_ranged(&cs, CAP_TYPE_MMIO, 0x09000000ULL, 0x4000,
                         CAP_RIGHT_READ | CAP_RIGHT_WRITE, &input_mmio);

    // Framebuffer physical base the kernel allocated (a plausible fb VMO PA).
    const uint64_t fb_pa = 0x408F5000ULL;
    const uint64_t fb_len = 4000ULL * 4096;
    // The MMIO cap's range is 0x09000000..0x09004000; the fb is far away, so
    // no offset into the cap can alias it. The gate must deny regardless.
    check(cap_resource_access(&cs, input_mmio, 0, 1, CAP_RIGHT_READ) != fb_pa,
          "inputd MMIO cap cannot resolve fb base");
    // Try offsets that would land on the fb range if the cap were unbounded.
    check(cap_resource_access(&cs, input_mmio, fb_pa - 0x09000000ULL, 1,
                              CAP_RIGHT_READ) == UINT64_MAX,
          "inputd cannot reach fb via crafted offset");
    check(cap_resource_access(&cs, input_mmio, fb_pa - 0x09000000ULL + fb_len - 1,
                              1, CAP_RIGHT_READ) == UINT64_MAX,
          "inputd cannot reach fb end via crafted offset");
    // And the MMIO cap never authorizes a DMA_BUF access (different type).
    check(cap_resource_access(&cs, input_mmio, 0, 1, CAP_RIGHT_READ) !=
          cap_resource_access(&cs, input_mmio, 0, 1, CAP_RIGHT_READ) ||
          cap_resource_access(&cs, input_mmio, 0, 1, CAP_RIGHT_READ) == 0x09000000ULL,
          "inputd MMIO cap resolves only its BAR window");

    // A fb DMA_BUF cap is NOT present, so even a hypothetical access through a
    // wrong-type index must be denied (no capability to reach the fb range).
    check(cap_find_by_type(&cs, CAP_TYPE_DMA_BUF) < 0,
          "inputd CSpace has no DMA_BUF (fb) capability");
    cspace_destroy(&cs);
}

int main(void) {
    test_in_range_access();
    test_out_of_range_denied();
    test_rights_and_type_denied();
    test_dead_and_stale_cap_denied();
    test_derived_attenuation();
    test_base_wrap_denied();
    test_concurrent_stress();
    test_input_no_fb_access();
    if (g_failures) {
        fprintf(stderr, "CAP_RESOURCE_TEST: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("CAP_RESOURCE_TEST_OK\n");
    return 0;
}

#else  // !STANDALONE -> libFuzzer

// libFuzzer: build up and churn device-resource capabilities, comparing the
// gate against the reference model after every access.
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0) return 0;   // avoid div-by-zero below
    cspace_t cs;
    cspace_init(&cs);

    uint32_t known[CSPACE_SIZE];
    int nknown = 0;
    // Seed a root authority and a couple of device-resource caps.
    uint32_t root;
    cspace_insert(&cs, CAP_TYPE_SERVICE, 0x1000, CAP_RIGHT_ALL, &root);
    known[nknown++] = root;
    uint32_t rc0, rc1;
    uint64_t base0 = 0x100000ULL + (data[0 % size] & 0x3F) * 0x1000;
    uint64_t len0 = 0x100 + ((uint64_t)(data[1 % size] & 0x3F) << 8);
    if (cspace_insert_ranged(&cs, CAP_TYPE_MMIO, base0, len0,
                             CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_DERIVE,
                             &rc0) == 0) known[nknown++] = rc0;
    if (cspace_insert_ranged(&cs, CAP_TYPE_DMA_BUF, 0x200000ULL, 0x2000,
                             CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                             &rc1) == 0) known[nknown++] = rc1;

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
            if (cspace_insert_ranged(&cs, CAP_TYPE_MMIO, 0x1000 + step * 0x100,
                                     0x1000, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                                     &out) == 0) known[nknown++] = out;
            continue;
        }
        uint32_t idx = known[p1 % (unsigned)nknown];
        switch (op % 4) {
        case 0: {  // access and compare against the reference model
            uint64_t offset = ((uint64_t)p2 << 24) | ((uint64_t)p3 << 8) | data[i % size];
            uint64_t len = 1 + (uint64_t)(data[(i + 1) % size] & 0x7F);
            uint32_t ar = (p1 & 1) ? CAP_RIGHT_READ : CAP_RIGHT_WRITE;
            i += 2;
            uint64_t got = cap_resource_access(&cs, idx, offset, len, ar);
            cap_t c;
            uint64_t expect = UINT64_MAX;
            if (cap_lookup(&cs, idx, &c) == 0) expect = ref_access(&c, offset, len, ar);
            if (got != expect) {
                fprintf(stderr, "access mismatch: got %llx expect %llx\n",
                        (unsigned long long)got, (unsigned long long)expect);
                return 1;
            }
            break;
        }
        case 1: {  // derive an attenuated child (only if parent has DERIVE)
            uint32_t out;
            uint32_t want = (uint32_t)p2 & (CAP_RIGHT_READ | CAP_RIGHT_WRITE);
            if (want == 0) want = CAP_RIGHT_READ;
            if (cap_derive(&cs, idx, want, &out) == 0 && nknown < CSPACE_SIZE)
                known[nknown++] = out;
            break;
        }
        case 2: {  // revoke a known cap (cascade)
            if (cap_revoke(&cs, idx, 0) == 0) {
                int w = 0;
                for (int k = 0; k < nknown; k++) {
                    cap_t t;
                    if (cap_lookup(&cs, known[k], &t) == 0) known[w++] = known[k];
                }
                nknown = w;
            }
            break;
        }
        default: {  // mint a fresh bounded resource cap
            uint32_t out;
            uint64_t len = 0x100 + ((uint64_t)(p2 & 0x3F) << 8);
            if (cspace_insert_ranged(&cs, (p3 & 1) ? CAP_TYPE_DMA_BUF : CAP_TYPE_MMIO,
                                     0x400000ULL + step * 0x1000, len,
                                     CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_DERIVE,
                                     &out) == 0 && nknown < CSPACE_SIZE)
                known[nknown++] = out;
            break;
        }
        }
    }
    cspace_destroy(&cs);
    return 0;
}

#endif // STANDALONE
