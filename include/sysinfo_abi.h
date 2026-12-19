// BrainixKernel — sysinfo_abi.h
//
// Telemetry and read-only introspection structures shared by the kernel and
// the BKOS userland (Roadmap 2.0 item 5/6: the System Monitor and the Crypto
// Vault & Capabilities window draw from this ABI).
//
// The interface is capability-gated: a task may read the system summary
// (SYS_SYSINFO), the process table (SYS_PROCINFO) and its *own* capability
// slots (SYS_CAPINFO). It cannot read another task's CSpace, and no call
// exposes key material: the vault is reported as slot counts and operation
// counters only.
//
// Layout rule: every field is fixed width, explicitly padded, and append-only.
// A new field goes at the end of the struct and bumps the MINOR ABI version.

#ifndef BRAINIX_SYSINFO_ABI_H
#define BRAINIX_SYSINFO_ABI_H

#include <stdint.h>

#define BRAINIX_SYSINFO_VERSION 1

#define BRAINIX_PROC_NAME_MAX 16

// brainix_proc_t.state
#define BRAINIX_PROC_READY    0
#define BRAINIX_PROC_RUNNING  1
#define BRAINIX_PROC_BLOCKED  2
#define BRAINIX_PROC_DEAD     3
#define BRAINIX_PROC_REAPED   4
#define BRAINIX_PROC_EXITING  5

// brainix_proc_t.flags
#define BRAINIX_PROC_F_THREAD   (1u << 0)  // a non-leader thread of tgid
#define BRAINIX_PROC_F_EL0      (1u << 1)  // has its own EL0 address space
#define BRAINIX_PROC_F_SERVICE  (1u << 2)  // supervised EL0 service
#define BRAINIX_PROC_F_DRIVER   (1u << 3)  // owns SMMU streams (PCI driver)
#define BRAINIX_PROC_F_WINDOW   (1u << 4)  // renders into a window
#define BRAINIX_PROC_F_CONSOLE  (1u << 5)  // console server
#define BRAINIX_PROC_F_VFS      (1u << 6)  // VFS broker

// brainix_sysinfo_t.flags
#define BRAINIX_SYS_F_PAC       (1u << 0)  // FEAT_PAuth enabled
#define BRAINIX_SYS_F_PAN       (1u << 1)  // FEAT_PAN enabled
#define BRAINIX_SYS_F_MTE       (1u << 2)  // FEAT_MTE detected (not enabled)
#define BRAINIX_SYS_F_SMMU      (1u << 3)  // SMMUv3 stage-2 active

typedef struct {
    uint32_t version;          // BRAINIX_SYSINFO_VERSION
    uint32_t cpu_count;
    uint32_t task_count;       // process-group leaders
    uint32_t thread_count;     // all scheduled tasks, threads included

    uint64_t uptime_ms;

    uint64_t ram_total_bytes;
    uint64_t ram_used_bytes;
    uint64_t ram_free_bytes;

    uint64_t sbuf_bytes;       // live CAP_TYPE_SBUF backing bytes
    uint64_t ring_bytes;       // live CAP_TYPE_IPC_RING mapped bytes

    uint32_t sbuf_live;
    uint32_t sbuf_max;
    uint32_t ring_live;
    uint32_t ring_max;

    uint32_t vault_keys_used;
    uint32_t vault_keys_max;
    uint32_t vault_generate;
    uint32_t vault_mac;
    uint32_t vault_verify;
    uint32_t vault_encrypt;
    uint32_t vault_decrypt;
    uint32_t vault_destroy;
    uint32_t vault_denied;

    uint32_t cspace_used;      // live capabilities in the queried CSpace
    uint32_t cspace_size;      // CSPACE_SIZE
    uint32_t cpu_busy_pct;     // sampled: CPUs running a non-idle task
    uint32_t flags;            // BRAINIX_SYS_F_*

    uint32_t reserved[8];      // must be zero
} brainix_sysinfo_t;

typedef struct {
    uint32_t pid;
    uint32_t tgid;
    uint32_t ppid;
    uint32_t threads;          // threads in this group (1 for a plain process)
    uint32_t state;            // BRAINIX_PROC_*
    uint32_t flags;            // BRAINIX_PROC_F_*
    uint64_t age_ms;           // time since the process was created
    uint64_t mapped_bytes;     // resident user pages, 4 KiB each
    char     name[BRAINIX_PROC_NAME_MAX];
    uint32_t reserved[2];
} brainix_proc_t;

typedef struct {
    uint32_t slot;
    uint32_t type;             // cap_type_t
    uint32_t rights;           // CAP_RIGHT_*
    int32_t  parent;           // deriving slot, -1 for a root capability
    uint64_t generation;       // per-slot reuse counter
    uint64_t object;           // type-specific target (slot id, base, ...)
    uint64_t range_len;        // bounded resource length, 0 if unbounded
    uint32_t reserved[2];
} brainix_capinfo_t;

#endif // BRAINIX_SYSINFO_ABI_H
