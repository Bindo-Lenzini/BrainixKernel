// BrainixKernel — cpu.c
//
// Per-CPU bookkeeping. The boot CPU and every AP keep their cpu_local_t in
// TPIDR_EL1, so hot paths (scheduler, IRQ, uaccess) never need MPIDR masking
// or a global array lookup.

#include <stdint.h>
#include <stddef.h>
#include "cpu.h"

#define MPIDR_AFFINITY_AFF0_AFF2 0x0000000000FFFFFFULL
#define MPIDR_AFFINITY_AFF3      0x000000FF00000000ULL

static cpu_local_t g_cpus[CPU_MAX_CPUS];

#ifdef CPU_HOST_TEST
static _Thread_local uint32_t g_test_cpu_id;
static uint32_t g_cpu_count = CPU_MAX_CPUS;
#else
static uint32_t g_cpu_count = 1;
#endif

#ifdef CPU_HOST_TEST
void cpu_test_set_id(uint32_t logical_id) {
    if (logical_id >= CPU_MAX_CPUS) return;
    g_test_cpu_id = logical_id;
    if (g_cpus[logical_id].id == 0) g_cpus[logical_id].id = logical_id;
}
#endif

static uint64_t read_affinity(void) {
#ifdef CPU_HOST_TEST
    return 0;
#else
    uint64_t mpidr;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    // PSCI/DTB use the Aff3:Aff2:Aff1:Aff0 value, without MPIDR.U/MT.
    return ((mpidr & MPIDR_AFFINITY_AFF3) >> 8) |
           (mpidr & MPIDR_AFFINITY_AFF0_AFF2);
#endif
}

static void install_tpidr(cpu_local_t *cpu) {
#ifndef CPU_HOST_TEST
    uint64_t value = (uint64_t)(uintptr_t)cpu;
    __asm__ volatile("msr tpidr_el1, %0\n\tisb"
                     :: "r"(value) : "memory");
#else
    (void)cpu;
#endif
}

void cpu_init(const uint64_t *hw_ids, int count) {
    uint64_t boot_affinity = read_affinity();
    uint64_t ids[CPU_MAX_CPUS];
    uint32_t n = 0;

    // The boot CPU is logical 0. The remaining CPUs keep DTB order.
    ids[n++] = boot_affinity;
    if (hw_ids) {
        for (int i = 0; i < count && n < CPU_MAX_CPUS; i++) {
            if (hw_ids[i] == boot_affinity) continue;
            ids[n++] = hw_ids[i];
        }
    }

    for (uint32_t i = 0; i < CPU_MAX_CPUS; i++) {
        g_cpus[i].id = i;
        g_cpus[i].state = CPU_STATE_OFFLINE;
        g_cpus[i].sched_active = 0;
        g_cpus[i].hw_id = 0;
        g_cpus[i].current = 0;
        g_cpus[i].retired = 0;
        g_cpus[i].idle = 0;
        g_cpus[i].resched_pending = 0;
        g_cpus[i].uaccess.recovery_elr = 0;
        g_cpus[i].uaccess.start = 0;
        g_cpus[i].uaccess.end = 0;
        g_cpus[i].uaccess.active = 0;
    }

    for (uint32_t i = 0; i < n; i++) g_cpus[i].hw_id = ids[i];
    g_cpu_count = n;
    g_cpus[0].state = CPU_STATE_ONLINE;
    install_tpidr(&g_cpus[0]);
}

int cpu_init_secondary(uint32_t logical_id) {
    if (logical_id == 0 || logical_id >= g_cpu_count) return 0;

    cpu_local_t *cpu = &g_cpus[logical_id];
    cpu->current = 0;
    install_tpidr(cpu);
    return 1;
}

cpu_local_t *cpu_local(void) {
#ifdef CPU_HOST_TEST
    uint32_t id = g_test_cpu_id;
    if (id >= CPU_MAX_CPUS) id = 0;
    return &g_cpus[id];
#else
    uint64_t value;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(value));
    cpu_local_t *cpu = (cpu_local_t *)(uintptr_t)value;
    // Before cpu_init() runs (very early boot) there is no per-CPU pointer.
    if (!cpu) cpu = &g_cpus[0];
    return cpu;
#endif
}

cpu_local_t *cpu_by_id(uint32_t logical_id) {
    return logical_id < CPU_MAX_CPUS ? &g_cpus[logical_id] : 0;
}

uint32_t cpu_id(void) {
#ifdef CPU_HOST_TEST
    return g_test_cpu_id < CPU_MAX_CPUS ? g_test_cpu_id : 0;
#else
    return cpu_local()->id;
#endif
}

uint32_t cpu_count(void) {
    return g_cpu_count;
}

uint64_t cpu_hw_id(uint32_t logical_id) {
    cpu_local_t *cpu = cpu_by_id(logical_id);
    return cpu ? cpu->hw_id : 0;
}

uaccess_state_t *uaccess_state(void) {
    return &cpu_local()->uaccess;
}

void uaccess_begin(uint64_t start, uint64_t end, uint64_t recovery_elr) {
    uaccess_state_t *state = uaccess_state();
    state->start = start;
    state->end = end;
    state->recovery_elr = recovery_elr;
    __atomic_store_n(&state->active, 1, __ATOMIC_RELEASE);
}

void uaccess_end(void) {
    uaccess_state_t *state = uaccess_state();
    __atomic_store_n(&state->active, 0, __ATOMIC_RELEASE);
}

// Enable FP/SIMD access at EL0 and EL1 (CPACR_EL1.FPEN = 0b11). Called early
// on the boot CPU and on every secondary CPU, before any kernel code executes
// an FP instruction. Only fb.c uses NEON (SIMD pixel primitives, task context
// only); userland is compiled -mgeneral-regs-only and never touches FP.
// Kernel-only: cpu.c is also compiled for x86 host tests, where CPACR_EL1
// does not exist.
#ifndef CPU_HOST_TEST
void cpu_enable_fp(void) {
    uint64_t cpacr;
    __asm__ volatile("mrs %0, cpacr_el1" : "=r"(cpacr));
    cpacr |= (3ull << 20);          // FPEN: allow FP/SIMD at EL0 and EL1
    __asm__ volatile("msr cpacr_el1, %0" :: "r"(cpacr));
    __asm__ volatile("isb");
}

// Monotonic wall-clock in milliseconds, from CNTPCT_EL0 (the ARM64
// architectural counter) and CNTFRQ_EL0. UI animations (point 4: easing by
// real time, not frame count) use this so their speed is independent of the
// 60Hz GUI timer. Kernel-only (cntpct_el0 does not exist on x86 host tests).
uint64_t now_ms(void) {
    uint64_t freq, cnt;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cnt));
    if (freq == 0) freq = 24000000ull;
    return (cnt * 1000ull) / freq;
}

uint64_t cpu_counter_freq_hz(void) {
    uint64_t freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    return freq == 0 ? 24000000ull : freq;
}

uint64_t now_ns(void) {
    uint64_t freq = cpu_counter_freq_hz();
    uint64_t cnt;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cnt));
    uint64_t sec = cnt / freq;
    uint64_t rem = cnt % freq;
    return sec * 1000000000ull + (rem * 1000000000ull) / freq;
}
#endif
