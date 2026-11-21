// BrainixKernel — entropy from cycle counter and a running mix.
// User ASLR and the stack canary are keyed from this seed.
// Kernel .text stays at the linked VMA (static -fno-pie image);
// the seed still randomizes heap/stack layout and canaries each boot.

#include "random.h"

static uint64_t g_state;
static uint64_t g_seed;

static uint64_t cntpct(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static uint64_t cntfrq(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static uint64_t mix(uint64_t x) {
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x;
}

void random_init(void) {
    uint64_t t = cntpct();
    uint64_t f = cntfrq();
    uint64_t sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    g_seed  = mix(t ^ mix(f) ^ mix(sp) ^ 0xB4A1D00D5EEDULL);
    g_state = g_seed;
}

uint64_t random_u64(void) {
    g_state = mix(g_state + 0x9E3779B97F4A7C15ULL);
    return g_state;
}

uint64_t kaslr_seed(void) {
    return g_seed;
}
