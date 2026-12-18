// BrainixKernel — smmu.h
//
// ARM SMMUv3 (stage-2) support for the EL0 device drivers.
//
// The kernel probes the SMMUv3 instance described by the device tree, installs
// a linear stream table and command/event queues, and leaves every stream in
// BYPASS until a supervised driver registers its first DMA buffer. From then
// on that device's stream translates through a private stage-2 table that maps
// exactly the physical pages the driver was granted (its CAP_TYPE_SBUF DMA
// region and, for gpud, the CAP_TYPE_DMA_BUF framebuffer). A descriptor that
// points anywhere else is rejected by the SMMU and reported through the event
// queue; the faulting service is killed and reincarnated by the supervisor with
// the same bounded authority.
//
// This is the hardware half of the DMA capability gate: CAP_TYPE_DMA_BUF /
// CAP_TYPE_SBUF bound what the CPU-side driver can touch, and the SMMU stage-2
// table bounds what the device can touch on the driver's behalf.
#ifndef BRAINIX_SMMU_H
#define BRAINIX_SMMU_H

#include <stdint.h>
#include "cap.h"

struct task;

// SMMUv3 STE/command encoding helpers (pure, used by host tests too).
#define SMMU_STE_V              (1ull << 0)
#define SMMU_STE_CFG_SHIFT      1
#define SMMU_STE_CFG_MASK       (7ull << SMMU_STE_CFG_SHIFT)
#define SMMU_STE_CFG_ABORT      (0ull << SMMU_STE_CFG_SHIFT)
#define SMMU_STE_CFG_BYPASS     (4ull << SMMU_STE_CFG_SHIFT)
#define SMMU_STE_CFG_S2_TRANS   (6ull << SMMU_STE_CFG_SHIFT)

#define SMMU_S2_DESC_VALID      (1ull << 0)
#define SMMU_S2_DESC_TABLE      (1ull << 1)
#define SMMU_S2_DESC_AF         (1ull << 10)
#define SMMU_S2_DESC_SH_IS      (3ull << 8)
#define SMMU_S2_DESC_MEMATTR_WB (0xFull << 2)
#define SMMU_S2_DESC_S2AP_RW    (3ull << 6)
#define SMMU_S2_DESC_S2AP_RO    (1ull << 6)
#define SMMU_S2_DESC_PAGE       (SMMU_S2_DESC_VALID | SMMU_S2_DESC_TABLE | \
                                 SMMU_S2_DESC_AF | SMMU_S2_DESC_SH_IS | \
                                 SMMU_S2_DESC_MEMATTR_WB | SMMU_S2_DESC_S2AP_RW)

#define SMMU_S2_T0SZ_48         16ull          // 64 - 48-bit IPA
#define SMMU_S2_SL0_4K_L0       2ull           // SL0=2 => start at level 0 (4K)
#define SMMU_S2_IR0_WB          1ull
#define SMMU_S2_OR0_WB          1ull
#define SMMU_S2_SH0_IS          3ull
#define SMMU_S2_TG0_4K          0ull
#define SMMU_S2_PS_40BIT        2ull           // matches TCR_EL1.IPS

static inline uint64_t smmu_ste_bypass(void) {
    return SMMU_STE_V | SMMU_STE_CFG_BYPASS;
}

// STE word 0 for a stage-2 translating stream (V=1, CFG=S2_TRANS).
static inline uint64_t smmu_ste_s2_word0(void) {
    return SMMU_STE_V | SMMU_STE_CFG_S2_TRANS;
}

// STE word 2: VTCR (T0SZ/SL0/IR0/OR0/SH0/TG0/PS) plus S2AA64/S2R.
// S2S (bit 57) is the stall bit and stays 0: this driver has no stall model,
// so a fault must terminate the transaction and be reported, not stall.
#define SMMU_STE_2_S2AA64  (1ull << 51)
#define SMMU_STE_2_S2PTW   (1ull << 54)
#define SMMU_STE_2_S2R     (1ull << 58)

static inline uint64_t smmu_ste_s2_word2_cfg(uint16_t vmid, uint32_t t0sz,
                                             uint32_t ps) {
    uint64_t vtcr = (t0sz & 0x3F) |
                    ((SMMU_S2_SL0_4K_L0 & 0x3) << 6) |
                    ((SMMU_S2_IR0_WB & 0x3) << 8) |
                    ((SMMU_S2_OR0_WB & 0x3) << 10) |
                    ((SMMU_S2_SH0_IS & 0x3) << 12) |
                    ((SMMU_S2_TG0_4K & 0x3) << 14) |
                    ((ps & 0x7) << 16);
    return ((uint64_t)vmid & 0xFFFFull) | (vtcr << 32) |
           SMMU_STE_2_S2AA64 | SMMU_STE_2_S2PTW | SMMU_STE_2_S2R;
}

// Default: 48-bit IPA, 40-bit output (kept for callers that do not have the
// SMMU's OAS at hand; the driver uses the OAS-derived variant).
static inline uint64_t smmu_ste_s2_word2(uint16_t vmid) {
    return smmu_ste_s2_word2_cfg(vmid, SMMU_S2_T0SZ_48, SMMU_S2_PS_40BIT);
}

// STE word 3: stage-2 translation table base (bits 51:4).
static inline uint64_t smmu_ste_s2_ttb(uint64_t pa) {
    return (pa & 0x0000FFFFFFFFF000ull);
}

static inline uint64_t smmu_s2_table_desc(uint64_t pa) {
    return (pa & 0x0000FFFFFFFFF000ull) | SMMU_S2_DESC_VALID |
           SMMU_S2_DESC_TABLE;
}

static inline uint64_t smmu_s2_page_desc(uint64_t pa, int writable) {
    return (pa & 0x0000FFFFFFFFF000ull) |
           (writable ? SMMU_S2_DESC_PAGE
                     : (SMMU_S2_DESC_PAGE & ~SMMU_S2_DESC_S2AP_RW));
}

// Probe the SMMUv3 described by the device tree and bring it up with all
// streams in BYPASS. Returns 1 when an SMMU was found and enabled, 0 when the
// platform has none (the kernel then keeps trusting the DMA capability gate
// alone). `ecam_kva` is used only to resolve a driver BAR to its PCI RID.
int smmu_init(uint64_t ecam_kva);

// Bind `task` to the SMMU stream of the PCI device whose BAR starts at
// `bar_pa`. Called when the kernel grants a driver its bounded MMIO
// capability (first start and every reincarnation). Returns 1 when a stream
// was bound, 0 when the BAR is not a PCI function behind this SMMU.
int smmu_bind_task(struct task *task, uint64_t bar_pa);

// Bind every CAP_TYPE_MMIO capability in a service authority template to the
// task's streams and register every CAP_TYPE_DMA_BUF range as a DMA window.
// Used after cap_mint_template() for both the first start and supervisor
// restarts, so a restarted driver gets exactly the same streams and windows.
int smmu_bind_task_caps(struct task *task, const svc_cap_entry_t *caps,
                        int cap_count);

// Register a DMA range owned by `task` (identity-mapped into every stream the
// task owns). Idempotent for an already-registered range. Returns 1 when the
// range was mapped, 0 when the task has no SMMU stream.
int smmu_dma_add(struct task *task, uint64_t pa, uint64_t len);

// Remove a DMA range owned by `cs` (sbuf destroy/purge). If the range is not
// registered this is a no-op.
void smmu_dma_release(void *cs, uint64_t pa, uint64_t len);

// Remove every DMA range owned by `cs` and leave its streams translating an
// empty stage-2 table (a dead driver's device cannot DMA anywhere).
void smmu_dma_release_task(struct task *task);

// Drop a task's streams: clear its stage-2 mappings and return the streams to
// BYPASS so an in-flight device access during reset/restart cannot fault-loop.
void smmu_unbind_task(struct task *task);

// Drain the SMMU event queue (called from the timer path). A stage-2 fault
// reports the offending stream; the owning service is killed and the
// supervisor reincarnates it. Returns the number of faults handled.
int smmu_poll(void);

// Runtime capability flags for diagnostics/tests.
int smmu_present(void);
int smmu_fault_count(void);

#endif // BRAINIX_SMMU_H
