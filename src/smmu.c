// BrainixKernel — smmu.c
//
// ARM SMMUv3 stage-2 driver for the EL0 device services. See smmu.h for the
// model. The implementation is deliberately small: a linear stream table, a
// command queue used only for CFGI/TLBI/SYNC, and a polled event queue. It is
// not a general IOMMU framework; it enforces exactly the DMA ranges the
// capability layer granted to a supervised driver.

#include <stdint.h>
#include "smmu.h"
#include "dtb.h"
#include "mmu.h"
#include "physmem.h"
#include "pci.h"
#include "spinlock.h"
#include "task.h"
#include "sched.h"
#include "service.h"

extern void uart_puts(const char *s);
extern void uart_puthex(uint64_t v);
extern void uart_putu(uint64_t v);

#define SMMU_MAX_STREAMS   8
#define SMMU_MAX_MAPS      128
#define SMMU_CMDQ_ENTRIES  256u
#define SMMU_EVTQ_ENTRIES  128u
#define SMMU_CMDQ_LOG2     8u
#define SMMU_CMDQ_WRAP_MASK ((SMMU_CMDQ_ENTRIES << 1) - 1u)  // index + wrap bit
#define SMMU_EVTQ_LOG2     7u
#define SMMU_EVTQ_WRAP_MASK  ((SMMU_EVTQ_ENTRIES << 1) - 1u)  // index + wrap bit
#define SMMU_EVTQ_OVFL       (1u << 31)
#define SMMU_MAX_SID_BITS  10u

// Registers (ARM SMMUv3 spec).
#define SMMU_IDR0       0x000
#define SMMU_IDR1       0x004
#define SMMU_IDR5       0x014
#define SMMU_CR0        0x020
#define SMMU_CR0ACK     0x024
#define SMMU_CR1        0x028
#define SMMU_GBPA       0x044
#define SMMU_IRQ_CTRL   0x050
#define SMMU_GERROR     0x060
#define SMMU_GERRORN    0x064
#define SMMU_STRTAB_BASE      0x080
#define SMMU_STRTAB_BASE_CFG  0x088
#define SMMU_CMDQ_BASE        0x090
#define SMMU_CMDQ_PROD        0x098
#define SMMU_CMDQ_CONS        0x09c
#define SMMU_EVTQ_BASE        0x0a0
#define SMMU_EVTQ_PROD        0x0a8
#define SMMU_EVTQ_CONS        0x0ac

#define SMMU_CR0_SMMUEN   (1u << 0)
#define SMMU_CR0_EVTQEN   (1u << 2)
#define SMMU_CR0_CMDQEN   (1u << 3)
#define SMMU_GBPA_UPDATE  (1u << 31)
#define SMMU_GBPA_ABORT   (1u << 20)

#define SMMU_IDR0_S2P     (1u << 0)
#define SMMU_IDR0_ST_LVL  (3u << 27)
#define SMMU_IDR0_ST_LVL_2LVL (1u << 27)
#define SMMU_IDR1_SIDSIZE_MASK 0x3Fu
#define SMMU_IDR5_OAS_MASK 0x7u

#define SMMU_CMD_CFGI_STE       0x03
#define SMMU_CMD_TLBI_S12_VMALL 0x28
#define SMMU_CMD_SYNC           0x46

#define SMMU_EVT_TRANSLATION   0x10
#define SMMU_EVT_ADDR_SIZE     0x11
#define SMMU_EVT_ACCESS        0x12
#define SMMU_EVT_PERMISSION    0x13

#define SMMU_STE_WORDS 8

typedef struct {
    int      used;
    int      bound;
    uint32_t rid;
    uint16_t vmid;
    uint64_t task_id;
    uint64_t root_pa;
    uint64_t *root;       // KVA of the stage-2 L0
    uint32_t mapped_pages;
    int      s2_on;       // STE currently selects stage-2 translation
} smmu_stream_t;

typedef struct {
    int      used;
    void    *cs;
    uint32_t rid;
    uint64_t pa;
    uint64_t len;
    uint64_t task_id;   // owner at registration time (cs pointers are reused)
} smmu_map_t;

static uint64_t g_base;        // SMMU register KVA (0 = absent)
static uint64_t g_ecam;        // PCI ECAM KVA (for BAR -> RID)
static uint32_t g_sid_bits;
static uint32_t g_sid_count;
static uint32_t g_s2_t0sz;   // stage-2 IPA size derived from the SMMU's OAS
static uint32_t g_s2_ps;     // stage-2 output size field (IDR5.OAS)
static uint32_t g_s2_l0_bits;// IPA bits that index the stage-2 L0 table

static uint64_t g_strtab_pa;
static uint64_t *g_strtab;     // KVA, linear, g_sid_count * 64 bytes
static uint64_t g_cmdq_pa;
static uint64_t *g_cmdq;       // KVA, 256 entries * 16 bytes
static uint64_t g_evtq_pa;
static uint64_t *g_evtq;       // KVA, 128 entries * 32 bytes
static uint32_t g_cmdq_prod;
static uint32_t g_evtq_cons;

static smmu_stream_t g_streams[SMMU_MAX_STREAMS];
static smmu_map_t g_maps[SMMU_MAX_MAPS];
static spinlock_t g_smmu_lock = SPINLOCK_INIT;
static int g_faults;
static int g_overflow_logged;

static inline void dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void isb(void) { __asm__ volatile("isb" ::: "memory"); }

static uint32_t smmu_rd(uint32_t off) {
    return *(volatile uint32_t *)(g_base + off);
}
static void smmu_wr(uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(g_base + off) = val;
    dsb_sy();
}

static void zero_page(uint64_t *p, uint64_t bytes) {
    for (uint64_t i = 0; i < bytes / 8; i++) p[i] = 0;
}

static int poll_until(uint32_t off, uint32_t mask, uint32_t want) {
    for (uint32_t i = 0; i < 1000000u; i++) {
        if ((smmu_rd(off) & mask) == want) return 1;
    }
    return 0;
}

// IDR5.OAS -> output address size in bits (SMMUv3 spec values).
static uint32_t oas_to_bits(uint32_t oas) {
    switch (oas & 0x7u) {
    case 0: return 32;
    case 1: return 36;
    case 2: return 40;
    case 3: return 42;
    case 4: return 44;
    case 5: return 48;
    default: return 48;
    }
}

// ---------------------------------------------------------------------------
// Command queue
// ---------------------------------------------------------------------------
static int smmu_cmd(uint64_t d0, uint64_t d1) {
    uint32_t idx = g_cmdq_prod & (SMMU_CMDQ_ENTRIES - 1u);
    g_cmdq[idx * 2] = d0;
    g_cmdq[idx * 2 + 1] = d1;
    dsb_sy();
    // PROD/CONS keep a wrap bit above the entry index; write the full field.
    g_cmdq_prod = (g_cmdq_prod + 1u) & SMMU_CMDQ_WRAP_MASK;
    smmu_wr(SMMU_CMDQ_PROD, g_cmdq_prod);

    // Wait for the SMMU to consume it. The queue is only used at driver
    // start/teardown, so a bounded busy-wait is acceptable. One command is
    // outstanding at a time, so the queue can never overflow.
    for (uint32_t i = 0; i < 1000000u; i++) {
        uint32_t cons = smmu_rd(SMMU_CMDQ_CONS);
        if ((cons & SMMU_CMDQ_WRAP_MASK) == g_cmdq_prod) {
            return 1;
        }
    }
    uart_puts("[smmu] command queue timeout\n");
    return 0;
}

static int smmu_sync(void) {
    return smmu_cmd(SMMU_CMD_SYNC, 0);
}

static int smmu_cfgi_ste(uint32_t sid) {
    uint64_t d0 = (uint64_t)SMMU_CMD_CFGI_STE | ((uint64_t)sid << 32);
    return smmu_cmd(d0, 1) && smmu_sync();
}

static int smmu_tlbi_s12(uint16_t vmid) {
    uint64_t d0 = (uint64_t)SMMU_CMD_TLBI_S12_VMALL |
                  ((uint64_t)vmid << 32);
    return smmu_cmd(d0, 0) && smmu_sync();
}

// ---------------------------------------------------------------------------
// Stream table
// ---------------------------------------------------------------------------
static uint64_t *smmu_ste(uint32_t sid) {
    if (sid >= g_sid_count) return 0;
    return &g_strtab[(uint64_t)sid * SMMU_STE_WORDS];
}

static void smmu_ste_write(uint32_t sid, uint64_t w0, uint64_t w1,
                           uint64_t w2, uint64_t w3) {
    uint64_t *ste = smmu_ste(sid);
    if (!ste) return;
    // Publish everything except the valid/config word first, then the word
    // that makes the new configuration visible.
    ste[1] = w1;
    ste[2] = w2;
    ste[3] = w3;
    dsb_sy();
    ste[0] = w0;
    dsb_sy();
    (void)smmu_cfgi_ste(sid);
}

static int smmu_rid_for_bar(uint64_t bar_pa) {
    if (!g_ecam || !bar_pa) return -1;
    for (int bus = 0; bus < 4; bus++) {
        for (int dev = 0; dev < 32; dev++) {
            for (int fn = 0; fn < 8; fn++) {
                uint32_t id = pci_cfg_read32(g_ecam, bus, dev, fn, 0x00);
                if (id == 0 || id == 0xFFFFFFFFu) continue;
                for (int bar = 0; bar < 6; bar++) {
                    if (pci_bar_base(g_ecam, bus, dev, fn, bar) == bar_pa)
                        return (bus << 8) | (dev << 3) | fn;
                }
                uint8_t ht = pci_cfg_read8(g_ecam, bus, dev, fn, 0x0E);
                if (!(ht & 0x80)) break;
            }
        }
    }
    return -1;
}

static smmu_stream_t *smmu_stream_find(uint32_t rid) {
    for (int i = 0; i < SMMU_MAX_STREAMS; i++) {
        if (g_streams[i].used && g_streams[i].rid == rid)
            return &g_streams[i];
    }
    return 0;
}

static smmu_stream_t *smmu_stream_get(uint32_t rid) {
    smmu_stream_t *s = smmu_stream_find(rid);
    if (s) return s;

    for (int i = 0; i < SMMU_MAX_STREAMS; i++) {
        if (g_streams[i].used) continue;
        uint8_t *root = (uint8_t *)phys_alloc_page();
        if (!root) return 0;
        zero_page((uint64_t *)root, PAGE_SIZE);
        s = &g_streams[i];
        s->used = 1;
        s->bound = 0;
        s->rid = rid;
        s->vmid = (uint16_t)(i + 1);   // VMID 0 is reserved for the kernel
        s->task_id = 0;
        s->root = (uint64_t *)root;
        s->root_pa = KVA_TO_PA(root);
        s->mapped_pages = 0;
        return s;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Stage-2 page tables (4 KiB granule, 48-bit IPA, identity IPA == PA)
// ---------------------------------------------------------------------------
static uint64_t *s2_table(uint64_t pa) {
    return (uint64_t *)PA_TO_KVA(pa & 0x0000FFFFFFFFF000ull);
}

static uint64_t *s2_walk(smmu_stream_t *s, uint64_t pa, int alloc) {
    uint64_t *tbl = s->root;
    for (int level = 0; level < 3; level++) {
        uint32_t shift = 39u - (uint32_t)level * 9u;
        uint32_t idx = (uint32_t)((pa >> shift) & 0x1FFu);
        if (level == 0 && g_s2_l0_bits < 9u) {
            uint32_t mask = (g_s2_l0_bits == 0u) ? 0u :
                            ((1u << g_s2_l0_bits) - 1u);
            idx &= mask;
        }
        uint64_t desc = tbl[idx];
        if (!(desc & SMMU_S2_DESC_VALID)) {
            if (!alloc) return 0;
            uint8_t *next = (uint8_t *)phys_alloc_page();
            if (!next) return 0;
            zero_page((uint64_t *)next, PAGE_SIZE);
            tbl[idx] = smmu_s2_table_desc(KVA_TO_PA(next));
            dsb_sy();
            desc = tbl[idx];
        } else if (!(desc & SMMU_S2_DESC_TABLE)) {
            return 0;   // a block mapping where we expected a table
        }
        tbl = s2_table(desc);
    }
    return &tbl[(pa >> 12) & 0x1FFu];
}

// Returns 2 if the leaf was newly installed, 1 if it was already present.
static int s2_map_page(smmu_stream_t *s, uint64_t pa) {
    uint64_t *leaf = s2_walk(s, pa, 1);
    if (!leaf) return 0;
    if (*leaf & SMMU_S2_DESC_VALID) return 1;   // already mapped
    *leaf = smmu_s2_page_desc(pa, 1);
    dsb_sy();
    s->mapped_pages++;
    return 2;
}

static void s2_unmap_page(smmu_stream_t *s, uint64_t pa) {
    uint64_t *leaf = s2_walk(s, pa, 0);
    if (!leaf || !(*leaf & SMMU_S2_DESC_VALID)) return;
    *leaf = 0;
    dsb_sy();
    if (s->mapped_pages) s->mapped_pages--;
}

// Free every table below `tbl` (but not `tbl` itself) and clear its entries.
static void s2_clear_table(uint64_t *tbl, int level) {
    for (int i = 0; i < 512; i++) {
        uint64_t desc = tbl[i];
        if (!(desc & SMMU_S2_DESC_VALID)) continue;
        if (level < 3 && (desc & SMMU_S2_DESC_TABLE)) {
            uint64_t child_pa = desc & 0x0000FFFFFFFFF000ull;
            s2_clear_table(s2_table(child_pa), level + 1);
            phys_free_page(PA_TO_KVA(child_pa));
        }
        tbl[i] = 0;
    }
    dsb_sy();
}

// ---------------------------------------------------------------------------
// DMA range bookkeeping
// ---------------------------------------------------------------------------
static void smmu_stream_set_s2(smmu_stream_t *s, int enable) {
    if (!s->used) return;
    if (enable) {
        smmu_ste_write(s->rid, smmu_ste_s2_word0(), 0,
                       smmu_ste_s2_word2_cfg(s->vmid, g_s2_t0sz, g_s2_ps),
                       smmu_ste_s2_ttb(s->root_pa));
    } else {
        smmu_ste_write(s->rid, smmu_ste_bypass(), 0, 0, 0);
    }
}

static int smmu_map_add(void *cs, smmu_stream_t *s, uint64_t pa,
                        uint64_t len) {
    for (int i = 0; i < SMMU_MAX_MAPS; i++) {
        smmu_map_t *m = &g_maps[i];
        if (m->used && m->cs == cs && m->rid == s->rid &&
            m->pa == pa && m->len == len && m->task_id == s->task_id)
            return 2;   // already registered by the current owner
    }
    for (int i = 0; i < SMMU_MAX_MAPS; i++) {
        smmu_map_t *m = &g_maps[i];
        // A dead instance's entry for the same range may linger (its CSpace
        // address can be reused); it is safe to reclaim.
        if (m->used && !(m->cs == cs && m->rid == s->rid &&
                         m->pa == pa && m->len == len))
            continue;
        m->used = 1;
        m->cs = cs;
        m->rid = s->rid;
        m->pa = pa;
        m->len = len;
        m->task_id = s->task_id;
        return 1;
    }
    uart_puts("[smmu] DMA map table full\n");
    return 0;
}

static uint32_t smmu_map_pages(smmu_stream_t *s, uint64_t pa, uint64_t len) {
    uint64_t start = pa & ~(PAGE_SIZE - 1);
    uint64_t end = (pa + len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    uint32_t fresh = 0;
    for (uint64_t p = start; p < end; p += PAGE_SIZE) {
        if (s2_map_page(s, p) == 2) fresh++;
    }
    (void)smmu_tlbi_s12(s->vmid);
    return fresh;
}

static void smmu_unmap_pages(smmu_stream_t *s, uint64_t pa, uint64_t len) {
    uint64_t start = pa & ~(PAGE_SIZE - 1);
    uint64_t end = (pa + len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    for (uint64_t p = start; p < end; p += PAGE_SIZE)
        s2_unmap_page(s, p);
    (void)smmu_tlbi_s12(s->vmid);
}

// ---------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------
int smmu_init(uint64_t ecam_kva) {
    g_ecam = ecam_kva;
    smmu_info_t info;
    if (!dtb_get_smmu(&info)) {
        uart_puts("[smmu] not present (DMA capability gate only)\n");
        return 0;
    }
    if (info.base == 0 || info.size < 0x1000) {
        uart_puts("[smmu] bad DTB reg\n");
        return 0;
    }

    g_base = info.base + KERNEL_VA_OFFSET;
    uint32_t idr0 = smmu_rd(SMMU_IDR0);
    uint32_t idr1 = smmu_rd(SMMU_IDR1);
    uint32_t idr5 = smmu_rd(SMMU_IDR5);
    uint32_t oas = idr5 & SMMU_IDR5_OAS_MASK;
    if (oas > 5u) oas = 5u;
    g_s2_ps = oas;
    uint32_t ias_bits = oas_to_bits(oas);
    if (ias_bits > 48u) ias_bits = 48u;
    g_s2_t0sz = 64u - ias_bits;
    g_s2_l0_bits = (ias_bits > 39u) ? (ias_bits - 39u) : 0u;
    if (g_s2_l0_bits > 9u) g_s2_l0_bits = 9u;
    uart_puts("[smmu] v3 at "); uart_puthex(info.base);
    uart_puts(" idr0="); uart_puthex(idr0);
    uart_puts(" idr1="); uart_puthex(idr1);
    uart_puts(" idr5="); uart_puthex(idr5); uart_puts("\n");
    if (!(idr0 & SMMU_IDR0_S2P)) {
        uart_puts("[smmu] stage-2 not supported\n");
        g_base = 0;
        return 0;
    }
    g_sid_bits = idr1 & SMMU_IDR1_SIDSIZE_MASK;
    // A linear stream table must be physically aligned to its own size. Cap
    // the table at 1024 entries (64 KiB, 64 KiB-aligned): every PCI function
    // this kernel scans (bus 0..3, devfn 0..255) fits well inside that range,
    // and a smaller table keeps the boot-time allocation cheap.
    if (g_sid_bits > SMMU_MAX_SID_BITS) g_sid_bits = SMMU_MAX_SID_BITS;
    if (g_sid_bits < 8) g_sid_bits = 8;
    g_sid_count = 1u << g_sid_bits;

    uart_puts("[smmu] sid_bits="); uart_putu(g_sid_bits); uart_puts("\n");

    // Reset and wait until the SMMU acknowledges that it is disabled.
    smmu_wr(SMMU_CR0, 0);
    if (!poll_until(SMMU_CR0ACK, SMMU_CR0_SMMUEN | SMMU_CR0_EVTQEN |
                    SMMU_CR0_CMDQEN, 0)) {
        uart_puts("[smmu] reset timeout\n");
        g_base = 0;
        return 0;
    }
    // Streams that are not described by the stream table abort.
    smmu_wr(SMMU_GBPA, SMMU_GBPA_ABORT | SMMU_GBPA_UPDATE);
    (void)poll_until(SMMU_GBPA, SMMU_GBPA_UPDATE, 0);

    // Linear stream table. STRTAB_BASE must be aligned to the table size, so
    // over-allocate by one table's worth of pages and align the base inside
    // the contiguous run. The unused prefix/suffix is permanent (the table
    // lives for the whole boot).
    uint64_t ste_bytes = (uint64_t)g_sid_count * 64ull;
    uint64_t ste_pages = (ste_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t alloc_pages = ste_pages + ste_pages;
    uint8_t *raw = (uint8_t *)phys_alloc_pages(alloc_pages);
    if (!raw) {
        uart_puts("[smmu] stream table allocation failed\n");
        g_base = 0;
        return 0;
    }
    uint64_t raw_pa = KVA_TO_PA(raw);
    uint64_t align = ste_bytes;
    uint64_t aligned_pa = (raw_pa + align - 1) & ~(align - 1);
    g_strtab = (uint64_t *)PA_TO_KVA(aligned_pa);
    g_strtab_pa = aligned_pa;
    for (uint32_t sid = 0; sid < g_sid_count; sid++) {
        uint64_t *ste = smmu_ste(sid);
        ste[0] = smmu_ste_bypass();
        ste[1] = 0;
        ste[2] = 0;
        ste[3] = 0;
    }
    dsb_sy();

    g_cmdq = (uint64_t *)phys_alloc_pages(1);
    g_evtq = (uint64_t *)phys_alloc_pages(1);
    if (!g_cmdq || !g_evtq) {
        uart_puts("[smmu] queue allocation failed\n");
        g_base = 0;
        return 0;
    }
    zero_page(g_cmdq, PAGE_SIZE);
    zero_page(g_evtq, PAGE_SIZE);
    g_cmdq_pa = KVA_TO_PA(g_cmdq);
    g_evtq_pa = KVA_TO_PA(g_evtq);
    g_cmdq_prod = 0;
    g_evtq_cons = 0;

    smmu_wr(SMMU_STRTAB_BASE, g_strtab_pa & 0x0000FFFFFFFFC0ull);
    smmu_wr(SMMU_STRTAB_BASE_CFG, g_sid_bits);   // FMT=0 (linear), LOG2SIZE
    smmu_wr(SMMU_CMDQ_BASE, (g_cmdq_pa & 0x0000FFFFFFE0ull) | SMMU_CMDQ_LOG2);
    smmu_wr(SMMU_EVTQ_BASE, (g_evtq_pa & 0x0000FFFFFFE0ull) | SMMU_EVTQ_LOG2);
    // CR1: inner-shareable, write-back for both tables and queues.
    smmu_wr(SMMU_CR1, (3u << 10) | (1u << 8) | (1u << 6) |
                       (3u << 4) | (1u << 2) | 1u);
    smmu_wr(SMMU_IRQ_CTRL, 0);   // polled event queue
    dsb_sy();
    isb();

    uint32_t cr0 = SMMU_CR0_SMMUEN | SMMU_CR0_EVTQEN | SMMU_CR0_CMDQEN;
    smmu_wr(SMMU_CR0, cr0);
    if (!poll_until(SMMU_CR0ACK, cr0, cr0)) {
        uart_puts("[smmu] enable timeout\n");
        g_base = 0;
        return 0;
    }
    (void)smmu_sync();

    uart_puts("[smmu] enabled: stage-2 DMA isolation, ");
    uart_putu(g_sid_count); uart_puts(" streams, event queue polled\n");
    return 1;
}

int smmu_present(void) { return g_base != 0; }

int smmu_fault_count(void) { return g_faults; }

// ---------------------------------------------------------------------------
// Binding and DMA ranges
// ---------------------------------------------------------------------------
int smmu_bind_task(struct task *task, uint64_t bar_pa) {
    if (!g_base || !task) return 0;
    int rid = smmu_rid_for_bar(bar_pa);
    if (rid < 0) return 0;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_smmu_lock);
    smmu_stream_t *s = smmu_stream_get((uint32_t)rid);
    if (!s) {
        spinlock_unlock_irqrestore(&g_smmu_lock, st);
        uart_puts("[smmu] no stream slot\n");
        return 0;
    }
    // Handing a stream to a new owner starts from a clean slate: switch to
    // BYPASS first, then drop the previous instance's stage-2 tree and its
    // bookkeeping. A dying instance's teardown may run after this bind (the
    // supervisor restarts the driver before the old task is reaped), so the
    // new instance must never inherit stale windows — and the old instance's
    // teardown must not tear down the new one's.
    if (s->bound && s->task_id != task->id) {
        smmu_stream_set_s2(s, 0);
        s->s2_on = 0;
        s2_clear_table(s->root, 0);
        s->mapped_pages = 0;
        (void)smmu_tlbi_s12(s->vmid);
        for (int i = 0; i < SMMU_MAX_MAPS; i++) {
            if (g_maps[i].used && g_maps[i].rid == (uint32_t)rid) {
                g_maps[i].used = 0;
                g_maps[i].cs = 0;
                g_maps[i].task_id = 0;
            }
        }
    }
    // The driver starts with its stream in BYPASS; the first DMA buffer it
    // registers switches the stream to stage-2 translation.
    s->bound = 1;
    s->task_id = task->id;
    int added = 0;
    if (task->smmu_rid_count < TASK_SMMU_RIDS) {
        int dup = 0;
        for (uint32_t i = 0; i < task->smmu_rid_count; i++)
            if (task->smmu_rids[i] == (uint32_t)rid) dup = 1;
        if (!dup) {
            task->smmu_rids[task->smmu_rid_count++] = (uint32_t)rid;
            added = 1;
        }
    }
    spinlock_unlock_irqrestore(&g_smmu_lock, st);
    if (added) {
        uart_puts("[smmu] rid="); uart_puthex((uint64_t)rid);
        uart_puts(" bound to "); uart_puts(task->name);
        uart_puts(" (BYPASS until first DMA window)\n");
    }
    return added;
}

int smmu_bind_task_caps(struct task *task, const svc_cap_entry_t *caps,
                        int cap_count) {
    if (!g_base || !task || !caps || cap_count <= 0) return 0;
    int bound = 0;
    for (int i = 0; i < cap_count; i++) {
        if (caps[i].type == CAP_TYPE_MMIO && caps[i].object_ptr)
            bound += smmu_bind_task(task, caps[i].object_ptr);
    }
    // A DMA_BUF capability is a window the device may access on this driver's
    // behalf (gpud's swapchain framebuffer). Register it only after the MMIO
    // pass, because smmu_dma_add() needs the stream to be bound.
    for (int i = 0; i < cap_count; i++) {
        if (caps[i].type == CAP_TYPE_DMA_BUF && caps[i].object_ptr &&
            caps[i].range_len)
            bound += smmu_dma_add(task, caps[i].object_ptr,
                                  caps[i].range_len);
    }
    return bound;
}

int smmu_dma_add(struct task *task, uint64_t pa, uint64_t len) {
    if (!g_base || !task || !len || task->smmu_rid_count == 0) return 0;
    int mapped = 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_smmu_lock);
    for (uint32_t i = 0; i < task->smmu_rid_count; i++) {
        smmu_stream_t *s = smmu_stream_find(task->smmu_rids[i]);
        if (!s || !s->bound) continue;
        // The bookkeeping entry only tracks ownership for teardown; the page
        // table is the source of truth. A reincarnated task can reuse the
        // previous instance's cspace address, so an existing entry must not
        // be mistaken for "already mapped" — the old instance's teardown may
        // have cleared the tree in between. Installing the pages again is
        // idempotent (already-present leaves are left untouched).
        int fresh = smmu_map_add(task->cspace, s, pa, len);
        if (!fresh) continue;
        uint32_t installed = smmu_map_pages(s, pa, len);
        if (!s->s2_on) {
            smmu_stream_set_s2(s, 1);
            s->s2_on = 1;
        }
        if (fresh == 1 && installed) {
            uart_puts("[smmu] rid="); uart_puthex(s->rid);
            uart_puts(" stage-2 window pa="); uart_puthex(pa);
            uart_puts(" len="); uart_puthex(len); uart_puts("\n");
        }
        mapped = 1;
    }
    spinlock_unlock_irqrestore(&g_smmu_lock, st);
    return mapped;
}

// True when the stream is still owned by the task that registered the range.
// A reincarnated driver may reuse the dead instance's CSpace address, so the
// pointer alone cannot identify the owner.
static int smmu_map_live(const smmu_map_t *m) {
    smmu_stream_t *s = smmu_stream_find(m->rid);
    return s && s->task_id == m->task_id;
}

void smmu_dma_release(void *cs, uint64_t pa, uint64_t len) {
    if (!g_base || !cs) return;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_smmu_lock);
    for (int i = 0; i < SMMU_MAX_MAPS; i++) {
        smmu_map_t *m = &g_maps[i];
        if (!m->used || m->cs != cs || m->pa != pa || m->len != len)
            continue;
        if (smmu_map_live(m)) {
            smmu_stream_t *s = smmu_stream_find(m->rid);
            smmu_unmap_pages(s, pa, len);
        }
        m->used = 0;
        m->cs = 0;
        m->task_id = 0;
    }
    spinlock_unlock_irqrestore(&g_smmu_lock, st);
}

void smmu_dma_release_task(struct task *task) {
    if (!g_base || !task) return;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_smmu_lock);
    for (int i = 0; i < SMMU_MAX_MAPS; i++) {
        smmu_map_t *m = &g_maps[i];
        if (!m->used || m->task_id != task->id) continue;
        if (smmu_map_live(m)) {
            smmu_stream_t *s = smmu_stream_find(m->rid);
            smmu_unmap_pages(s, m->pa, m->len);
        }
        m->used = 0;
        m->cs = 0;
        m->task_id = 0;
    }
    spinlock_unlock_irqrestore(&g_smmu_lock, st);
}

void smmu_unbind_task(struct task *task) {
    if (!g_base || !task) return;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_smmu_lock);
    for (uint32_t i = 0; i < task->smmu_rid_count; i++) {
        smmu_stream_t *s = smmu_stream_find(task->smmu_rids[i]);
        if (!s) continue;
        // A restarted instance may already own this stream (the supervisor can
        // re-bind it before the old task's final teardown runs). Never tear
        // down a stream that now belongs to a newer instance.
        if (s->task_id != task->id) continue;
        // Free the whole stage-2 tree and start the next instance from a
        // fresh empty root. Keeping the stream in BYPASS during reset/restart
        // means an in-flight device access cannot fault-loop the new instance.
        s2_clear_table(s->root, 0);
        s->mapped_pages = 0;
        (void)smmu_tlbi_s12(s->vmid);
        smmu_stream_set_s2(s, 0);
        s->bound = 0;
        s->s2_on = 0;
        s->task_id = 0;
    }
    // Drop the map entries registered by this instance.
    for (int i = 0; i < SMMU_MAX_MAPS; i++) {
        if (g_maps[i].used && g_maps[i].task_id == task->id) {
            g_maps[i].used = 0;
            g_maps[i].cs = 0;
            g_maps[i].task_id = 0;
        }
    }
    task->smmu_rid_count = 0;
    spinlock_unlock_irqrestore(&g_smmu_lock, st);
}

// ---------------------------------------------------------------------------
// Event queue
// ---------------------------------------------------------------------------
static uint64_t smmu_fault(uint32_t sid, uint32_t ssid, int ssv,
                           uint64_t ipa, int rnw, uint8_t evt) {
    smmu_stream_t *s = smmu_stream_find(sid);
    g_faults++;
    uart_puts("[smmu] fault evt="); uart_putu(evt);
    uart_puts(" sid="); uart_puthex(sid);
    if (ssv) { uart_puts(" ssid="); uart_puthex(ssid); }
    // RnW: 1 = read, 0 = write.
    uart_puts(rnw ? " read" : " write");
    uart_puts(" ipa="); uart_puthex(ipa);
    uart_puts(s ? " -> kill service\n" : " (unowned stream)\n");
    return (s && s->task_id) ? s->task_id : 0;
}

int smmu_poll(void) {
    if (!g_base) return 0;
    int handled = 0;
    uint64_t kill_ids[SMMU_EVTQ_ENTRIES];
    int kill_count = 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_smmu_lock);
    // EVTQ_PROD/CONS carry a wrap bit above the entry index (bit 7 for a
    // 128-entry queue), so the whole index+wrap field must be compared and
    // written back. Masking with entries-1 drops the wrap bit and makes a
    // producer exactly one lap ahead look empty.
    uint32_t prod = smmu_rd(SMMU_EVTQ_PROD);
    if (prod & SMMU_EVTQ_OVFL) {
        if (!g_overflow_logged) {
            uart_puts("[smmu] event queue overflow\n");
            g_overflow_logged = 1;
        }
        // Acknowledge overflow by advancing to the producer position.
        g_evtq_cons = prod & SMMU_EVTQ_WRAP_MASK;
        smmu_wr(SMMU_EVTQ_CONS, g_evtq_cons);
        prod = smmu_rd(SMMU_EVTQ_PROD);
    }
    while ((g_evtq_cons & SMMU_EVTQ_WRAP_MASK) !=
           (prod & SMMU_EVTQ_WRAP_MASK)) {
        uint32_t idx = g_evtq_cons & (SMMU_EVTQ_ENTRIES - 1u);
        volatile uint64_t *e = &g_evtq[idx * 4];
        uint64_t d0 = e[0], d1 = e[1], d2 = e[2];
        uint8_t evt = (uint8_t)(d0 & 0xFFu);
        uint32_t sid = (uint32_t)(d0 >> 32);
        uint32_t ssid = (uint32_t)((d0 >> 12) & 0xFFFFFu);
        int ssv = (d0 >> 11) & 1;
        int rnw = (int)((d1 >> 35) & 1);
        // ADDR is the faulting input address for stage-2 faults.
        uint64_t ipa = d2;
        uint64_t id = smmu_fault(sid, ssid, ssv, ipa, rnw, evt);
        if (id && kill_count < (int)SMMU_EVTQ_ENTRIES) {
            // One kill per task: a single rejected DMA can fill the queue
            // with events for every word of the buffer.
            int seen = 0;
            for (int k = 0; k < kill_count; k++)
                if (kill_ids[k] == id) { seen = 1; break; }
            if (!seen) kill_ids[kill_count++] = id;
        }
        g_evtq_cons = (g_evtq_cons + 1u) & SMMU_EVTQ_WRAP_MASK;
        smmu_wr(SMMU_EVTQ_CONS, g_evtq_cons);
        handled++;
    }
    spinlock_unlock_irqrestore(&g_smmu_lock, st);

    // Kill outside the SMMU lock: the service teardown path purges its sbufs,
    // which calls back into smmu_dma_release().
    for (int i = 0; i < kill_count; i++)
        (void)sched_kill_task(kill_ids[i], 128 + 11 /* SIGSEGV */);
    return handled;
}
