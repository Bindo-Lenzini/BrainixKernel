// BrainixKernel — mmu.c
//
// TTBR1 (верхняя половина): linear map kernel-адресов. KVA = PA + offset.
// TTBR0 (нижняя половина): per-task. Каждой user-задаче выдаётся
// уникальный ASID, хранимый в TTBR0_EL1[63:48]. Переключение задач
// не требует полного TLB flush — при условии, что user-страницы
// помечены nG=1 (иначе TLB-записи глобальные и не тегируются ASID).

#include <stdint.h>
#include "mmu.h"
#include "physmem.h"
#include "spinlock.h"

#ifdef MMU_HOST_TEST
#define MMU_HOST_UNUSED __attribute__((unused))
static inline void dsb_sy(void) { }
static inline void isb(void) __attribute__((unused));
static inline void isb(void) { }
#else
#define MMU_HOST_UNUSED
static inline void dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void isb(void)    { __asm__ volatile("isb"    ::: "memory"); }
#endif

// ---------- TCR_EL1 ----------
#define TCR_T0SZ_16     (16ull)
#define TCR_T1SZ_16     (16ull << 16)
#define TCR_IRGN0_WBWA  (1ull << 8)
#define TCR_ORGN0_WBWA  (1ull << 10)
#define TCR_SH0_IS      (3ull << 12)
#define TCR_TG0_4K      (0ull << 14)
#define TCR_IRGN1_WBWA  (1ull << 24)
#define TCR_ORGN1_WBWA  (1ull << 26)
#define TCR_SH1_IS      (3ull << 28)
#define TCR_TG1_4K      (2ull << 30)
#define TCR_IPS_40BIT   (2ull << 32)

// A1=0 → ASID берётся из TTBR0_EL1[63:48]. AS=0 → 8-битный ASID.
#define TCR_VALUE ( \
    TCR_T0SZ_16 | TCR_T1SZ_16 | \
    TCR_IRGN0_WBWA | TCR_ORGN0_WBWA | TCR_SH0_IS | TCR_TG0_4K | \
    TCR_IRGN1_WBWA | TCR_ORGN1_WBWA | TCR_SH1_IS | TCR_TG1_4K | \
    TCR_IPS_40BIT )

// TCR_EL1 / MAIR_EL1 values come from mmu.h (single source for the boot map
// and mmu_init; see MAIR_IDX_* / MAIR_VALUE).

// ---------- Descriptor bits ----------
#define PTE_VALID       (1ull << 0)
#define PTE_BIT1        (1ull << 1)
#define PTE_ATTR_IDX(n) ((uint64_t)(n) << 2)
#define PTE_AP_RDONLY   (1ull << 7)    // AP[2]: 1 = read-only
#define PTE_SH_IS       (3ull << 8)
#define PTE_AF          (1ull << 10)
#define PTE_NG          (1ull << 11)   // not-global: TLB-entry тегируется ASID
#define PTE_PXN         (1ull << 53)
#define PTE_UXN         (1ull << 54)
#define PTE_SW_COW      (1ull << 55)   /* was writable; RO only because of CoW */
#define PTE_SW_SHARED   (1ull << 56)

#define PTE_AP_KERNEL_RW   (0ull << 6)
#define PTE_AP_USER_RW     (1ull << 6)
#define PTE_AP_KERNEL_RO   (2ull << 6)
#define PTE_AP_USER_RO     (3ull << 6)

// Leaf flags include descriptor attributes and software COW/shared markers;
// physical address bits are masked separately.
#define PTE_LEAF_FLAGS_MASK  (0xFFFull | (31ull << 52))
#define PTE_LEAF_PA_MASK     0x0000FFFFFFFFF000ULL

#define DESC_TABLE       (PTE_VALID | PTE_BIT1)

#define DESC_BLOCK_DEVICE \
    (PTE_VALID | PTE_AF | PTE_AP_KERNEL_RW | \
     PTE_ATTR_IDX(1) | PTE_PXN | PTE_UXN)

#define DESC_BLOCK_KERNEL_RW \
    (PTE_VALID | PTE_AF | PTE_SH_IS | PTE_AP_KERNEL_RW | \
     PTE_ATTR_IDX(0) | PTE_PXN | PTE_UXN)

#define DESC_PAGE_DEFAULT \
    (PTE_VALID | PTE_BIT1 | PTE_AF | PTE_SH_IS | PTE_AP_KERNEL_RW | \
     PTE_ATTR_IDX(0) | PTE_PXN | PTE_UXN)

#define DESC_PAGE_KERNEL_RX \
    (PTE_VALID | PTE_BIT1 | PTE_AF | PTE_SH_IS | PTE_AP_KERNEL_RO | \
     PTE_ATTR_IDX(0) | PTE_UXN)

#define DESC_PAGE_KERNEL_RO \
    (PTE_VALID | PTE_BIT1 | PTE_AF | PTE_SH_IS | PTE_AP_KERNEL_RO | \
     PTE_ATTR_IDX(0) | PTE_PXN | PTE_UXN)

#define DESC_PAGE_KERNEL_RW \
    (PTE_VALID | PTE_BIT1 | PTE_AF | PTE_SH_IS | PTE_AP_KERNEL_RW | \
     PTE_ATTR_IDX(0) | PTE_PXN | PTE_UXN)

// nG=1 обязателен: иначе TLB-entry глобальная и живёт для всех ASID.
#define DESC_PAGE_USER_CODE \
    (PTE_VALID | PTE_BIT1 | PTE_AF | PTE_SH_IS | PTE_ATTR_IDX(0) | \
     PTE_AP_USER_RO | PTE_PXN | PTE_NG)

#define DESC_PAGE_USER_DATA \
    (PTE_VALID | PTE_BIT1 | PTE_AF | PTE_SH_IS | PTE_ATTR_IDX(0) | \
     PTE_AP_USER_RW | PTE_PXN | PTE_UXN | PTE_NG)

#define DESC_PAGE_USER_RO \
    (PTE_VALID | PTE_BIT1 | PTE_AF | PTE_SH_IS | PTE_ATTR_IDX(0) | \
     PTE_AP_USER_RO | PTE_PXN | PTE_UXN | PTE_NG)

// PROT_NONE: EL0 has no access (AP=00 is kernel-only), while the EL1 direct
// map still reaches the page. UXN/PXN keep it non-executable.
#define DESC_PAGE_USER_NONE \
    (PTE_VALID | PTE_BIT1 | PTE_AF | PTE_SH_IS | PTE_ATTR_IDX(0) | \
     PTE_AP_KERNEL_RW | PTE_PXN | PTE_UXN | PTE_NG)

// Device MMIO user pages: device memory attributes (AttrIndx=1, nGnRnE), no
// cacheable/shareable, never executable (UXN), ASID-tagged (nG=1) so a driver
// task's device mapping is private to its address space and revoked with it.
#define DESC_PAGE_USER_DEVICE_RW \
    (PTE_VALID | PTE_BIT1 | PTE_AF | PTE_ATTR_IDX(1) | \
     PTE_AP_USER_RW | PTE_PXN | PTE_UXN | PTE_NG)
#define DESC_PAGE_USER_DEVICE_RO \
    (PTE_VALID | PTE_BIT1 | PTE_AF | PTE_ATTR_IDX(1) | \
     PTE_AP_USER_RO | PTE_PXN | PTE_UXN | PTE_NG)

static int g_pan_supported;

#define L3_PA_BASE  0x40000000ull
#define L3_PA_END   0x44000000ull
#define L3_COUNT    32

// ---------- TTBR1 ----------
static uint64_t l0_hi[512]  __attribute__((aligned(4096)));
static uint64_t l1_hi[512]  __attribute__((aligned(4096)));
static uint64_t l2_hi_low[512]  __attribute__((aligned(4096)));
static uint64_t l2_hi_ram[512]  __attribute__((aligned(4096)));
static uint64_t l2_hi_dev3[512] __attribute__((aligned(4096)));
static uint64_t l2_hi_pcie[512] __attribute__((aligned(4096)));
static uint64_t l3_hi_tables[L3_COUNT][512] __attribute__((aligned(4096)));

// ---------- TTBR0 по умолчанию (пустая) ----------
static uint64_t l0_empty[512] __attribute__((aligned(4096)));

// ---------- ASID allocation ----------
// One bit per ASID. 16-bit ASIDs (TCR_EL1.AS=1) need 65536 bits; the 8-bit
// fallback only ever sets the low 256. A 16-bit pool makes it practically
// impossible to run out while every live address space keeps its own tag.
static uint64_t g_asid_bitmap[1024];
static uint16_t g_asid_limit = 255;      // current pool size
static uint16_t g_asid_hard_max = 255;   // raised to 0xFFFF when AS=1 works
#ifndef MMU_HOST_TEST
static uint64_t g_tcr_value = TCR_VALUE;
#endif
static spinlock_t g_asid_lock = SPINLOCK_INIT;

extern char __text_start,   __text_end;
extern char __rodata_start, __rodata_end;
extern char __data_start,   __data_end, __bss_end;
extern char __stack_guard_start, __stack_guard_end, __stack_top;

static inline uint64_t tbl_pa(void *p) { return KVA_TO_PA(p); }

static void mem_zero(void *p, uint64_t n) {
    uint8_t *b = (uint8_t *)p;
    for (uint64_t i = 0; i < n; i++) b[i] = 0;
}

static void build_ttbr1(void) MMU_HOST_UNUSED;

static void build_ttbr1(void) {
    l0_hi[0] = tbl_pa(l1_hi) | DESC_TABLE;

    l1_hi[0]   = tbl_pa(l2_hi_low)  | DESC_TABLE;
    l1_hi[1]   = tbl_pa(l2_hi_ram)  | DESC_TABLE;
    // PA [3 GiB, 4 GiB): device MMIO. QEMU virt places the SMMUv3 here
    // (0xc0000000); mapping the whole 1 GiB window as Device-nGnRnE keeps the
    // SMMU register page strongly ordered and leaves room for future MMIO.
    l1_hi[3]   = tbl_pa(l2_hi_dev3) | DESC_TABLE;
    l1_hi[256] = tbl_pa(l2_hi_pcie) | DESC_TABLE;

    for (uint64_t i = 0; i < 512; i++) {
        l2_hi_low[i] = (i * 0x200000ull) | DESC_BLOCK_DEVICE;
    }
    for (uint64_t i = 0; i < L3_COUNT; i++) {
        l2_hi_ram[i] = tbl_pa(&l3_hi_tables[i][0]) | DESC_TABLE;
    }
    for (uint64_t i = L3_COUNT; i < 512; i++) {
        l2_hi_ram[i] = (0x40000000ull + i * 0x200000ull) | DESC_BLOCK_KERNEL_RW;
    }
    for (uint64_t t = 0; t < L3_COUNT; t++) {
        for (uint64_t i = 0; i < 512; i++) {
            uint64_t pa = L3_PA_BASE + t * 0x200000ull + i * 0x1000ull;
            l3_hi_tables[t][i] = pa | DESC_PAGE_DEFAULT;
        }
    }
    for (uint64_t i = 0; i < 512; i++) {
        l2_hi_dev3[i] = (0xC0000000ull + i * 0x200000ull) | DESC_BLOCK_DEVICE;
    }
    for (uint64_t i = 0; i < 512; i++) {
        l2_hi_pcie[i] = (0x4000000000ull + i * 0x200000ull) | DESC_BLOCK_DEVICE;
    }
}

static void apply_kernel_page_range(uint64_t kva_start, uint64_t kva_end,
                                    uint64_t flags) {
    if (kva_start >= kva_end) return;
    kva_start &= ~0xFFFull;
    kva_end    = (kva_end + 0xFFFull) & ~0xFFFull;

    uint64_t kva_base = L3_PA_BASE + KERNEL_VA_OFFSET;
    uint64_t kva_lim  = L3_PA_END  + KERNEL_VA_OFFSET;

    for (uint64_t kva = kva_start; kva < kva_end; kva += 0x1000) {
        if (kva < kva_base || kva >= kva_lim) continue;
        uint64_t pa  = kva - KERNEL_VA_OFFSET;
        uint64_t off = pa - L3_PA_BASE;
        uint64_t t   = off / 0x200000ull;
        uint64_t i   = (off % 0x200000ull) / 0x1000ull;
        if (t >= L3_COUNT) continue;
        l3_hi_tables[t][i] = (flags == 0) ? 0 : (pa | flags);
    }
}

static void apply_kernel_protections(void) MMU_HOST_UNUSED;

static void apply_kernel_protections(void) {
    if ((uint64_t)&__stack_top >= L3_PA_END + KERNEL_VA_OFFSET) return;

    apply_kernel_page_range((uint64_t)&__text_start,
                            (uint64_t)&__text_end,
                            DESC_PAGE_KERNEL_RX);
    apply_kernel_page_range((uint64_t)&__rodata_start,
                            (uint64_t)&__rodata_end,
                            DESC_PAGE_KERNEL_RO);
    apply_kernel_page_range((uint64_t)&__data_start,
                            (uint64_t)&__bss_end,
                            DESC_PAGE_KERNEL_RW);
    apply_kernel_page_range((uint64_t)&__stack_guard_start,
                            (uint64_t)&__stack_guard_end,
                            0);
}

void mmu_init(void) {
#ifdef MMU_HOST_TEST
    g_pan_supported = 0;
#else
    build_ttbr1();
    apply_kernel_protections();

    mem_zero(l0_empty, 4096);

    dsb_sy();
    isb();

    __asm__ volatile("msr mair_el1, %0" :: "r"(MAIR_VALUE));
    isb();

    // ID_AA64MMFR0_EL1.ASIDBits[7:4]: 2 means the PE supports 16-bit ASIDs.
    // Use them when available: an 8-bit pool (255 live address spaces) is
    // small enough that a fork-heavy workload exhausts it, and stealing an
    // ASID from a live address space would serve stale TLB translations.
    uint64_t mmfr0;
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    if (((mmfr0 >> 4) & 0xF) == 2) {
        g_asid_hard_max = 0xFFFF;
        g_asid_limit = g_asid_hard_max;
        g_tcr_value |= (1ull << 36);   // TCR_EL1.AS = 1
    }

    __asm__ volatile("msr tcr_el1, %0" :: "r"(g_tcr_value));
    isb();

    __asm__ volatile("msr ttbr0_el1, %0" :: "r"(tbl_pa(l0_empty)));
    __asm__ volatile("msr ttbr1_el1, %0" :: "r"(tbl_pa(l0_hi)));
    dsb_sy();
    isb();

    __asm__ volatile("tlbi vmalle1" ::: "memory");
    dsb_sy();
    isb();
    __asm__ volatile("ic iallu" ::: "memory");
    dsb_sy();
    isb();

    /* SCTLR_EL1.WXN: writable pages are never executable at EL1. */
    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1ull << 19);
    /* SCTLR_EL1.UCI: allow cache maintenance by VA (dc cvac/civac) from EL0,
     * which the EL0 virtio-net driver (netd) needs to keep its DMA buffers and
     * the kernel<->netd frame channel coherent with the device and the kernel. */
    sctlr |= (1ull << 26);
    __asm__ volatile("msr sctlr_el1, %0" :: "r"(sctlr));
    isb();

    uint64_t mmfr1;
    __asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
    g_pan_supported = ((mmfr1 >> 20) & 0xF) != 0;
    if (g_pan_supported)
        mmu_pan_enable();
#endif
}

void mmu_init_secondary(void) {
#ifndef MMU_HOST_TEST
    dsb_sy();
    isb();

    __asm__ volatile("msr mair_el1, %0" :: "r"(MAIR_VALUE));
    isb();

    // mmu_init() detected the ASID width on the boot CPU; every CPU just
    // programs the same TCR value (the ID register is identical cluster-wide).
    __asm__ volatile("msr tcr_el1, %0" :: "r"(g_tcr_value));
    isb();

    __asm__ volatile("msr ttbr0_el1, %0" :: "r"(tbl_pa(l0_empty)));
    __asm__ volatile("msr ttbr1_el1, %0" :: "r"(tbl_pa(l0_hi)));
    dsb_sy();
    isb();

    __asm__ volatile("tlbi vmalle1" ::: "memory");
    dsb_sy();
    isb();
    __asm__ volatile("ic iallu" ::: "memory");
    dsb_sy();
    isb();

    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1ull << 19);
    /* SCTLR_EL1.UCI: allow cache maintenance by VA (dc cvac/civac) from EL0
     * on every CPU. The EL0 virtio-net driver (netd) may run on any core and
     * needs this to keep its DMA buffers and the kernel<->netd frame channel
     * coherent; without it a dc op from EL0 on a secondary core is UNDEFINED
     * and faults the driver. */
    sctlr |= (1ull << 26);
    __asm__ volatile("msr sctlr_el1, %0" :: "r"(sctlr));
    isb();

    mmu_pan_enable();
#endif
}

int mmu_pan_supported(void) { return g_pan_supported; }

void mmu_pan_enable(void) {
#ifdef MMU_HOST_TEST
    (void)g_pan_supported;
#else
    if (!g_pan_supported) return;
    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr &= ~(1ull << 23); /* SPAN=0 → PAN set on exception entry */
    __asm__ volatile("msr sctlr_el1, %0" :: "r"(sctlr));
    isb();
    mmu_pan_on();
#endif
}

void mmu_pan_off(void) {
#ifndef MMU_HOST_TEST
    if (!g_pan_supported) return;
    __asm__ volatile(".arch_extension pan\n\tmsr pan, #0" ::: "memory");
#endif
}

void mmu_pan_on(void) {
#ifndef MMU_HOST_TEST
    if (!g_pan_supported) return;
    __asm__ volatile(".arch_extension pan\n\tmsr pan, #1" ::: "memory");
#endif
}

uint64_t mmu_get_empty_l0_pa(void) {
    return tbl_pa(l0_empty);
}

// ============================================================
// ASID.
// ============================================================

#ifdef MMU_HOST_TEST
// Test hook: shrink the ASID space so exhaustion is cheap to exercise, and
// reset the allocator between iterations.
void mmu_test_set_asid_limit(uint16_t max) {
    if (max < ASID_USER_FIRST) max = ASID_USER_FIRST;
    if (max > g_asid_hard_max) max = g_asid_hard_max;
    g_asid_limit = max;
}
uint16_t mmu_test_asid_limit(void) { return g_asid_limit; }
void mmu_test_reset_asids(void) {
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&g_asid_lock);
    for (int i = 0; i < (int)(sizeof(g_asid_bitmap) / sizeof(g_asid_bitmap[0])); i++)
        g_asid_bitmap[i] = 0;
    spinlock_unlock_irqrestore(&g_asid_lock, irq_state);
}
#else
#endif

uint16_t mmu_alloc_asid(void) {
    spinlock_irq_state_t irq_state =
        spinlock_lock_irqsave(&g_asid_lock);
    for (uint32_t asid = ASID_USER_FIRST; asid <= g_asid_limit; asid++) {
        uint64_t mask = 1ull << (asid % 64);
        uint64_t *word = &g_asid_bitmap[asid / 64];
        if (!(*word & mask)) {
            *word |= mask;
            spinlock_unlock_irqrestore(&g_asid_lock, irq_state);
            return (uint16_t)asid;
        }
    }
    spinlock_unlock_irqrestore(&g_asid_lock, irq_state);
    // Exhausted: never reissue an ASID that a live address space may still
    // have translations cached under. A rollover used to flush the TLB and
    // hand the same tags to new address spaces, which lets a CPU that was
    // still running the previous owner refill a tag and serve one process's
    // instruction with another process's page (seen as a spurious permission
    // fault right after ASID reuse). Callers treat 0 as ENOMEM/EAGAIN.
    return 0;
}

void mmu_release_asid(uint16_t asid) {
    if (asid < ASID_USER_FIRST) return;

    spinlock_irq_state_t irq_state =
        spinlock_lock_irqsave(&g_asid_lock);
    uint64_t mask = 1ull << (asid % 64);
    uint64_t *word = &g_asid_bitmap[asid / 64];
    if (*word & mask) {
        mmu_flush_asid(asid);
        *word &= ~mask;
    }
    spinlock_unlock_irqrestore(&g_asid_lock, irq_state);
}

void mmu_switch_ttbr0(uint64_t l0_pa, uint16_t asid) {
#ifndef MMU_HOST_TEST
    // TTBR0_EL1[63:48] = ASID, [47:0] = физический адрес L0.
    uint64_t ttbr0 = ((uint64_t)asid << 48) |
                     (l0_pa & 0x0000FFFFFFFFFFFFULL);
    __asm__ volatile("msr ttbr0_el1, %0" :: "r"(ttbr0));
    dsb_sy();
    isb();
#else
    (void)l0_pa;
    (void)asid;
#endif
}

void mmu_flush_asid(uint16_t asid) {
#ifndef MMU_HOST_TEST
    // ASIDs can have translations cached by any CPU after task migration.
    uint64_t a = (uint64_t)asid << 48;
    dsb_sy();
    __asm__ volatile("tlbi aside1is, %0" :: "r"(a) : "memory");
    dsb_sy();
    isb();
#else
    (void)asid;
#endif
}

// ============================================================
// Per-task user AS.
// ============================================================

uint64_t mmu_create_user_as(void) {
    uint8_t *l0_kva = (uint8_t *)phys_alloc_page();
    if (!l0_kva) return 0;
    mem_zero(l0_kva, 4096);
    return KVA_TO_PA(l0_kva);
}

static void release_user_page(void *page) {
    if (phys_get_ref(page) != 0) phys_free_page(page);
}

static int entry_user_writable(uint64_t entry) {
    return (entry & PTE_AP_USER_RW) != 0 && !(entry & PTE_AP_RDONLY);
}

static int entry_user_executable(uint64_t entry) {
    return (entry & PTE_UXN) == 0;
}

static void destroy_user_tables(uint64_t *table, int level) {
    for (int i = 0; i < 512; i++) {
        uint64_t entry = table[i];
        if (!(entry & PTE_VALID)) continue;

        void *page = PA_TO_KVA(entry & PTE_LEAF_PA_MASK);
        if (level == 3) {
            phys_mapping_remove(page, entry_user_writable(entry),
                                entry_user_executable(entry));
            release_user_page(page);
        } else {
            destroy_user_tables((uint64_t *)page, level + 1);
            release_user_page(page);
        }
        table[i] = 0;
    }
}

void mmu_destroy_user_as(uint64_t l0_pa, uint16_t asid) {
    if (!l0_pa) return;

    if (asid != 0) mmu_flush_asid(asid);
    uint64_t *l0 = (uint64_t *)PA_TO_KVA(l0_pa);
    destroy_user_tables(l0, 0);
    phys_free_page((void *)l0);
}

// A user page-table page is always a RAM page; the kernel direct map covers
// 0x40000000..0x80000000. Rejecting anything else keeps the telemetry walk
// fault-free even if it races a teardown and reads a recycled descriptor.
static int table_pa_ok(uint64_t pa) {
    return (pa & 0xFFF) == 0 && pa >= 0x40000000ull && pa < 0x80000000ull;
}

uint64_t mmu_user_mapped_pages(uint64_t l0_pa) {
    if (!table_pa_ok(l0_pa)) return 0;
    uint64_t *l0 = (uint64_t *)PA_TO_KVA(l0_pa);
    uint64_t count = 0;
    // The user half is TTBR0's low range: L0 indices 0..255 cover the first
    // 256 TiB, which is exactly USER_VA_LIMIT on this kernel.
    for (int i0 = 0; i0 < 256; i0++) {
        uint64_t e0 = l0[i0];
        if (!(e0 & PTE_VALID) || !(e0 & PTE_BIT1)) continue;
        if (!table_pa_ok(e0 & PTE_LEAF_PA_MASK)) continue;
        uint64_t *l1 = (uint64_t *)PA_TO_KVA(e0 & PTE_LEAF_PA_MASK);
        for (int i1 = 0; i1 < 512; i1++) {
            uint64_t e1 = l1[i1];
            if (!(e1 & PTE_VALID) || !(e1 & PTE_BIT1)) continue;
            if (!table_pa_ok(e1 & PTE_LEAF_PA_MASK)) continue;
            uint64_t *l2 = (uint64_t *)PA_TO_KVA(e1 & PTE_LEAF_PA_MASK);
            for (int i2 = 0; i2 < 512; i2++) {
                uint64_t e2 = l2[i2];
                if (!(e2 & PTE_VALID)) continue;
                if (!(e2 & PTE_BIT1)) { count += 512; continue; }  // 2 MiB block
                if (!table_pa_ok(e2 & PTE_LEAF_PA_MASK)) continue;
                uint64_t *l3 = (uint64_t *)PA_TO_KVA(e2 & PTE_LEAF_PA_MASK);
                for (int i3 = 0; i3 < 512; i3++)
                    if (l3[i3] & PTE_VALID) count++;
            }
        }
    }
    return count;
}

static inline uint64_t idx_l0(uint64_t va) { return (va >> 39) & 0x1FF; }
static inline uint64_t idx_l1(uint64_t va) { return (va >> 30) & 0x1FF; }
static inline uint64_t idx_l2(uint64_t va) { return (va >> 21) & 0x1FF; }
static inline uint64_t idx_l3(uint64_t va) { return (va >> 12) & 0x1FF; }

static uint64_t *walk_or_alloc(uint64_t *parent, uint64_t idx) {
    if (!(parent[idx] & PTE_VALID)) {
        uint8_t *child_kva = (uint8_t *)phys_alloc_page();
        if (!child_kva) return 0;
        mem_zero(child_kva, 4096);
        parent[idx] = KVA_TO_PA(child_kva) | DESC_TABLE;
        dsb_sy();
        return (uint64_t *)child_kva;
    }
    if (!(parent[idx] & PTE_BIT1)) return 0;
    uint64_t child_pa = parent[idx] & PTE_LEAF_PA_MASK;
    return (uint64_t *)PA_TO_KVA(child_pa);
}

static uint64_t *walk_existing(uint64_t *parent, uint64_t idx) {
    uint64_t entry = parent[idx];
    if (!(entry & PTE_VALID) || !(entry & PTE_BIT1)) return 0;
    return (uint64_t *)PA_TO_KVA(entry & PTE_LEAF_PA_MASK);
}

static int table_is_empty(const uint64_t *table) {
    for (int i = 0; i < 512; i++) {
        if (table[i] & PTE_VALID) return 0;
    }
    return 1;
}

static void discard_new_tables(uint64_t **parents, const uint64_t *indices,
                               uint64_t **tables, int count) {
    while (count > 0) {
        count--;
        parents[count][indices[count]] = 0;
        phys_free_page(tables[count]);
    }
}

void mmu_map_user_page(uint64_t l0_pa, uint64_t va, uint64_t pa,
                       int is_code, uint16_t asid) {
    uint32_t prot = VM_READ | (is_code ? VM_EXEC : VM_WRITE);
    (void)mmu_map_user_page_prot(l0_pa, va, pa, prot, asid);
}

static int map_user_page(uint64_t l0_pa, uint64_t va, uint64_t pa,
                         uint32_t prot, uint16_t asid, int shared,
                         int is_device) {
    if (!l0_pa || va < USER_CODE_BASE || va >= USER_VA_LIMIT ||
        (va & 0xFFF) || (pa & 0xFFF) ||
        (prot & ~(VM_READ | VM_WRITE | VM_EXEC)) ||
        ((prot & VM_WRITE) && (prot & VM_EXEC))) {
        return 0;
    }

    uint64_t *l0 = (uint64_t *)PA_TO_KVA(l0_pa);

    uint64_t *parents[3];
    uint64_t *new_tables[3];
    uint64_t indices[3];
    int new_table_count = 0;
    uint64_t *parent = l0;
    const uint64_t path_indices[3] = {
        idx_l0(va), idx_l1(va), idx_l2(va)
    };
    uint64_t *tables[3];
    for (int level = 0; level < 3; level++) {
        int was_missing = !(parent[path_indices[level]] & PTE_VALID);
        uint64_t *child = walk_or_alloc(parent, path_indices[level]);
        if (!child) {
            discard_new_tables(parents, indices, new_tables,
                               new_table_count);
            return 0;
        }
        if (was_missing) {
            parents[new_table_count] = parent;
            indices[new_table_count] = path_indices[level];
            new_tables[new_table_count] = child;
            new_table_count++;
        }
        tables[level] = child;
        parent = child;
    }
    uint64_t *l3 = tables[2];

    uint64_t *entry = &l3[idx_l3(va)];
    if (*entry & PTE_VALID) {
        discard_new_tables(parents, indices, new_tables, new_table_count);
        return 0;
    }

    uint64_t flags;
    if (is_device) {
        // Device MMIO: no W^X RAM tracking (the page is not in the physical
        // allocator) and no cacheable/shareable attributes. W^X is structural:
        // UXN is always set so a device window can never be executed.
        flags = (prot & VM_WRITE) ? DESC_PAGE_USER_DEVICE_RW
                                  : DESC_PAGE_USER_DEVICE_RO;
    } else if (prot == 0) {
        flags = DESC_PAGE_USER_NONE;
    } else if (prot & VM_EXEC) {
        flags = DESC_PAGE_USER_CODE;
    } else if (prot & VM_WRITE) {
        flags = DESC_PAGE_USER_DATA;
    } else {
        flags = DESC_PAGE_USER_RO;
    }
    int writable = (prot & VM_WRITE) != 0;
    int executable = (prot & VM_EXEC) != 0;
    if (!is_device &&
        !phys_mapping_add((void *)PA_TO_KVA(pa), writable, executable)) {
        discard_new_tables(parents, indices, new_tables, new_table_count);
        return 0;
    }
    *entry = pa | flags | (shared ? PTE_SW_SHARED : 0);

    dsb_sy();

    if (asid != 0) {
        mmu_flush_asid(asid);
#ifndef MMU_HOST_TEST
    } else {
        // asid==0 is a global (non-ASID-tagged) mapping. Use the inner-shareable
        // broadcast variant so a PTE update on one CPU also invalidates any
        // stale translation another CPU may still hold (SMP: no cross-core
        // stale-TLB window).
        __asm__ volatile("tlbi vmalle1is" ::: "memory");
        dsb_sy();
        isb();
#else
    } else {
        (void)asid;
#endif
    }
    return 1;
}

int mmu_map_user_page_prot(uint64_t l0_pa, uint64_t va, uint64_t pa,
                           uint32_t prot, uint16_t asid) {
    return map_user_page(l0_pa, va, pa, prot, asid, 0, 0);
}

int mmu_map_user_shared_page(uint64_t l0_pa, uint64_t va, uint64_t pa,
                             uint16_t asid) {
    return map_user_page(l0_pa, va, pa, VM_READ | VM_WRITE, asid, 1, 0);
}

// Map `len` bytes (page-aligned, non-zero) of device physical memory at
// `device_pa` into the user address space at `va`, with device-memory
// attributes and no physical-allocator W^X tracking (the window is not RAM).
// A driver task uses this to touch a device it holds a bounded CAP_TYPE_MMIO
// capability for; the capability gate is enforced by the caller, this function
// only installs the mapping. Returns 1 on success (all pages mapped), 0 on any
// failure (nothing is mapped).
int mmu_map_user_device(uint64_t l0_pa, uint64_t va, uint64_t device_pa,
                        uint64_t len, uint16_t asid) {
    if (!l0_pa || !device_pa || len == 0 || (len & 0xFFF)) return 0;
    uint32_t pages = (uint32_t)(len >> 12);
    for (uint32_t i = 0; i < pages; i++) {
        if (!map_user_page(l0_pa, va + (uint64_t)i * 0x1000,
                           device_pa + (uint64_t)i * 0x1000,
                           VM_READ | VM_WRITE, asid, 0, 1)) {
            // Roll back the pages mapped so far (device pages: no RAM bookkeeping).
            for (uint32_t j = 0; j < i; j++)
                mmu_unmap_user_page(l0_pa, va + (uint64_t)j * 0x1000, asid);
            return 0;
        }
    }
    return 1;
}

int mmu_unmap_user_page(uint64_t l0_pa, uint64_t va, uint16_t asid) {
    if (!l0_pa || va < USER_CODE_BASE || va >= USER_VA_LIMIT ||
        (va & 0xFFF)) {
        return 0;
    }

    uint64_t *l0 = (uint64_t *)PA_TO_KVA(l0_pa);
    uint64_t i0 = idx_l0(va);
    uint64_t i1 = idx_l1(va);
    uint64_t i2 = idx_l2(va);
    uint64_t *l1 = walk_existing(l0, i0);
    if (!l1) return 0;
    uint64_t *l2 = walk_existing(l1, i1);
    if (!l2) return 0;
    uint64_t *l3 = walk_existing(l2, i2);
    if (!l3) return 0;

    uint64_t *leaf = &l3[idx_l3(va)];
    uint64_t entry = *leaf;
    if (!(entry & PTE_VALID) || !(entry & PTE_BIT1)) return 0;

    *leaf = 0;
    dsb_sy();
    if (asid != 0) {
        mmu_flush_asid(asid);
#ifndef MMU_HOST_TEST
    } else {
        // Global (asid==0) unmap: broadcast the invalidation to every PE in
        // the inner-shareable domain so no other CPU keeps a stale translation.
        __asm__ volatile("tlbi vmalle1is" ::: "memory");
        dsb_sy();
        isb();
#endif
    }
    void *page = (void *)PA_TO_KVA(entry & PTE_LEAF_PA_MASK);
    phys_mapping_remove(page, entry_user_writable(entry),
                        entry_user_executable(entry));
    release_user_page(page);

    if (table_is_empty(l3)) {
        l2[i2] = 0;
        dsb_sy();
        phys_free_page(l3);
        if (table_is_empty(l2)) {
            l1[i1] = 0;
            dsb_sy();
            phys_free_page(l2);
            if (table_is_empty(l1)) {
                l0[i0] = 0;
                dsb_sy();
                phys_free_page(l1);
            }
        }
    }
    return 1;
}

int mmu_protect_user_page(uint64_t l0_pa, uint64_t va, uint32_t prot,
                          uint16_t asid) {
    if (!l0_pa || va < USER_CODE_BASE || va >= USER_VA_LIMIT ||
        (va & 0xFFF) ||
        (prot & ~(VM_READ | VM_WRITE | VM_EXEC)) ||
        ((prot & VM_WRITE) && (prot & VM_EXEC))) {
        return 0;
    }

    uint64_t *l0 = (uint64_t *)PA_TO_KVA(l0_pa);
    uint64_t *l1 = walk_existing(l0, idx_l0(va));
    if (!l1) return 0;
    uint64_t *l2 = walk_existing(l1, idx_l1(va));
    if (!l2) return 0;
    uint64_t *l3 = walk_existing(l2, idx_l2(va));
    if (!l3) return 0;

    uint64_t *leaf = &l3[idx_l3(va)];
    uint64_t entry = *leaf;
    if (!(entry & PTE_VALID) || !(entry & PTE_BIT1)) return 0;
    // A writable mprotect of a COW-shared page needs an unshare first; the
    // syscall path calls mmu_cow_fault() before this helper.
    if ((entry & PTE_SW_COW) && (prot & VM_WRITE)) return 0;

    // A writable mprotect of a page that is still mapped read-only in a peer
    // address space must copy before granting write. Such pages appear when a
    // fork shares a page that was already read-only (so cow_walk did not mark
    // it COW); without the copy the child's store would modify the parent.
    int unshared = 0;
    uint64_t old_pa = 0;
    uint64_t old_entry = entry;
    if ((prot & VM_WRITE) && (entry & PTE_AP_RDONLY) &&
        !(entry & PTE_SW_SHARED)) {
        uint64_t pa = entry & PTE_LEAF_PA_MASK;
        if (phys_get_ref((void *)PA_TO_KVA(pa)) > 1) {
            uint8_t *new_pg = (uint8_t *)phys_alloc_page();
            if (!new_pg) return 0;
            const uint8_t *old_pg = (const uint8_t *)PA_TO_KVA(pa);
            for (uint64_t k = 0; k < PAGE_SIZE; k++) new_pg[k] = old_pg[k];
            if (!phys_mapping_add(new_pg, 0, 0)) {
                phys_free_page(new_pg);
                return 0;
            }
            unshared = 1;
            old_pa = pa;
            entry = (entry & PTE_LEAF_FLAGS_MASK) | KVA_TO_PA(new_pg);
        }
    }

    uint64_t flags;
    if (prot == 0) {
        flags = DESC_PAGE_USER_NONE;
    } else if (prot & VM_EXEC) {
        flags = DESC_PAGE_USER_CODE;
    } else if (prot & VM_WRITE) {
        flags = DESC_PAGE_USER_DATA;
    } else {
        flags = DESC_PAGE_USER_RO;
    }

    int old_writable = entry_user_writable(entry);
    int old_executable = entry_user_executable(entry);
    int new_writable = (prot & VM_WRITE) != 0;
    int new_executable = (prot & VM_EXEC) != 0;
    void *page = (void *)PA_TO_KVA(entry & PTE_LEAF_PA_MASK);

    if (old_writable != new_writable || old_executable != new_executable) {
        phys_mapping_remove(page, old_writable, old_executable);
        if (!phys_mapping_add(page, new_writable, new_executable)) {
            phys_mapping_add(page, old_writable, old_executable);
            if (unshared) {
                phys_mapping_remove(page, 0, 0);
                phys_free_page(page);
            }
            return 0;
        }
    }

    // The copy is committed: drop this address space's old read-only mapping
    // (the peer keeps the page alive).
    if (unshared)
        phys_mapping_remove((void *)PA_TO_KVA(old_pa),
                            entry_user_writable(old_entry),
                            entry_user_executable(old_entry));

    uint64_t new_entry = (entry & PTE_LEAF_PA_MASK) | flags;
    if (entry & PTE_SW_SHARED) new_entry |= PTE_SW_SHARED;
    if (entry & PTE_SW_COW) new_entry |= PTE_SW_COW;
    *leaf = new_entry;
    dsb_sy();
    if (asid != 0) {
        mmu_flush_asid(asid);
#ifndef MMU_HOST_TEST
    } else {
        __asm__ volatile("tlbi vmalle1is" ::: "memory");
        dsb_sy();
        isb();
#endif
    }
    return 1;
}

// ============================================================
// Клонирование user AS.
// ============================================================

int mmu_clone_user_as(uint64_t src_l0_pa, uint64_t dst_l0_pa, uint16_t dst_asid) {
    if (!src_l0_pa || !dst_l0_pa || src_l0_pa == dst_l0_pa ||
        !table_is_empty((const uint64_t *)PA_TO_KVA(dst_l0_pa))) {
        return 0;
    }

    uint64_t *src_l0 = (uint64_t *)PA_TO_KVA(src_l0_pa);

    for (uint64_t i0 = 0; i0 < 512; i0++) {
        if (!(src_l0[i0] & PTE_VALID)) continue;

        uint64_t *src_l1 = (uint64_t *)PA_TO_KVA(src_l0[i0] & PTE_LEAF_PA_MASK);

        for (uint64_t i1 = 0; i1 < 512; i1++) {
            if (!(src_l1[i1] & PTE_VALID)) continue;

            uint64_t *src_l2 = (uint64_t *)PA_TO_KVA(src_l1[i1] & PTE_LEAF_PA_MASK);

            for (uint64_t i2 = 0; i2 < 512; i2++) {
                if (!(src_l2[i2] & PTE_VALID)) continue;

                uint64_t *src_l3 = (uint64_t *)PA_TO_KVA(src_l2[i2] & PTE_LEAF_PA_MASK);

                for (uint64_t i3 = 0; i3 < 512; i3++) {
                    if (!(src_l3[i3] & PTE_VALID)) continue;

                    uint64_t src_pa = src_l3[i3] & PTE_LEAF_PA_MASK;
                    uint64_t orig_flags = src_l3[i3];

                    // VA из индексов.
                    uint64_t va = (i0 << 39) | (i1 << 30) | (i2 << 21) | (i3 << 12);

                    // Копируем страницу.
                    uint8_t *new_pg = (uint8_t *)phys_alloc_page();
                    if (!new_pg) {
                        mmu_destroy_user_as(dst_l0_pa, dst_asid);
                        return 0;
                    }
                    const uint8_t *old_pg = (const uint8_t *)PA_TO_KVA(src_pa);
                    for (int k = 0; k < (int)PAGE_SIZE; k++) new_pg[k] = old_pg[k];

                    uint32_t prot = VM_READ;
                    if (entry_user_executable(orig_flags)) prot |= VM_EXEC;
                    else if (entry_user_writable(orig_flags)) prot |= VM_WRITE;
                    if (!mmu_map_user_page_prot(dst_l0_pa, va,
                                                KVA_TO_PA(new_pg), prot,
                                                dst_asid)) {
                        phys_free_page(new_pg);
                        mmu_destroy_user_as(dst_l0_pa, dst_asid);
                        return 0;
                    }
                }
            }
        }
    }
    return 1;
}

// ============================================================
// COW-клон AS.
// ============================================================

// Проходим по таблицам src, копируем промежуточные, листья — шарим.
// Возврат 1/0.
static int cow_walk(uint64_t *src, uint64_t *dst, int level) {
    for (int i = 0; i < 512; i++) {
        uint64_t entry = src[i];
        if (!(entry & PTE_VALID)) continue;

        if (level == 3) {
            uint64_t pa = entry & PTE_LEAF_PA_MASK;
            uint64_t flags = entry & PTE_LEAF_FLAGS_MASK;

            uint16_t refs = phys_get_ref((void *)PA_TO_KVA(pa));
            if (refs == 0 || refs == UINT16_MAX) return 0;

            /* Shared pages stay writable in both address spaces. */
            int shared = (flags & PTE_SW_SHARED) != 0;
            int writable = shared && entry_user_writable(entry);
            int executable = entry_user_executable(entry);
            if (!phys_mapping_add((void *)PA_TO_KVA(pa), writable,
                                  executable)) {
                return 0;
            }
            if (!shared && !(flags & PTE_AP_RDONLY)) {
                flags |= PTE_SW_COW;
            }

            uint64_t new_entry = pa | flags;
            if (!shared) new_entry |= PTE_AP_RDONLY;
            dst[i] = new_entry;
            phys_inc_ref((void *)PA_TO_KVA(pa));
        } else {
            uint8_t *new_tbl = (uint8_t *)phys_alloc_page();
            if (!new_tbl) return 0;

            mem_zero(new_tbl, PAGE_SIZE);

            uint64_t new_pa = KVA_TO_PA(new_tbl);
            dst[i] = new_pa | DESC_TABLE;

            uint64_t *src_child =
                (uint64_t *)PA_TO_KVA(entry & PTE_LEAF_PA_MASK);
            uint64_t *dst_child = (uint64_t *)new_tbl;

            if (!cow_walk(src_child, dst_child, level + 1)) {
                return 0;
            }
        }
    }

    return 1;
}

static void cow_commit_parent(uint64_t *src, const uint64_t *dst, int level) {
    for (int i = 0; i < 512; i++) {
        uint64_t child_entry = dst[i];
        if (!(child_entry & PTE_VALID)) continue;

        if (level == 3) {
            if (child_entry & PTE_SW_COW) {
                if (entry_user_writable(src[i])) {
                    void *page =
                        PA_TO_KVA(child_entry & PTE_LEAF_PA_MASK);
                    phys_mapping_remove(page, 1, 0);
                }
                src[i] |= PTE_AP_RDONLY | PTE_SW_COW;
            }
        } else {
            uint64_t *src_child =
                (uint64_t *)PA_TO_KVA(src[i] & PTE_LEAF_PA_MASK);
            const uint64_t *dst_child =
                (const uint64_t *)PA_TO_KVA(child_entry & PTE_LEAF_PA_MASK);
            cow_commit_parent(src_child, dst_child, level + 1);
        }
    }
}

static void cow_destroy_partial(uint64_t *table, int level) {
    for (int i = 0; i < 512; i++) {
        uint64_t entry = table[i];
        if (!(entry & PTE_VALID)) continue;

        void *page = PA_TO_KVA(entry & PTE_LEAF_PA_MASK);
        if (level == 3) {
            phys_mapping_remove(page, entry_user_writable(entry),
                                entry_user_executable(entry));
            phys_free_page(page);
        } else {
            cow_destroy_partial((uint64_t *)page, level + 1);
            phys_free_page(page);
        }
        table[i] = 0;
    }
}

int mmu_clone_user_as_cow(uint64_t src_l0_pa, uint16_t src_asid,
                          uint64_t dst_l0_pa, uint16_t dst_asid)
{
    if (!src_l0_pa || !dst_l0_pa || src_l0_pa == dst_l0_pa ||
        !table_is_empty((const uint64_t *)PA_TO_KVA(dst_l0_pa))) {
        return 0;
    }

    uint64_t *src_l0 = (uint64_t *)PA_TO_KVA(src_l0_pa);
    uint64_t *dst_l0 = (uint64_t *)PA_TO_KVA(dst_l0_pa);

    int ok = cow_walk(src_l0, dst_l0, 0);

    if (!ok) {
        cow_destroy_partial(dst_l0, 0);
        phys_free_page((void *)PA_TO_KVA(dst_l0_pa));
        return 0;
    }

    cow_commit_parent(src_l0, dst_l0, 0);
    dsb_sy();
    mmu_flush_asid(src_asid);
    mmu_flush_asid(dst_asid);

    return 1;
}

// ============================================================
// COW fault.
// ============================================================

// True when `va` is mapped in the user address space and writable. COW pages
// are still reported read-only; callers that want to write first run
// mmu_cow_fault(). Used by kernel-side atomics (futex PI) that cannot rely on
// the user-mode fault handler to break COW.
int mmu_user_page_writable(uint64_t ttbr0_pa, uint64_t va) {
    if (!ttbr0_pa || va >= USER_VA_LIMIT) return 0;

    uint64_t *l0 = (uint64_t *)PA_TO_KVA(ttbr0_pa);
    uint64_t e0 = l0[idx_l0(va)];
    if (!(e0 & PTE_VALID)) return 0;

    uint64_t *l1 = (uint64_t *)PA_TO_KVA(e0 & PTE_LEAF_PA_MASK);
    uint64_t e1 = l1[idx_l1(va)];
    if (!(e1 & PTE_VALID)) return 0;

    uint64_t *l2 = (uint64_t *)PA_TO_KVA(e1 & PTE_LEAF_PA_MASK);
    uint64_t e2 = l2[idx_l2(va)];
    if (!(e2 & PTE_VALID)) return 0;

    uint64_t *l3 = (uint64_t *)PA_TO_KVA(e2 & PTE_LEAF_PA_MASK);
    uint64_t entry = l3[idx_l3(va)];
    return (entry & PTE_VALID) && (entry & PTE_AP_USER_RW) &&
           !(entry & PTE_AP_RDONLY);
}

int mmu_cow_fault(uint64_t ttbr0_pa, uint16_t asid, uint64_t va) {
    if (!ttbr0_pa || va >= USER_VA_LIMIT) return 0;

    uint64_t *l0 = (uint64_t *)PA_TO_KVA(ttbr0_pa);
    uint64_t e0 = l0[idx_l0(va)];
    if (!(e0 & PTE_VALID)) return 0;

    uint64_t *l1 = (uint64_t *)PA_TO_KVA(e0 & PTE_LEAF_PA_MASK);
    uint64_t e1 = l1[idx_l1(va)];
    if (!(e1 & PTE_VALID)) return 0;

    uint64_t *l2 = (uint64_t *)PA_TO_KVA(e1 & PTE_LEAF_PA_MASK);
    uint64_t e2 = l2[idx_l2(va)];
    if (!(e2 & PTE_VALID)) return 0;

    uint64_t *l3 = (uint64_t *)PA_TO_KVA(e2 & PTE_LEAF_PA_MASK);
    uint64_t i3 = idx_l3(va);
    uint64_t entry = l3[i3];

    if (!(entry & PTE_VALID)) return 0;
    if (!(entry & PTE_SW_COW)) return 0;
    if (!(entry & PTE_AP_RDONLY)) return 0;

    uint64_t pa = entry & PTE_LEAF_PA_MASK;
    uint64_t flags = entry & PTE_LEAF_FLAGS_MASK;
    uint16_t ref = phys_get_ref((void *)PA_TO_KVA(pa));

    if (ref == 0) return 0;

    if (ref == 1) {
        uint64_t new_entry =
            pa | (flags & ~(PTE_AP_RDONLY | PTE_SW_COW));

        if (!phys_mapping_add((void *)PA_TO_KVA(pa), 1, 0)) return 0;
        l3[i3] = new_entry;
        dsb_sy();
        mmu_flush_asid(asid);
        return 1;
    }

    uint8_t *new_pg = (uint8_t *)phys_alloc_page();
    if (!new_pg) return 0;

    const uint8_t *old_pg = (const uint8_t *)PA_TO_KVA(pa);
    for (uint64_t k = 0; k < PAGE_SIZE; k++) {
        new_pg[k] = old_pg[k];
    }

    uint64_t new_pa = KVA_TO_PA(new_pg);
    uint64_t new_entry =
        new_pa | (flags & ~(PTE_AP_RDONLY | PTE_SW_COW));

    if (!phys_mapping_add(new_pg, 1, 0)) {
        phys_free_page(new_pg);
        return 0;
    }
    l3[i3] = new_entry;
    dsb_sy();
    mmu_flush_asid(asid);

    phys_mapping_remove((void *)PA_TO_KVA(pa), entry_user_writable(entry),
                        entry_user_executable(entry));
    phys_free_page((void *)PA_TO_KVA(pa));
    return 1;
}
