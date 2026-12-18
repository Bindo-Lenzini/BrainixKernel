// BrainixKernel — pac.c
//
// Runtime detection helpers for pointer authentication and memory tagging.
// The key installation / SCTLR switch lives in src/pauth.S because it must not
// run through a function prologue that was signed before EnIA was set.

#include "pac.h"
#include "cpu.h"
#include "task.h"

uint64_t g_pac_kernel_key[2] __attribute__((aligned(16)));
int      g_pac_enabled;

// The exception vectors read the per-task key straight out of task_t (offsets
// 0/8) and the current task out of cpu_local_t. Keep the assembly contract
// checked at compile time.
_Static_assert(__builtin_offsetof(task_t, pac_lo) == 0,
               "task_t.pac_lo must stay at offset 0 (exception vectors)");
_Static_assert(__builtin_offsetof(task_t, pac_hi) == 8,
               "task_t.pac_hi must stay at offset 8 (exception vectors)");
_Static_assert(__builtin_offsetof(cpu_local_t, current) == 24,
               "cpu_local_t.current offset is baked into the exception vectors");

static uint64_t read_id_aa64isar1(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(v));
    return v;
}

static uint64_t read_id_aa64pfr1(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(v));
    return v;
}

int pac_supported(void) {
    uint64_t isar1 = read_id_aa64isar1();
    uint32_t apa = (uint32_t)((isar1 >> 4) & 0xF);   // address authentication
    uint32_t api = (uint32_t)((isar1 >> 8) & 0xF);   // generic authentication
    // Linux accepts either field as evidence of pointer authentication: the
    // two describe the PACIA-family and PACGA-family instructions, and CPUs
    // may advertise only one of them (QEMU's `max,pauth=on` sets API only).
    return apa != 0 || api != 0;
}

int pac_enabled(void) {
    return g_pac_enabled;
}

uint32_t mte_supported(void) {
    return (uint32_t)((read_id_aa64pfr1() >> 8) & 0xF);
}

uint32_t pac_hwcap(void) {
    // Linux HWCAP_PACA (1 << 20) and HWCAP_PACG (1 << 21).
    return g_pac_enabled ? ((1u << 20) | (1u << 21)) : 0u;
}

uint32_t mte_hwcap2(void) {
    // Linux HWCAP2_MTE (1 << 18): memory tagging is present. Tag checking is
    // not enabled yet, so this is a capability report, not a promise.
    return mte_supported() ? (1u << 18) : 0u;
}
