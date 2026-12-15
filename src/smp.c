#include <stdint.h>
#include "cpu.h"
#include "dtb.h"
#include "mmu.h"
#include "smp.h"

#define PSCI_CPU_ON_AARCH64 0xC4000003u

extern char smp_secondary_entry_kva;
extern char exception_vectors;
extern void uart_puts(const char *s);
extern void uart_putu(uint64_t value);
extern void uart_puthex(uint64_t value);
extern void kernel_secondary_cpu_init(void);
extern void sched_start(void);

// Secondary CPUs report ONLINE from inside smp_secondary_main(), then wait
// here until the boot CPU has finished printing the SMP status line. This
// keeps early boot output atomic while still letting every AP enter the
// scheduler immediately afterwards.
static volatile int g_sched_release;

#define GICD_BASE (0x08000000ULL + KERNEL_VA_OFFSET)
#define GICD_SGIR ((volatile uint32_t *)(GICD_BASE + 0xF00))
#define GIC_SGI_MAX 15u

void smp_secondary_main(uint32_t logical_id) {
    // Enable FP/SIMD (NEON) access on this AP before it can run fb.c pixel
    // primitives (or any kernel FP instruction).
    cpu_enable_fp();
    if (!cpu_init_secondary(logical_id)) {
        for (;;) __asm__ volatile("wfe");
    }

    cpu_local_t *cpu = cpu_by_id(logical_id);

    uint64_t vectors = (uint64_t)(uintptr_t)&exception_vectors;
    __asm__ volatile("msr vbar_el1, %0\n\tisb"
                     :: "r"(vectors) : "memory");

    mmu_init_secondary();
    kernel_secondary_cpu_init();

    __atomic_store_n(&cpu->state, CPU_STATE_ONLINE, __ATOMIC_RELEASE);

    // Wait for the boot CPU to finish printing and releasing the APs, then
    // enter the same scheduler as CPU0.
    while (!__atomic_load_n(&g_sched_release, __ATOMIC_ACQUIRE))
        __asm__ volatile("wfe" ::: "memory");
    sched_start();

    for (;;) __asm__ volatile("wfe" ::: "memory");
}

static int64_t psci_cpu_on(dtb_psci_method_t method, uint64_t hw_id,
                           uint32_t logical_id) {
    register uint64_t x0 __asm__("x0") = PSCI_CPU_ON_AARCH64;
    register uint64_t x1 __asm__("x1") = hw_id;
    register uint64_t x2 __asm__("x2") =
        (uint64_t)(uintptr_t)&smp_secondary_entry_kva - KERNEL_VA_OFFSET;
    register uint64_t x3 __asm__("x3") = logical_id;

    if (method == DTB_PSCI_HVC) {
        __asm__ volatile("hvc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                         :
                         : "x4", "x5", "x6", "x7", "x8", "x9",
                           "x10", "x11", "x12", "x13", "x14", "x15",
                           "x16", "x17", "memory", "cc");
    } else {
        __asm__ volatile("smc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                         :
                         : "x4", "x5", "x6", "x7", "x8", "x9",
                           "x10", "x11", "x12", "x13", "x14", "x15",
                           "x16", "x17", "memory", "cc");
    }
    return (int64_t)x0;
}

static int wait_until_online(cpu_local_t *cpu) {
    uint64_t frequency;
    uint64_t start;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(start));

    uint64_t timeout = frequency ? frequency : 100000000ull;
    for (;;) {
        if (__atomic_load_n(&cpu->state, __ATOMIC_ACQUIRE) ==
            CPU_STATE_ONLINE) {
            return 1;
        }

        if (frequency) {
            uint64_t now;
            __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
            if (now - start >= timeout) return 0;
        } else if (timeout-- == 0) {
            return 0;
        }
        __asm__ volatile("yield" ::: "memory");
    }
}

int smp_start_secondary_cpus(void) {
    uint32_t count = cpu_count();
    if (count > CPU_MAX_CPUS) count = CPU_MAX_CPUS;

    cpu_local_t *boot = cpu_by_id(0);
    if (boot) {
        __atomic_store_n(&boot->state, CPU_STATE_ONLINE, __ATOMIC_RELEASE);
    }
    for (uint32_t i = 1; i < count; i++) {
        cpu_local_t *cpu = cpu_by_id(i);
        if (cpu) __atomic_store_n(&cpu->state, CPU_STATE_OFFLINE,
                                  __ATOMIC_RELEASE);
    }

    dtb_psci_method_t method;
    if (!dtb_get_psci_method(&method)) {
        uart_puts("[smp] no supported PSCI conduit in device tree\n");
        return 1;
    }

    uart_puts("[smp] PSCI conduit=");
    uart_puts(method == DTB_PSCI_HVC ? "HVC\n" : "SMC\n");

    for (uint32_t i = 1; i < count; i++) {
        cpu_local_t *cpu = cpu_by_id(i);
        if (!cpu) continue;

        __atomic_store_n(&cpu->state, CPU_STATE_STARTING, __ATOMIC_RELEASE);
        int64_t result = psci_cpu_on(method, cpu->hw_id, i);
        if (result != 0) {
            __atomic_store_n(&cpu->state, CPU_STATE_OFFLINE,
                             __ATOMIC_RELEASE);
            uart_puts("[smp] PSCI CPU_ON failed for logical CPU ");
            uart_putu(i);
            uart_puts(" (MPIDR ");
            uart_puthex(cpu->hw_id);
            uart_puts(") with result ");
            uart_puthex((uint64_t)result);
            uart_puts("\n");
            continue;
        }

        if (!wait_until_online(cpu)) {
            uart_puts("[smp] timed out waiting for CPU ");
            uart_putu(i);
            uart_puts(" to come online\n");
        }
    }

    uint32_t online = 0;
    for (uint32_t i = 0; i < count; i++) {
        cpu_local_t *cpu = cpu_by_id(i);
        if (cpu && __atomic_load_n(&cpu->state, __ATOMIC_ACQUIRE) ==
                   CPU_STATE_ONLINE) {
            online++;
        }
    }
    return (int)online;
}

void smp_release_secondaries(void) {
    __atomic_store_n(&g_sched_release, 1, __ATOMIC_RELEASE);
    __asm__ volatile("dsb sy\n\tsev" ::: "memory");
}

// GICv2 SGIR: target-list mode, bits [23:16] select CPU interfaces.
static void gic_send_sgi_mask(uint32_t target_mask, uint32_t sgi) {
    if (!target_mask || sgi > GIC_SGI_MAX) return;
    uint32_t value = ((target_mask & 0xFFu) << 16) | (sgi & 0xFu);
    __asm__ volatile("dsb sy" ::: "memory");
    *GICD_SGIR = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

void smp_send_sgi(uint32_t logical_id, uint32_t sgi) {
    if (logical_id >= cpu_count() || logical_id == cpu_id()) return;

    cpu_local_t *cpu = cpu_by_id(logical_id);
    if (!cpu || __atomic_load_n(&cpu->state, __ATOMIC_ACQUIRE) !=
                CPU_STATE_ONLINE) return;

    // On GICv2 the target-list bit is the CPU interface number, derived from
    // Aff0. CPU_MAX_CPUS is 4 here, so Aff0 always fits the 8-bit list.
    uint32_t aff0 = (uint32_t)(cpu->hw_id & 0xFFu);
    if (aff0 >= 8) return;
    gic_send_sgi_mask(1u << aff0, sgi);
}

void smp_reschedule_others(void) {
    uint32_t self = cpu_id();
    for (uint32_t i = 0; i < cpu_count(); i++) {
        if (i != self) smp_send_sgi(i, SMP_SGI_RESCHEDULE);
    }
}
