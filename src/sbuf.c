// BrainixKernel — sbuf.c
//
// Shared zero-copy buffer subsystem (Stage 6 roadmap). See sbuf.h for the
// model. A buffer is a contiguous region of pinned physical pages authorized by
// a CAP_TYPE_SBUF capability; a task maps a window into its own address space
// and reads/writes it directly (no kernel copy on the data path). The
// capability carries the buffer base and bounded range_len; every map/access is
// gated on the live capability (type, rights, generation-checked lookup, and an
// overflow-safe [offset, offset+len) subset of [0, range_len) bounds check).
//
// Lifetime: the buffer is ref-counted per live mapping. Revoking the
// CAP_TYPE_SBUF capability (SYS_SBUF_DESTROY, SYS_CAP_REVOKE / SYS_CAP_DELETE,
// or a whole-CSpace revoke on task death / service reincarnation) unmaps every
// mapping the CSpace holds into the buffer and drops their refs; the physical
// pages are freed only when the last reference is dropped, so a revoked or
// dead task never leaves a dangling mapped window behind.
//
// The capability is minted without CAP_RIGHT_DERIVE, so it cannot be derived
// (no privilege escalation or multi-holder aliasing): the buffer is owned by
// exactly the CSpace that holds the minted capability, and only that CSpace can
// map it. W^X is enforced by mmu_map_user_page_prot (a writable window is never
// executable).

#define _POSIX_C_SOURCE 200112L   // posix_memalign for the host harness
#include "sbuf.h"
#include "spinlock.h"
#include "mmu.h"
#include "physmem.h"
#include <stddef.h>
#ifndef SBUF_HOST_TEST
#include "sched.h"
#include "smmu.h"
#endif
#ifdef SBUF_HOST_TEST
#include <stdlib.h>
#include <string.h>
#endif

// PAGE_SIZE is defined by mmu.h / the platform; fall back for the host test.
#ifndef PAGE_SIZE
#define PAGE_SIZE 4096
#endif

typedef struct {
    uint8_t  used;
    uint64_t base_pa;     // physical base (also the capability object_ptr)
    void    *base_kva;    // kernel VA of the base (host: heap pointer)
    uint64_t range_len;   // bytes
    uint32_t page_count;
    uint32_t refs;        // number of live mappings
    uint8_t  dying;       // set on purge: free when refs hits 0
    cspace_t *owner_cspace;
} sbuf_t;

typedef struct {
    uint8_t   used;
    cspace_t *cspace;     // CSpace that owns the mapping
    uint64_t  base_pa;    // buffer base (identifies the buffer)
    uint64_t  va;         // user VA where the window is mapped
    uint64_t  offset;     // window offset within the buffer
    uint64_t  len;        // window length
    uint64_t  ttbr0_pa;   // to unmap
    uint16_t  asid;
} sbuf_map_t;

static sbuf_t     g_buffers[SBUF_MAX];
static sbuf_map_t g_maps[SBUF_MAX_MAPS];
static spinlock_t g_sbuf_lock = SPINLOCK_INIT;


// ---------------------------------------------------------------------------
// Physical allocation / MMU mapping shims. The kernel uses physmem + the MMU;
// the host harness (SBUF_HOST_TEST) substitutes host memory and no-op mapping so
// the gate and lifetime logic are exercised identically.
// ---------------------------------------------------------------------------
#ifndef SBUF_HOST_TEST

static void *sbuf_alloc_pages(uint64_t n) {
    return phys_alloc_pages(n);
}

static void sbuf_free_pages(void *kva, uint64_t n) {
    for (uint64_t i = 0; i < n; i++)
        phys_free_page((void *)((uint8_t *)kva + i * PAGE_SIZE));
}

static int sbuf_map_window(uint64_t ttbr0_pa, uint64_t va, uint64_t base_pa,
                           uint32_t page_count, uint16_t asid) {
    for (uint32_t i = 0; i < page_count; i++) {
        uint64_t pa = base_pa + (uint64_t)i * PAGE_SIZE;
        void *kva = (void *)PA_TO_KVA(pa);
        phys_inc_ref(kva);
        if (!mmu_map_user_page_prot(ttbr0_pa, va + (uint64_t)i * PAGE_SIZE,
                                    pa, VM_READ | VM_WRITE, asid)) {
            // Roll back: this page was inc_ref'd but not mapped.
            phys_free_page(kva);
            for (uint32_t j = 0; j < i; j++)
                mmu_unmap_user_page(ttbr0_pa,
                                    va + (uint64_t)j * PAGE_SIZE, asid);
            return 0;
        }
    }
    return 1;
}

static void sbuf_unmap_window(uint64_t ttbr0_pa, uint64_t va,
                              uint32_t page_count, uint16_t asid) {
    for (uint32_t i = 0; i < page_count; i++)
        mmu_unmap_user_page(ttbr0_pa, va + (uint64_t)i * PAGE_SIZE, asid);
}

#else // SBUF_HOST_TEST

static void *sbuf_alloc_pages(uint64_t n) {
    size_t bytes = (size_t)n * PAGE_SIZE;
    void *p = NULL;
    if (posix_memalign(&p, PAGE_SIZE, bytes) != 0) return NULL;
    memset(p, 0, bytes);
    return p;
}

static void sbuf_free_pages(void *kva, uint64_t n) {
    (void)n;
    free(kva);
}

static int sbuf_map_window(uint64_t ttbr0_pa, uint64_t va, uint64_t base_pa,
                           uint32_t page_count, uint16_t asid) {
    (void)ttbr0_pa; (void)va; (void)base_pa; (void)page_count; (void)asid;
    return 1;   // host: no real AS; the buffer memory is the backing store.
}

static void sbuf_unmap_window(uint64_t ttbr0_pa, uint64_t va,
                              uint32_t page_count, uint16_t asid) {
    (void)ttbr0_pa; (void)va; (void)page_count; (void)asid;
}

#endif // SBUF_HOST_TEST

// ---------------------------------------------------------------------------
// Capability gate
// ---------------------------------------------------------------------------
static int64_t sbuf_gate(cspace_t *cs, uint32_t cap_idx, uint64_t offset,
                         uint64_t len, uint32_t access_right) {
    if (!cs || cap_idx >= CSPACE_SIZE) return SBUF_EPERM;
    // Only READ and/or WRITE are valid access rights for a shared buffer.
    if (access_right == 0 ||
        (access_right & ~(CAP_RIGHT_READ | CAP_RIGHT_WRITE)) != 0)
        return SBUF_EPERM;
    if (len == 0) return SBUF_EBIG;   // zero-length access is meaningless

    cap_t c;
    if (cap_lookup(cs, cap_idx, &c) != 0) return SBUF_ENOENT;   // dead slot
    if (c.type != CAP_TYPE_SBUF) return SBUF_EPERM;
    if ((c.rights & access_right) != access_right) return SBUF_EPERM;
    // Bounds: [offset, offset+len) must lie inside [0, range_len). The
    // subtraction form is overflow-safe: offset <= range_len first, then
    // len <= range_len - offset.
    if (offset > c.range_len) return SBUF_EBIG;
    if (len > c.range_len - offset) return SBUF_EBIG;
    uint64_t base = c.object_ptr + offset;
    // Defensive: the base must not wrap, and must not equal the denial sentinel.
    if (base < c.object_ptr || base == UINT64_MAX) return SBUF_EBIG;
    return (int64_t)base;
}

static sbuf_t *sbuf_find_by_pa(uint64_t base_pa) {
    if (base_pa == 0) return NULL;
    for (int i = 0; i < SBUF_MAX; i++)
        if (g_buffers[i].used && g_buffers[i].base_pa == base_pa)
            return &g_buffers[i];
    return NULL;
}

static void sbuf_free_locked(sbuf_t *b) {
    // Drop the SMMU stage-2 window first: once the pages are freed and
    // possibly reused, the device must no longer be able to reach them.
#ifndef SBUF_HOST_TEST
    if (b->owner_cspace && b->base_pa && b->range_len)
        smmu_dma_release(b->owner_cspace, b->base_pa, b->range_len);
#endif
    sbuf_free_pages(b->base_kva, b->page_count);
    b->used = 0;
    b->base_pa = 0;
    b->base_kva = NULL;
    b->range_len = 0;
    b->page_count = 0;
    b->refs = 0;
    b->dying = 0;
    b->owner_cspace = NULL;
}

// Unmap every mapping of buffer `b` owned by `cs` (if cs is non-NULL) or every
// mapping of `b` (if cs is NULL), dropping refs. Must hold g_sbuf_lock.
static void sbuf_unmap_buffer_locked(sbuf_t *b, cspace_t *cs) {
    for (int i = 0; i < SBUF_MAX_MAPS; i++) {
        sbuf_map_t *m = &g_maps[i];
        if (!m->used || m->base_pa != b->base_pa) continue;
        if (cs && m->cspace != cs) continue;
        sbuf_unmap_window(m->ttbr0_pa, m->va, b->page_count, m->asid);
        if (b->refs > 0) b->refs--;
        m->used = 0;
        m->cspace = NULL;
        m->base_pa = 0;
        m->va = 0;
        m->offset = 0;
        m->len = 0;
        m->ttbr0_pa = 0;
        m->asid = 0;
    }
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
void sbuf_stats(uint32_t *live, uint64_t *bytes) {
    uint32_t n = 0;
    uint64_t b = 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_sbuf_lock);
    for (int i = 0; i < SBUF_MAX; i++) {
        if (!g_buffers[i].used || g_buffers[i].dying) continue;
        n++;
        b += g_buffers[i].range_len;
    }
    spinlock_unlock_irqrestore(&g_sbuf_lock, st);
    if (live) *live = n;
    if (bytes) *bytes = b;
}

void sbuf_init(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_sbuf_lock);
    for (int i = 0; i < SBUF_MAX; i++) {
        g_buffers[i].used = 0;
        g_buffers[i].base_pa = 0;
        g_buffers[i].base_kva = NULL;
        g_buffers[i].range_len = 0;
        g_buffers[i].page_count = 0;
        g_buffers[i].refs = 0;
        g_buffers[i].dying = 0;
        g_buffers[i].owner_cspace = NULL;
    }
    for (int i = 0; i < SBUF_MAX_MAPS; i++) {
        g_maps[i].used = 0;
        g_maps[i].cspace = NULL;
        g_maps[i].base_pa = 0;
        g_maps[i].va = 0;
        g_maps[i].offset = 0;
        g_maps[i].len = 0;
        g_maps[i].ttbr0_pa = 0;
        g_maps[i].asid = 0;
    }
    spinlock_unlock_irqrestore(&g_sbuf_lock, st);
}

int sbuf_create(cspace_t *cs, uint64_t len, uint32_t rights,
                uint32_t *out_cap_idx) {
    if (!cs || !out_cap_idx) return SBUF_EINVAL;
    if (len == 0 || len > (uint64_t)SBUF_MAX_LEN) return SBUF_EBIG;
    // `rights` is the access right set (READ and/or WRITE). The minted
    // capability always adds CAP_RIGHT_REVOKE so the owner can destroy its own
    // buffer (otherwise it would leak), and never adds DERIVE (so it cannot be
    // derived and the buffer stays single-owner).
    if (rights == 0 || (rights & ~(CAP_RIGHT_READ | CAP_RIGHT_WRITE)) != 0)
        return SBUF_EPERM;
    rights |= CAP_RIGHT_REVOKE;

    uint64_t bytes = (len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    uint32_t page_count = (uint32_t)(bytes / PAGE_SIZE);
    void *kva = sbuf_alloc_pages(page_count);
    if (!kva) return SBUF_EBUSY;

    uint64_t base_pa;
#ifndef SBUF_HOST_TEST
    base_pa = (uint64_t)KVA_TO_PA(kva);
#else
    base_pa = (uint64_t)(uintptr_t)kva;   // host: use the heap pointer as base
#endif
    if (base_pa == 0 || base_pa == UINT64_MAX) {
        sbuf_free_pages(kva, page_count);
        return SBUF_EINVAL;
    }

    // Reserve a buffer slot atomically (used=1, base_pa=0 sentinel, owner set)
    // before minting the capability, so two concurrent creators cannot both
    // claim the same slot. The slot is published (base_pa/base_kva filled) only
    // after the capability is minted. A reserved slot has base_pa==0, so
    // sbuf_find_by_pa and a concurrent purge (which skips base_kva==NULL) never
    // touch a not-yet-published buffer.
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_sbuf_lock);
    int slot = -1;
    for (int i = 0; i < SBUF_MAX; i++) {
        if (!g_buffers[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        spinlock_unlock_irqrestore(&g_sbuf_lock, st);
        sbuf_free_pages(kva, page_count);
        return SBUF_EBUSY;
    }
    g_buffers[slot].used = 1;
    g_buffers[slot].base_pa = 0;        // sentinel: not yet published
    g_buffers[slot].base_kva = NULL;
    g_buffers[slot].refs = 0;
    g_buffers[slot].dying = 0;
    g_buffers[slot].owner_cspace = cs;
    spinlock_unlock_irqrestore(&g_sbuf_lock, st);

    uint32_t cap_idx = 0;
    if (cspace_insert_ranged(cs, CAP_TYPE_SBUF, base_pa, bytes, rights,
                             &cap_idx) != 0) {
        st = spinlock_lock_irqsave(&g_sbuf_lock);
        g_buffers[slot].used = 0;
        g_buffers[slot].owner_cspace = NULL;
        spinlock_unlock_irqrestore(&g_sbuf_lock, st);
        sbuf_free_pages(kva, page_count);
        return SBUF_EBUSY;   // CSpace exhausted
    }

    st = spinlock_lock_irqsave(&g_sbuf_lock);
    sbuf_t *b = &g_buffers[slot];
    b->base_pa = base_pa;   // publish
    b->base_kva = kva;
    b->range_len = bytes;
    b->page_count = page_count;
    spinlock_unlock_irqrestore(&g_sbuf_lock, st);

    // If the owner is a supervised device driver, this buffer is a DMA window
    // its device may access. Register it with the SMMU (identity IPA==PA) and
    // switch the driver's stream from BYPASS to stage-2 translation. Buffers
    // created by non-driver tasks have no bound stream and are skipped.
#ifndef SBUF_HOST_TEST
    {
        task_t *owner = sched_current();
        if (owner && owner->cspace == cs)
            (void)smmu_dma_add(owner, base_pa, bytes);
    }
#endif

    *out_cap_idx = cap_idx;
    return SBUF_OK;
}

int sbuf_map(cspace_t *cs, uint32_t cap_idx, uint64_t va, uint64_t offset,
             uint64_t len, uint32_t access_right, uint64_t ttbr0_pa,
             uint16_t asid, uint64_t *out_va) {
    if (!cs || !out_va) return SBUF_EINVAL;
    if (access_right == 0 ||
        (access_right & ~(CAP_RIGHT_READ | CAP_RIGHT_WRITE)) != 0)
        return SBUF_EPERM;
    if (len == 0) return SBUF_EBIG;
    if ((va & (PAGE_SIZE - 1)) || (offset & (PAGE_SIZE - 1)) ||
        (len & (PAGE_SIZE - 1)))
        return SBUF_EINVAL;   // page-aligned window only
    if (!ttbr0_pa) return SBUF_EINVAL;

    int64_t base = sbuf_gate(cs, cap_idx, offset, len, access_right);
    if (base < 0) return (int)base;

    uint64_t base_pa = (uint64_t)base - offset;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_sbuf_lock);
    sbuf_t *b = sbuf_find_by_pa(base_pa);
    if (!b || b->owner_cspace != cs) {
        spinlock_unlock_irqrestore(&g_sbuf_lock, st);
        return SBUF_ENOENT;
    }
    uint32_t page_count = (uint32_t)(len / PAGE_SIZE);
    if (b->refs == UINT32_MAX) {
        spinlock_unlock_irqrestore(&g_sbuf_lock, st);
        return SBUF_EBUSY;
    }
    // Find a free mapping slot.
    int ms = -1;
    for (int i = 0; i < SBUF_MAX_MAPS; i++) {
        if (!g_maps[i].used) { ms = i; break; }
    }
    if (ms < 0) {
        spinlock_unlock_irqrestore(&g_sbuf_lock, st);
        return SBUF_EBUSY;
    }
    b->refs++;
    g_maps[ms].used = 1;
    g_maps[ms].cspace = cs;
    g_maps[ms].base_pa = base_pa;
    g_maps[ms].va = va;
    g_maps[ms].offset = offset;
    g_maps[ms].len = len;
    g_maps[ms].ttbr0_pa = ttbr0_pa;
    g_maps[ms].asid = asid;
    spinlock_unlock_irqrestore(&g_sbuf_lock, st);

    // Map the window (outside the sbuf lock: mmu/phys take their own locks).
    if (!sbuf_map_window(ttbr0_pa, va, base_pa + offset, page_count, asid)) {
        st = spinlock_lock_irqsave(&g_sbuf_lock);
        g_maps[ms].used = 0;
        if (b->refs > 0) b->refs--;
        if (b->dying && b->refs == 0) sbuf_free_locked(b);
        spinlock_unlock_irqrestore(&g_sbuf_lock, st);
        return SBUF_EBUSY;
    }

    *out_va = va;
    return SBUF_OK;
}

int sbuf_unmap(cspace_t *cs, uint64_t va) {
    if (!cs) return SBUF_EINVAL;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_sbuf_lock);
    int ms = -1;
    for (int i = 0; i < SBUF_MAX_MAPS; i++) {
        if (g_maps[i].used && g_maps[i].cspace == cs &&
            g_maps[i].va == va) {
            ms = i;
            break;
        }
    }
    if (ms < 0) {
        spinlock_unlock_irqrestore(&g_sbuf_lock, st);
        return SBUF_ENOENT;
    }
    sbuf_map_t *m = &g_maps[ms];
    sbuf_t *b = sbuf_find_by_pa(m->base_pa);
    uint64_t ttbr0_pa = m->ttbr0_pa;
    uint16_t asid = m->asid;
    uint32_t page_count = b ? b->page_count : 0;
    m->used = 0;
    m->cspace = NULL;
    m->base_pa = 0;
    m->va = 0;
    m->offset = 0;
    m->len = 0;
    m->ttbr0_pa = 0;
    m->asid = 0;
    if (b) {
        if (b->refs > 0) b->refs--;
        if (b->dying && b->refs == 0) sbuf_free_locked(b);
    }
    spinlock_unlock_irqrestore(&g_sbuf_lock, st);

    if (page_count)
        sbuf_unmap_window(ttbr0_pa, va, page_count, asid);
    return SBUF_OK;
}

int64_t sbuf_access(cspace_t *cs, uint32_t cap_idx, uint64_t offset,
                    uint64_t len, uint32_t access_right) {
    return sbuf_gate(cs, cap_idx, offset, len, access_right);
}

int sbuf_destroy(cspace_t *cs, uint32_t cap_idx) {
    if (!cs || cap_idx >= CSPACE_SIZE) return SBUF_EPERM;
    cap_t c;
    if (cap_lookup(cs, cap_idx, &c) != 0) return SBUF_ENOENT;
    if (c.type != CAP_TYPE_SBUF) return SBUF_EPERM;
    if ((c.rights & CAP_RIGHT_REVOKE) == 0) return SBUF_EPERM;

    uint64_t base_pa = c.object_ptr;
    // Revoke the capability first so no concurrent access can touch the buffer
    // after this point (the gate's cap_lookup then fails).
    if (cap_revoke(cs, cap_idx, CAP_RIGHT_REVOKE) != 0) return SBUF_EPERM;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_sbuf_lock);
    sbuf_t *b = sbuf_find_by_pa(base_pa);
    if (!b || b->owner_cspace != cs) {
        spinlock_unlock_irqrestore(&g_sbuf_lock, st);
        return SBUF_ENOENT;   // already torn down
    }
    // Unmap every mapping the owner holds into the buffer and drop refs.
    sbuf_unmap_buffer_locked(b, cs);
    b->dying = 1;
    if (b->refs == 0) sbuf_free_locked(b);
    spinlock_unlock_irqrestore(&g_sbuf_lock, st);
    return SBUF_OK;
}

void sbuf_purge_slot(cspace_t *cs, uint64_t base_pa) {
    if (!cs) return;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_sbuf_lock);
    sbuf_t *b = sbuf_find_by_pa(base_pa);
    if (!b || b->owner_cspace != cs) {
        spinlock_unlock_irqrestore(&g_sbuf_lock, st);
        return;
    }
    sbuf_unmap_buffer_locked(b, cs);
    b->dying = 1;
    if (b->refs == 0) sbuf_free_locked(b);
    spinlock_unlock_irqrestore(&g_sbuf_lock, st);
}

void sbuf_purge_cspace(cspace_t *cs) {
    if (!cs) return;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_sbuf_lock);
    // Free every buffer owned by `cs`: unmap all its mappings (all owned by
    // `cs`, since a CAP_TYPE_SBUF is never derived), drop refs, and free the
    // pages once the last reference is gone.
    for (int i = 0; i < SBUF_MAX; i++) {
        sbuf_t *b = &g_buffers[i];
        if (!b->used || b->owner_cspace != cs) continue;
        // Skip a reserved slot (published with base_kva only after the
        // capability is minted): its pages are not yet published.
        if (b->base_kva == NULL) continue;
        sbuf_unmap_buffer_locked(b, cs);
        b->dying = 1;
        if (b->refs == 0) sbuf_free_locked(b);
    }
    spinlock_unlock_irqrestore(&g_sbuf_lock, st);
}
