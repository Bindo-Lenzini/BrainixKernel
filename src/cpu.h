// BrainixKernel — cpu.h
//
// Per-CPU state, addressed through TPIDR_EL1. Logical CPU IDs are dense
// (0..cpu_count()-1) and come from the DTB/PSCI topology; MPIDR values stay
// in hw_id and are used only as PSCI targets / diagnostics.
#ifndef BRAINIX_CPU_H
#define BRAINIX_CPU_H

#include <stdint.h>
#include "smp_defs.h"
#include "task.h"
#include "uaccess.h"

#define CPU_MAX_CPUS SMP_MAX_CPUS

#define CPU_STATE_OFFLINE  0u
#define CPU_STATE_STARTING 1u
#define CPU_STATE_ONLINE   2u

typedef struct cpu_local {
    uint32_t id;              // dense logical ID, offset 0 (also in TPIDR)
    volatile uint32_t state;  // CPU_STATE_*
    volatile int sched_active;
    uint64_t hw_id;           // MPIDR affinity / PSCI target
    task_t  *current;         // task currently running on this CPU
    task_t  *retired;         // task we switched away from, not yet finalized
    task_t  *idle;            // per-CPU idle task (never in the run queue)
    uaccess_state_t uaccess;  // per-CPU copy_from/to_user recovery state
    volatile int resched_pending;  // reschedule requested while in_syscall; honored on svc exit
    // Tick-based utilization counters (60 Hz timer): the interrupted task is
    // classified as busy or idle. Telemetry reads the deltas.
    volatile uint64_t busy_ticks;
    volatile uint64_t idle_ticks;
} cpu_local_t;

// Initialise the boot CPU from the DTB CPU list. The boot CPU is always
// assigned logical ID 0 so CPU0 keeps meaning "primary" for UI/driver code.
void cpu_init(const uint64_t *hw_ids, int count);

// Attach this AP to its logical CPU slot and install TPIDR_EL1.
// Returns 0 if logical_id is not a valid secondary slot.
int cpu_init_secondary(uint32_t logical_id);

cpu_local_t *cpu_local(void);
cpu_local_t *cpu_by_id(uint32_t logical_id);
uint32_t cpu_id(void);
uint32_t cpu_count(void);
uint64_t cpu_hw_id(uint32_t logical_id);

// Enable FP/SIMD access at EL0 and EL1 (CPACR_EL1.FPEN). Called early on the
// boot CPU and every secondary CPU, before any kernel code uses NEON.
void cpu_enable_fp(void);

// Monotonic wall-clock in milliseconds from CNTPCT_EL0/CNTFRQ_EL0. Kernel-only
// (cntpct_el0 does not exist on x86 host-test builds). Used for easing-based
// UI animations so they are independent of the GUI timer rate.
#ifndef CPU_HOST_TEST
uint64_t now_ms(void);
// Monotonic nanoseconds from CNTPCT_EL0/CNTFRQ_EL0 (same counter as now_ms).
uint64_t now_ns(void);
// Architectural counter frequency (CNTFRQ_EL0); falls back to 24 MHz.
uint64_t cpu_counter_freq_hz(void);
#endif

#ifdef CPU_HOST_TEST
void cpu_test_set_id(uint32_t logical_id);
#endif

#endif
