#include <stdint.h>
#include "dtb.h"
#include "mmu.h"
#include "smp.h"

#define PSCI_CPU_ON_AARCH64 0xC4000003u
#define SMP_CPU_OFFLINE 0u
#define SMP_CPU_STARTING 1u
#define SMP_CPU_PARKED 2u

extern volatile uint32_t smp_boot_status_kva[SMP_MAX_CPUS];
extern char smp_secondary_entry_kva;
extern char exception_vectors;
extern void uart_puts(const char *s);
extern void uart_putu(uint64_t value);
extern void uart_puthex(uint64_t value);
extern void kernel_secondary_cpu_init(void);

static volatile uint32_t *boot_status_va(void) {
    return smp_boot_status_kva;
}

static uint64_t current_cpu_id(void) {
    uint64_t mpidr;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    return mpidr & 0xFFu;
}

void smp_secondary_main(uint64_t cpu_id) {
    if (cpu_id >= SMP_MAX_CPUS) {
        for (;;) __asm__ volatile("wfe");
    }

    uint64_t vectors = (uint64_t)(uintptr_t)&exception_vectors;
    __asm__ volatile("msr vbar_el1, %0\n\tisb"
                     :: "r"(vectors) : "memory");

    mmu_init_secondary();
    kernel_secondary_cpu_init();

    volatile uint32_t *status = boot_status_va();
    __atomic_store_n(&status[cpu_id], SMP_CPU_PARKED, __ATOMIC_RELEASE);
    for (;;) __asm__ volatile("wfe" ::: "memory");
}

static int64_t psci_cpu_on(dtb_psci_method_t method, uint64_t cpu_id) {
    register uint64_t x0 __asm__("x0") = PSCI_CPU_ON_AARCH64;
    register uint64_t x1 __asm__("x1") = cpu_id;
    register uint64_t x2 __asm__("x2") =
        (uint64_t)(uintptr_t)&smp_secondary_entry_kva - KERNEL_VA_OFFSET;
    register uint64_t x3 __asm__("x3") = cpu_id;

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

static int wait_until_parked(volatile uint32_t *status, uint32_t cpu_id) {
    uint64_t frequency;
    uint64_t start;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(start));

    uint64_t timeout = frequency ? frequency : 100000000ull;
    for (;;) {
        if (__atomic_load_n(&status[cpu_id], __ATOMIC_ACQUIRE) ==
            SMP_CPU_PARKED) {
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
    volatile uint32_t *status = boot_status_va();
    for (uint32_t i = 0; i < SMP_MAX_CPUS; i++) {
        __atomic_store_n(&status[i], SMP_CPU_OFFLINE, __ATOMIC_RELAXED);
    }

    uint64_t primary_id = current_cpu_id();
    if (primary_id >= SMP_MAX_CPUS) {
        uart_puts("[smp] boot CPU affinity ID is outside supported range\n");
        return 0;
    }
    __atomic_store_n(&status[primary_id], SMP_CPU_PARKED, __ATOMIC_RELEASE);

    dtb_psci_method_t method;
    if (!dtb_get_psci_method(&method)) {
        uart_puts("[smp] no supported PSCI conduit in device tree\n");
        return 1;
    }

    uint64_t cpu_ids[DTB_MAX_CPUS];
    int cpu_count = dtb_get_cpu_ids(cpu_ids, DTB_MAX_CPUS);
    if (cpu_count <= 0) {
        uart_puts("[smp] no valid CPU topology in device tree\n");
        return 1;
    }

    uart_puts("[smp] PSCI conduit=");
    uart_puts(method == DTB_PSCI_HVC ? "HVC\n" : "SMC\n");

    for (int i = 0; i < cpu_count; i++) {
        uint64_t cpu_id = cpu_ids[i];
        if (cpu_id == primary_id) continue;
        if (cpu_id >= SMP_MAX_CPUS) {
            uart_puts("[smp] skipping unsupported affinity ID ");
            uart_putu(cpu_id);
            uart_puts("\n");
            continue;
        }

        __atomic_store_n(&status[cpu_id], SMP_CPU_STARTING,
                         __ATOMIC_RELEASE);
        int64_t result = psci_cpu_on(method, cpu_id);
        if (result != 0) {
            __atomic_store_n(&status[cpu_id], SMP_CPU_OFFLINE,
                             __ATOMIC_RELEASE);
            uart_puts("[smp] PSCI CPU_ON failed for CPU ");
            uart_putu(cpu_id);
            uart_puts(" with result ");
            uart_puthex((uint64_t)result);
            uart_puts("\n");
            continue;
        }

        if (!wait_until_parked(status, (uint32_t)cpu_id)) {
            uart_puts("[smp] timed out waiting for CPU ");
            uart_putu(cpu_id);
            uart_puts(" to park\n");
        }
    }

    uint32_t parked = 0;
    for (uint32_t i = 0; i < SMP_MAX_CPUS; i++) {
        if (__atomic_load_n(&status[i], __ATOMIC_ACQUIRE) ==
            SMP_CPU_PARKED) {
            parked++;
        }
    }
    return (int)parked;
}
