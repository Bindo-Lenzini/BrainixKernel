// BrainixKernel — ipc_ring.c
//
// Zero-copy IPC ring channel subsystem. See ipc_ring.h for the capability and
// lifetime model, and include/ipc_ring_proto.h for the shared-memory layout.
//
// Data path: the producer and consumer each map the ring's pinned pages into
// their own address space and exchange payload bytes directly through that
// shared mapping. The kernel copies nothing on the data path: it allocates the
// pages once, installs/removes mappings, gates operations on endpoint
// capabilities, and provides the doorbell/wait wakeup path. Consumer data pages
// are mapped read-only; only the control page is writable for both ends.

#define _POSIX_C_SOURCE 200112L   // posix_memalign for the host harness
#include <stddef.h>
#include "ipc_ring.h"
#include "spinlock.h"

#ifdef IPC_RING_HOST_TEST
#include <stdlib.h>
#include <string.h>
#endif

// PAGE_SIZE / USER_* / VM_* come from physmem.h and mmu.h (MMU_HOST_TEST on
// the host).
#include "mmu.h"
#include "physmem.h"

typedef struct {
    uint8_t   used;
    uint8_t   publishing;   // reserved while endpoint capabilities are minted
    uint64_t  id;           // unique ring object id (capability object_ptr)
    uint8_t  *base_kva;     // kernel VA of the pinned pages (host: heap)
    uint64_t  base_pa;      // physical base (host: heap pointer value)
    uint32_t  page_count;
    uint32_t  entries;
    uint32_t  slot_size;
    uint32_t  total_len;
    uint32_t  io_refs;      // in-flight map/unmap ops pinning this ring
    cspace_t *owner[2];     // CSpace that owns each endpoint role
    uint8_t   end_active[2];
    uint8_t   map_state[2]; // 0 none, 1 mapping, 2 mapped, 3 unmapping
    uint8_t   map_orphan[2];// mapped window whose end closed; drain unmaps it
    uint64_t  map_va[2];
    uint64_t  map_ttbr0[2];
    uint16_t  map_asid[2];
} ipc_ring_t;

static ipc_ring_t g_rings[IPC_RING_MAX];
static spinlock_t g_ring_lock = SPINLOCK_INIT;
static uint64_t g_next_ring_id = 1;

// ---------------------------------------------------------------------------
// Page allocation / mapping shims. The kernel uses physmem + the MMU; the host
// harness substitutes heap memory and a simulated page table so the exact
// capability/gate/protocol logic is exercised identically (and so tests can
// resolve mapped VAs to the shared backing pages and observe protections).
// ---------------------------------------------------------------------------
#ifdef IPC_RING_HOST_TEST

#define RING_HOST_REGION_MAX 96

typedef struct {
    uint8_t  used;
    uint64_t va;
    uint8_t *base_kva;
    uint32_t page_count;
    uint32_t ctrl_prot;
    uint32_t data_prot;
} ring_host_region_t;

static ring_host_region_t g_host_regions[RING_HOST_REGION_MAX];
static spinlock_t g_host_region_lock = SPINLOCK_INIT;
static int g_host_alloc_regions;
static int g_host_alloc_pages;

static void *ring_alloc_pages(uint32_t n) {
    if (n == 0) return NULL;
    void *p = NULL;
    if (posix_memalign(&p, PAGE_SIZE, (size_t)n * PAGE_SIZE) != 0) return NULL;
    memset(p, 0, (size_t)n * PAGE_SIZE);
    __atomic_add_fetch(&g_host_alloc_regions, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_host_alloc_pages, (int)n, __ATOMIC_RELAXED);
    return p;
}

static void ring_free_pages(void *kva, uint32_t n) {
    if (!kva) return;
    __atomic_sub_fetch(&g_host_alloc_regions, 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&g_host_alloc_pages, (int)n, __ATOMIC_RELAXED);
    free(kva);
}

static int ring_map_window(uint64_t ttbr0_pa, uint64_t va, uint8_t *base_kva,
                           uint32_t page_count, uint32_t ctrl_prot,
                           uint32_t data_prot, uint16_t asid) {
    (void)ttbr0_pa; (void)asid;
    if (!base_kva || page_count == 0) return 0;
    uint64_t end = va + (uint64_t)page_count * PAGE_SIZE;
    if (end < va) return 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_host_region_lock);
    int rc = 0;
    // Reject overlapping mappings (defensive; the kernel MMU does the same).
    for (int i = 0; i < RING_HOST_REGION_MAX; i++) {
        if (!g_host_regions[i].used) continue;
        uint64_t rstart = g_host_regions[i].va;
        uint64_t rend = rstart +
            (uint64_t)g_host_regions[i].page_count * PAGE_SIZE;
        if (va < rend && rstart < end) goto out;
    }
    for (int i = 0; i < RING_HOST_REGION_MAX; i++) {
        if (g_host_regions[i].used) continue;
        g_host_regions[i].used = 1;
        g_host_regions[i].va = va;
        g_host_regions[i].base_kva = base_kva;
        g_host_regions[i].page_count = page_count;
        g_host_regions[i].ctrl_prot = ctrl_prot;
        g_host_regions[i].data_prot = data_prot;
        rc = 1;
        break;
    }
out:
    spinlock_unlock_irqrestore(&g_host_region_lock, st);
    return rc;
}

static void ring_unmap_window(uint64_t ttbr0_pa, uint64_t va,
                              uint8_t *base_kva, uint32_t page_count,
                              uint16_t asid) {
    (void)ttbr0_pa; (void)base_kva; (void)page_count; (void)asid;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_host_region_lock);
    for (int i = 0; i < RING_HOST_REGION_MAX; i++) {
        if (g_host_regions[i].used && g_host_regions[i].va == va) {
            g_host_regions[i].used = 0;
            g_host_regions[i].va = 0;
            g_host_regions[i].base_kva = NULL;
            g_host_regions[i].page_count = 0;
            break;
        }
    }
    spinlock_unlock_irqrestore(&g_host_region_lock, st);
}

#else // kernel build

static void ring_zero(void *p, uint64_t n) {
    uint64_t *w = (uint64_t *)p;
    for (uint64_t i = 0; i < n / 8; i++) w[i] = 0;
}

static void *ring_alloc_pages(uint32_t n) {
    void *kva = phys_alloc_pages(n);
    if (!kva) return NULL;
    // Zero the whole mapping before exposing it to user space: these pages are
    // newly mapped into both endpoints, so stale RAM contents must not leak.
    ring_zero(kva, (uint64_t)n * PAGE_SIZE);
    return kva;
}

static void ring_free_pages(void *kva, uint32_t n) {
    if (!kva) return;
    uint8_t *base = (uint8_t *)kva;
    for (uint32_t i = 0; i < n; i++)
        phys_free_page(base + (uint64_t)i * PAGE_SIZE);
}

static int ring_map_window(uint64_t ttbr0_pa, uint64_t va, uint8_t *base_kva,
                           uint32_t page_count, uint32_t ctrl_prot,
                           uint32_t data_prot, uint16_t asid) {
    for (uint32_t i = 0; i < page_count; i++) {
        uint8_t *page_kva = base_kva + (uint64_t)i * PAGE_SIZE;
        uint32_t prot = (i == 0) ? ctrl_prot : data_prot;
        phys_inc_ref(page_kva);
        if (!mmu_map_user_page_prot(ttbr0_pa, va + (uint64_t)i * PAGE_SIZE,
                                    KVA_TO_PA(page_kva), prot, asid)) {
            // Roll back: this page was inc_ref'd but not mapped.
            phys_free_page(page_kva);
            for (uint32_t j = 0; j < i; j++)
                mmu_unmap_user_page(ttbr0_pa, va + (uint64_t)j * PAGE_SIZE,
                                    asid);
            return 0;
        }
    }
    return 1;
}

static void ring_unmap_window(uint64_t ttbr0_pa, uint64_t va,
                              uint8_t *base_kva, uint32_t page_count,
                              uint16_t asid) {
    (void)base_kva;
    for (uint32_t i = 0; i < page_count; i++)
        mmu_unmap_user_page(ttbr0_pa, va + (uint64_t)i * PAGE_SIZE, asid);
}

#endif // IPC_RING_HOST_TEST

// ---------------------------------------------------------------------------
// Table helpers (callers hold g_ring_lock unless noted)
// ---------------------------------------------------------------------------
static ipc_ring_t *ring_find_by_id_locked(uint64_t id) {
    if (id == 0) return NULL;
    for (int i = 0; i < IPC_RING_MAX; i++) {
        if (g_rings[i].used && g_rings[i].id == id) return &g_rings[i];
    }
    return NULL;
}

static void ring_clear_slot_locked(ipc_ring_t *r) {
    r->used = 0;
    r->publishing = 0;
    r->id = 0;
    r->base_kva = NULL;
    r->base_pa = 0;
    r->page_count = 0;
    r->entries = 0;
    r->slot_size = 0;
    r->total_len = 0;
    r->io_refs = 0;
    r->owner[0] = NULL;
    r->owner[1] = NULL;
    r->end_active[0] = 0;
    r->end_active[1] = 0;
    r->map_state[0] = 0;
    r->map_state[1] = 0;
    r->map_orphan[0] = 0;
    r->map_orphan[1] = 0;
    r->map_va[0] = 0;
    r->map_va[1] = 0;
    r->map_ttbr0[0] = 0;
    r->map_ttbr0[1] = 0;
    r->map_asid[0] = 0;
    r->map_asid[1] = 0;
}

static void ring_free_locked(ipc_ring_t *r) {
    uint8_t *kva = r->base_kva;
    uint32_t pages = r->page_count;
    ring_clear_slot_locked(r);
    ring_free_pages(kva, pages);
}

static void ring_maybe_free_locked(ipc_ring_t *r) {
    if (r->used && !r->publishing && !r->end_active[0] && !r->end_active[1] &&
        r->io_refs == 0 && r->map_state[0] == 0 && r->map_state[1] == 0 &&
        !r->map_orphan[0] && !r->map_orphan[1])
        ring_free_locked(r);
}

// Look up the live capability via the CSpace gate (cs lock acquired and
// released inside cap_lookup, before g_ring_lock is taken).
static int ring_lookup_cap(cspace_t *cs, uint32_t cap_idx, cap_t *out,
                           uint32_t *out_role) {
    if (!cs || !out || !out_role || cap_idx >= CSPACE_SIZE)
        return IPC_RING_EPERM;
    cap_t c;
    if (cap_lookup(cs, cap_idx, &c) != 0) return IPC_RING_ENOENT;
    if (c.type != CAP_TYPE_IPC_RING) return IPC_RING_EPERM;
    int role = ipc_ring_role_from_rights(c.rights);
    if (role < 0) return IPC_RING_EPERM;
    *out = c;
    *out_role = (uint32_t)role;
    return IPC_RING_OK;
}

// Resolve the ring for a capability. Must hold g_ring_lock. Validates that the
// ring is published, the endpoint role is active, the capability's owner CSpace
// matches, and the bounded range matches the live ring geometry.
static int ring_resolve_locked(cspace_t *cs, const cap_t *c, uint32_t role,
                               ipc_ring_t **out) {
    if (!out) return IPC_RING_EINVAL;
    if (c->type != CAP_TYPE_IPC_RING) return IPC_RING_EPERM;
    if ((uint32_t)ipc_ring_role_from_rights(c->rights) != role)
        return IPC_RING_EPERM;
    ipc_ring_t *r = ring_find_by_id_locked(c->object_ptr);
    if (!r || r->publishing || !r->end_active[role] ||
        r->owner[role] != cs || c->range_len != r->total_len)
        return IPC_RING_ENOENT;
    *out = r;
    return IPC_RING_OK;
}

// Close one endpoint of a ring: unmap its window, mark it inactive, and publish
// the closed flag in the shared control page. Must hold g_ring_lock. The ring
// is not freed here; the caller runs ring_maybe_free_locked().
static int ring_close_end_locked(ipc_ring_t *r, uint32_t role) {
    if (!r || !r->used || role > 1 || !r->end_active[role]) return 0;
    ipc_ring_hdr_t *h = (ipc_ring_hdr_t *)r->base_kva;
    // The MMU unmap happens outside the ring lock (mmu/phys take their own
    // locks): if the window is currently mapped, mark it orphaned and let
    // ring_drain_orphans() unmap it. If a map is still in flight (state 1),
    // the map completion path sees the closed end and orphans it itself.
    if (r->map_state[role] == 2) r->map_orphan[role] = 1;
    r->end_active[role] = 0;
    r->owner[role] = NULL;
    if (h) {
        if (role == IPC_RING_ROLE_PRODUCER)
            __atomic_store_n(&h->producer_closed, 1u, __ATOMIC_RELEASE);
        else
            __atomic_store_n(&h->consumer_closed, 1u, __ATOMIC_RELEASE);
    }
    return 1;
}

// Unmap any window whose endpoint was closed while the window was mapped.
// Called without holding g_ring_lock; performs each MMU unmap outside the lock
// and then re-checks/frees the ring (a ring with a non-zero map_state is never
// freed, so the slot pointer stays valid across the unlock).
static void ring_drain_orphans(void) {
    for (;;) {
        int idx = -1;
        uint32_t role = 0;
        uint64_t va = 0, ttbr0 = 0;
        uint16_t asid = 0;
        uint8_t *kva = NULL;
        uint32_t pages = 0;
        spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
        for (int i = 0; i < IPC_RING_MAX && idx < 0; i++) {
            ipc_ring_t *r = &g_rings[i];
            if (!r->used || r->publishing) continue;
            for (uint32_t k = 0; k < 2; k++) {
                if (r->map_orphan[k] && r->map_state[k] == 2) {
                    idx = i;
                    role = k;
                    r->map_orphan[k] = 0;
                    r->map_state[k] = 3;
                    va = r->map_va[k];
                    ttbr0 = r->map_ttbr0[k];
                    asid = r->map_asid[k];
                    kva = r->base_kva;
                    pages = r->page_count;
                    break;
                }
            }
        }
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        if (idx < 0) return;
        ring_unmap_window(ttbr0, va, kva, pages, asid);
        st = spinlock_lock_irqsave(&g_ring_lock);
        ipc_ring_t *r = &g_rings[idx];
        if (r->used && r->map_state[role] == 3) {
            r->map_state[role] = 0;
            r->map_va[role] = 0;
            r->map_ttbr0[role] = 0;
            r->map_asid[role] = 0;
            ring_maybe_free_locked(r);
        }
        spinlock_unlock_irqrestore(&g_ring_lock, st);
    }
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
void ipc_ring_init(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    for (int i = 0; i < IPC_RING_MAX; i++)
        ring_clear_slot_locked(&g_rings[i]);
    g_next_ring_id = 1;
    spinlock_unlock_irqrestore(&g_ring_lock, st);
}

void ipc_ring_stats(uint32_t *live, uint64_t *bytes) {
    uint32_t n = 0;
    uint64_t b = 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    for (int i = 0; i < IPC_RING_MAX; i++) {
        if (!g_rings[i].used) continue;
        n++;
        b += g_rings[i].total_len;
    }
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    if (live) *live = n;
    if (bytes) *bytes = b;
}

int ipc_ring_create(cspace_t *prod_cs, cspace_t *cons_cs,
                    uint32_t entries, uint32_t slot_size,
                    uint32_t *out_prod_cap, uint32_t *out_cons_cap) {
    if (!prod_cs || !cons_cs || !out_prod_cap || !out_cons_cap)
        return IPC_RING_EINVAL;
    if (entries == 0 || entries > IPC_RING_MAX_ENTRIES) return IPC_RING_EBIG;
    if (slot_size == 0 || slot_size > IPC_RING_MAX_SLOT_SIZE)
        return IPC_RING_EBIG;

    uint64_t data_len = (uint64_t)entries * (uint64_t)slot_size;
    if (data_len > IPC_RING_MAX_LEN - IPC_RING_PAGE_SIZE) return IPC_RING_EBIG;
    uint64_t data_pages = (data_len + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t total_len = (uint64_t)IPC_RING_PAGE_SIZE +
                         data_pages * (uint64_t)PAGE_SIZE;
    if (total_len < data_len || total_len > IPC_RING_MAX_LEN)
        return IPC_RING_EBIG;
    uint32_t page_count = (uint32_t)(total_len / PAGE_SIZE);
    if (page_count == 0 || page_count > UINT32_MAX) return IPC_RING_EBIG;

    uint8_t *kva = (uint8_t *)ring_alloc_pages(page_count);
    if (!kva) return IPC_RING_EBUSY;

    // Initialize the shared control header before publishing the ring.
    ipc_ring_hdr_t *h = (ipc_ring_hdr_t *)kva;
    h->magic = IPC_RING_MAGIC;
    h->version = IPC_RING_VERSION;
    h->entries = entries;
    h->slot_size = slot_size;
    h->data_offset = IPC_RING_PAGE_SIZE;
    h->total_len = total_len;
    h->data_len = data_len;
    h->head = 0;
    h->tail = 0;
    h->doorbell = 0;
    h->producer_closed = 0;
    h->consumer_closed = 0;

    uint64_t base_pa;
#ifdef IPC_RING_HOST_TEST
    base_pa = (uint64_t)(uintptr_t)kva;
#else
    base_pa = (uint64_t)KVA_TO_PA(kva);
#endif
    if (base_pa == 0 || base_pa == UINT64_MAX) {
        ring_free_pages(kva, page_count);
        return IPC_RING_EINVAL;
    }

    // Reserve a table slot and assign a unique object id before minting caps.
    // publishing=1 makes concurrent purge/teardown hooks skip the not-yet-live
    // ring so they can never free pages that are still being published.
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    int slot = -1;
    for (int i = 0; i < IPC_RING_MAX; i++) {
        if (!g_rings[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        ring_free_pages(kva, page_count);
        return IPC_RING_EBUSY;
    }
    uint64_t id = g_next_ring_id++;
    if (id == 0) id = g_next_ring_id++;   // defensive against 64-bit wrap
    ipc_ring_t *r = &g_rings[slot];
    ring_clear_slot_locked(r);
    r->used = 1;
    r->publishing = 1;
    r->id = id;
    r->base_kva = kva;
    r->base_pa = base_pa;
    r->page_count = page_count;
    r->entries = entries;
    r->slot_size = slot_size;
    r->total_len = (uint32_t)total_len;
    r->owner[IPC_RING_ROLE_PRODUCER] = prod_cs;
    r->owner[IPC_RING_ROLE_CONSUMER] = cons_cs;
    spinlock_unlock_irqrestore(&g_ring_lock, st);

    uint32_t prod_cap = 0;
    int rc = cspace_insert_ranged(prod_cs, CAP_TYPE_IPC_RING, id, total_len,
                                  CAP_RIGHT_WRITE | CAP_RIGHT_REVOKE,
                                  &prod_cap);
    if (rc != 0) goto fail_create;

    uint32_t cons_cap = 0;
    rc = cspace_insert_ranged(cons_cs, CAP_TYPE_IPC_RING, id, total_len,
                              CAP_RIGHT_READ | CAP_RIGHT_REVOKE, &cons_cap);
    if (rc != 0) {
        cap_revoke(prod_cs, prod_cap, 0);
        goto fail_create;
    }

    st = spinlock_lock_irqsave(&g_ring_lock);
    // The ring slot may still be ours (purge hooks skip publishing rings).
    r = &g_rings[slot];
    if (!r->used || r->id != id) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        // Extremely defensive: never leave minted capabilities dangling.
        cap_revoke(prod_cs, prod_cap, 0);
        if (cons_cs != prod_cs) cap_revoke(cons_cs, cons_cap, 0);
        else cap_revoke(cons_cs, cons_cap, 0);
        return IPC_RING_ENOENT;
    }
    r->end_active[IPC_RING_ROLE_PRODUCER] = 1;
    r->end_active[IPC_RING_ROLE_CONSUMER] = 1;
    r->publishing = 0;
    spinlock_unlock_irqrestore(&g_ring_lock, st);

    *out_prod_cap = prod_cap;
    *out_cons_cap = cons_cap;
    return IPC_RING_OK;

fail_create:
    st = spinlock_lock_irqsave(&g_ring_lock);
    if (g_rings[slot].used && g_rings[slot].id == id &&
        g_rings[slot].publishing)
        ring_clear_slot_locked(&g_rings[slot]);
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    ring_free_pages(kva, page_count);
    return IPC_RING_EBUSY;
}

int ipc_ring_map(cspace_t *cs, uint32_t cap_idx, uint64_t va,
                 uint64_t ttbr0_pa, uint16_t asid, uint64_t *out_va) {
    if (!cs || !out_va) return IPC_RING_EINVAL;
    if ((va & (uint64_t)(PAGE_SIZE - 1)) || va < USER_CODE_BASE ||
        va >= USER_VA_LIMIT)
        return IPC_RING_EINVAL;
    if (!ttbr0_pa) return IPC_RING_EINVAL;

    cap_t c;
    uint32_t role = 0;
    int rc = ring_lookup_cap(cs, cap_idx, &c, &role);
    if (rc != IPC_RING_OK) return rc;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    ipc_ring_t *r = NULL;
    rc = ring_resolve_locked(cs, &c, role, &r);
    if (rc != IPC_RING_OK) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return rc;
    }
    if ((uint64_t)r->total_len > USER_VA_LIMIT - va) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return IPC_RING_EBIG;
    }
    if (r->map_state[role] != 0 || r->map_orphan[role]) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return IPC_RING_EBUSY;
    }
    // Reserve the endpoint's single mapping slot and pin the ring while the
    // MMU mapping runs outside g_ring_lock.
    int idx = (int)(r - g_rings);
    r->io_refs++;
    r->map_state[role] = 1;
    r->map_va[role] = va;
    r->map_ttbr0[role] = ttbr0_pa;
    r->map_asid[role] = asid;
    uint8_t *kva = r->base_kva;
    uint32_t pages = r->page_count;
    uint32_t ctrl_prot = VM_READ | VM_WRITE;
    uint32_t data_prot = (role == IPC_RING_ROLE_PRODUCER)
                             ? (VM_READ | VM_WRITE)
                             : VM_READ;
    spinlock_unlock_irqrestore(&g_ring_lock, st);

    int mapped = ring_map_window(ttbr0_pa, va, kva, pages,
                                 ctrl_prot, data_prot, asid);

    int orphaned = 0;
    st = spinlock_lock_irqsave(&g_ring_lock);
    r = &g_rings[idx];
    if (mapped) {
        r->map_state[role] = 2;
        if (!r->end_active[role]) {
            // The endpoint was closed/revoked while the mapping was being
            // installed. Keep it orphaned and unmap it after unlocking.
            r->map_orphan[role] = 1;
            orphaned = 1;
        }
    } else {
        r->map_state[role] = 0;
        r->map_va[role] = 0;
        r->map_ttbr0[role] = 0;
        r->map_asid[role] = 0;
    }
    r->io_refs--;
    ring_maybe_free_locked(r);
    spinlock_unlock_irqrestore(&g_ring_lock, st);

    if (orphaned) {
        ring_drain_orphans();
        return IPC_RING_ENOENT;
    }
    if (!mapped) return IPC_RING_EBUSY;
    *out_va = va;
    return IPC_RING_OK;
}

int ipc_ring_unmap(cspace_t *cs, uint64_t va) {
    if (!cs) return IPC_RING_EINVAL;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    int idx = -1;
    uint32_t role = 0;
    uint64_t ttbr0 = 0;
    uint16_t asid = 0;
    uint8_t *kva = NULL;
    uint32_t pages = 0;
    for (int i = 0; i < IPC_RING_MAX && idx < 0; i++) {
        ipc_ring_t *r = &g_rings[i];
        if (!r->used || r->publishing) continue;
        for (uint32_t k = 0; k < 2; k++) {
            if (r->map_state[k] != 2 || r->map_orphan[k] ||
                r->map_va[k] != va || r->owner[k] != cs)
                continue;
            r->map_state[k] = 3;
            r->io_refs++;
            idx = i;
            role = k;
            ttbr0 = r->map_ttbr0[k];
            asid = r->map_asid[k];
            kva = r->base_kva;
            pages = r->page_count;
            break;
        }
    }
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    if (idx < 0) return IPC_RING_ENOENT;

    // Unmap outside the ring lock; map_state==3 pins the ring until done.
    ring_unmap_window(ttbr0, va, kva, pages, asid);

    st = spinlock_lock_irqsave(&g_ring_lock);
    ipc_ring_t *r = &g_rings[idx];
    if (r->used && r->map_state[role] == 3) {
        r->map_state[role] = 0;
        r->map_va[role] = 0;
        r->map_ttbr0[role] = 0;
        r->map_asid[role] = 0;
        r->io_refs--;
        ring_maybe_free_locked(r);
    }
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return IPC_RING_OK;
}

int ipc_ring_info(cspace_t *cs, uint32_t cap_idx, ipc_ring_info_t *out) {
    if (!cs || !out) return IPC_RING_EINVAL;
    cap_t c;
    uint32_t role = 0;
    int rc = ring_lookup_cap(cs, cap_idx, &c, &role);
    if (rc != IPC_RING_OK) return rc;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    ipc_ring_t *r = NULL;
    rc = ring_resolve_locked(cs, &c, role, &r);
    if (rc != IPC_RING_OK) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return rc;
    }
    ipc_ring_hdr_t *h = (ipc_ring_hdr_t *)r->base_kva;
    out->total_len = r->total_len;
    out->entries = r->entries;
    out->slot_size = r->slot_size;
    out->role = role;
    out->flags = 0;
    if (!r->end_active[role ^ 1]) out->flags |= IPC_RING_INFO_PEER_CLOSED;
    out->doorbell = __atomic_load_n(&h->doorbell, __ATOMIC_ACQUIRE);
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return IPC_RING_OK;
}

int ipc_ring_notify(cspace_t *cs, uint32_t cap_idx) {
    cap_t c;
    uint32_t role = 0;
    int rc = ring_lookup_cap(cs, cap_idx, &c, &role);
    if (rc != IPC_RING_OK) return rc;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    ipc_ring_t *r = NULL;
    rc = ring_resolve_locked(cs, &c, role, &r);
    if (rc != IPC_RING_OK) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return rc;
    }
    ipc_ring_hdr_t *h = (ipc_ring_hdr_t *)r->base_kva;
    __atomic_add_fetch(&h->doorbell, 1, __ATOMIC_RELEASE);
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return IPC_RING_OK;
}

int ipc_ring_wait_probe(cspace_t *cs, uint32_t cap_idx) {
    cap_t c;
    uint32_t role = 0;
    int rc = ring_lookup_cap(cs, cap_idx, &c, &role);
    if (rc != IPC_RING_OK) return rc;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    ipc_ring_t *r = NULL;
    rc = ring_resolve_locked(cs, &c, role, &r);
    if (rc != IPC_RING_OK) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return rc;
    }
    ipc_ring_hdr_t *h = (ipc_ring_hdr_t *)r->base_kva;
    uint64_t head = __atomic_load_n(&h->head, __ATOMIC_ACQUIRE);
    uint64_t tail = __atomic_load_n(&h->tail, __ATOMIC_ACQUIRE);
    uint64_t entries = r->entries;
    int result;
    if (role == IPC_RING_ROLE_PRODUCER) {
        if (head < tail || head - tail > entries) {
            result = IPC_RING_EPROTO;
        } else if (!r->end_active[IPC_RING_ROLE_CONSUMER]) {
            result = IPC_RING_ECLOSED;
        } else if (head - tail >= entries) {
            result = IPC_RING_AGAIN;
        } else {
            result = IPC_RING_READY;
        }
    } else {
        if (head < tail || head - tail > entries) {
            result = IPC_RING_EPROTO;
        } else if (head != tail) {
            result = IPC_RING_READY;
        } else if (!r->end_active[IPC_RING_ROLE_PRODUCER]) {
            result = IPC_RING_ECLOSED;
        } else {
            result = IPC_RING_AGAIN;
        }
    }
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return result;
}

int ipc_ring_destroy(cspace_t *cs, uint32_t cap_idx) {
    if (!cs || cap_idx >= CSPACE_SIZE) return IPC_RING_EPERM;
    cap_t c;
    if (cap_lookup(cs, cap_idx, &c) != 0) return IPC_RING_ENOENT;
    if (c.type != CAP_TYPE_IPC_RING) return IPC_RING_EPERM;
    if ((c.rights & CAP_RIGHT_REVOKE) == 0) return IPC_RING_EPERM;
    int role = ipc_ring_role_from_rights(c.rights);
    if (role < 0) return IPC_RING_EPERM;
    uint64_t id = c.object_ptr;

    // Revoke the capability first so no new operation can pass the gate.
    if (cap_revoke(cs, cap_idx, CAP_RIGHT_REVOKE) != 0) return IPC_RING_EPERM;
    ipc_ring_purge_slot(cs, id, (uint32_t)role);
    return IPC_RING_OK;
}

int ipc_ring_purge_slot(cspace_t *cs, uint64_t ring_id, uint32_t role) {
    if (!cs || role > 1) return 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    ipc_ring_t *r = ring_find_by_id_locked(ring_id);
    if (!r || r->publishing || !r->end_active[role] ||
        r->owner[role] != cs) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return 0;
    }
    int closed = ring_close_end_locked(r, role);
    ring_maybe_free_locked(r);
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    if (closed) ring_drain_orphans();
    return closed;
}

int ipc_ring_purge_cspace(cspace_t *cs) {
    if (!cs) return 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    int closed = 0;
    for (int i = 0; i < IPC_RING_MAX; i++) {
        ipc_ring_t *r = &g_rings[i];
        if (!r->used || r->publishing) continue;
        for (uint32_t role = 0; role < 2; role++) {
            if (r->end_active[role] && r->owner[role] == cs)
                closed += ring_close_end_locked(r, role);
        }
        ring_maybe_free_locked(r);
    }
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    if (closed) ring_drain_orphans();
    return closed;
}

// ---------------------------------------------------------------------------
// Host test introspection (compiled only with -DIPC_RING_HOST_TEST)
// ---------------------------------------------------------------------------
#ifdef IPC_RING_HOST_TEST

void ipc_ring_test_reset(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    for (int i = 0; i < IPC_RING_MAX; i++) {
        if (g_rings[i].used && g_rings[i].base_kva)
            ring_free_pages(g_rings[i].base_kva, g_rings[i].page_count);
        ring_clear_slot_locked(&g_rings[i]);
    }
    spinlock_irq_state_t rst = spinlock_lock_irqsave(&g_host_region_lock);
    for (int i = 0; i < RING_HOST_REGION_MAX; i++) {
        g_host_regions[i].used = 0;
        g_host_regions[i].va = 0;
        g_host_regions[i].base_kva = NULL;
        g_host_regions[i].page_count = 0;
    }
    spinlock_unlock_irqrestore(&g_host_region_lock, rst);
    __atomic_store_n(&g_host_alloc_regions, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_host_alloc_pages, 0, __ATOMIC_RELAXED);
    g_next_ring_id = 1;
    spinlock_unlock_irqrestore(&g_ring_lock, st);
}

int ipc_ring_test_active(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    int n = 0;
    for (int i = 0; i < IPC_RING_MAX; i++)
        if (g_rings[i].used) n++;
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return n;
}

int ipc_ring_test_alloc_regions(void) {
    return __atomic_load_n(&g_host_alloc_regions, __ATOMIC_RELAXED);
}

int ipc_ring_test_alloc_pages(void) {
    return __atomic_load_n(&g_host_alloc_pages, __ATOMIC_RELAXED);
}

int ipc_ring_test_mapped_regions(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_host_region_lock);
    int n = 0;
    for (int i = 0; i < RING_HOST_REGION_MAX; i++)
        if (g_host_regions[i].used) n++;
    spinlock_unlock_irqrestore(&g_host_region_lock, st);
    return n;
}

void *ipc_ring_test_map_ptr(uint64_t va) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_host_region_lock);
    void *out = NULL;
    for (int i = 0; i < RING_HOST_REGION_MAX; i++) {
        if (!g_host_regions[i].used) continue;
        uint64_t start = g_host_regions[i].va;
        uint64_t len = (uint64_t)g_host_regions[i].page_count * PAGE_SIZE;
        if (va >= start && va - start < len) {
            out = g_host_regions[i].base_kva + (va - start);
            break;
        }
    }
    spinlock_unlock_irqrestore(&g_host_region_lock, st);
    return out;
}

int ipc_ring_test_map_prot(uint64_t va, uint32_t *out_prot) {
    if (!out_prot) return 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_host_region_lock);
    int found = 0;
    for (int i = 0; i < RING_HOST_REGION_MAX; i++) {
        if (!g_host_regions[i].used) continue;
        uint64_t start = g_host_regions[i].va;
        uint64_t len = (uint64_t)g_host_regions[i].page_count * PAGE_SIZE;
        if (va >= start && va - start < len) {
            uint64_t off = va - start;
            *out_prot = (off < PAGE_SIZE) ? g_host_regions[i].ctrl_prot
                                          : g_host_regions[i].data_prot;
            found = 1;
            break;
        }
    }
    spinlock_unlock_irqrestore(&g_host_region_lock, st);
    return found;
}

#endif // IPC_RING_HOST_TEST
