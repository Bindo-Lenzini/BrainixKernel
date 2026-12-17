// BrainixKernel — cap.c
//
// Strict capability spaces (CSpace) with derivation, revocation cascade over
// the inheritance tree, and generation-tagged slots. See cap.h for the model.
//
// Locking: every operation takes the CSpace spinlock (IRQ-safe on the target).
// cspace_copy locks two CSpaces in address order so two concurrent copies can
// never deadlock. The CSpace lock is a leaf lock: no CSpace operation acquires
// any other lock, and no other subsystem acquires a CSpace lock while holding
// another lock. This keeps the lock-order graph acyclic.

#include "cap.h"

// CSPACE_SIZE must fit the visited bitmap used during revocation.
_Static_assert(CSPACE_SIZE <= CSPACE_BITMAP_MAX, "CSPACE_SIZE too large");

static inline int slot_live(const cspace_t *cs, uint32_t i) {
    return i < CSPACE_SIZE && cs->caps[i].type != CAP_TYPE_NONE;
}

// Reset all fields except generation. Called when a slot is freed; the
// generation counter is preserved so that a stale (index, generation) handle
// taken before the free no longer matches after the slot is reused.
static inline void slot_free(cap_t *c) {
    c->rights = 0;
    c->type = CAP_TYPE_NONE;
    c->object_ptr = 0;
    c->range_len = 0;
    c->parent = CAP_NO_SLOT;
    c->first_child = CAP_NO_SLOT;
    c->next_sibling = CAP_NO_SLOT;
}

static int find_free(const cspace_t *cs) {
    for (int i = 0; i < CSPACE_SIZE; i++) {
        if (cs->caps[i].type == CAP_TYPE_NONE) return i;
    }
    return -1;
}

// Remove `child` from `parent`'s first-child / next-sibling list.
static void unlink_child(cspace_t *cs, uint32_t parent, uint32_t child) {
    int32_t *link = &cs->caps[parent].first_child;
    while (*link != CAP_NO_SLOT) {
        int32_t cur = *link;
        if (cur < 0 || cur >= CSPACE_SIZE) return;   // corrupt tree
        if ((uint32_t)cur == child) {
            *link = cs->caps[child].next_sibling;
            cs->caps[child].next_sibling = CAP_NO_SLOT;
            return;
        }
        link = &cs->caps[cur].next_sibling;
    }
}

// Collect every slot reachable from `root` via the child/sibling links (the
// subtree) into `out`. Uses a visited bitmap so a malformed cycle cannot loop
// forever. Returns the number of collected slots, or -1 if the tree is corrupt.
static int collect_subtree(cspace_t *cs, uint32_t root,
                           uint32_t *out, int out_cap) {
    uint64_t visited = 0;
    int stack[CSPACE_SIZE];
    int sp = 0;
    int count = 0;
    if (root >= CSPACE_SIZE) return -1;
    stack[sp++] = (int)root;
    visited |= (1ULL << root);
    while (sp > 0) {
        int cur = stack[--sp];
        if (cur < 0 || cur >= CSPACE_SIZE) return -1;
        if (count < out_cap) out[count] = (uint32_t)cur;
        count++;
        if (count > CSPACE_SIZE) return -1;   // defensive: never more than slots
        for (int32_t c = cs->caps[cur].first_child; c != CAP_NO_SLOT;
             c = cs->caps[c].next_sibling) {
            if (c < 0 || c >= CSPACE_SIZE) return -1;   // corrupt tree
            if (!(visited & (1ULL << c))) {
                visited |= (1ULL << c);
                if (sp < CSPACE_SIZE) stack[sp++] = c;
            }
        }
    }
    return count;
}

void cspace_init(cspace_t *cs) {
    if (!cs) return;
    spinlock_init(&cs->lock);
    for (int i = 0; i < CSPACE_SIZE; i++) {
        cs->caps[i].rights = 0;
        cs->caps[i].type = CAP_TYPE_NONE;
        cs->caps[i].object_ptr = 0;
        cs->caps[i].range_len = 0;
        cs->caps[i].generation = 0;
        cs->caps[i].parent = CAP_NO_SLOT;
        cs->caps[i].first_child = CAP_NO_SLOT;
        cs->caps[i].next_sibling = CAP_NO_SLOT;
    }
    cs->used = 0;
    cs->refs = 1;
}

void cap_revoke_all(cspace_t *cs) {
    if (!cs) return;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    // Revoking every root capability cascades over each root's inheritance
    // subtree, so the whole CSpace is emptied. slot_free preserves the slot
    // generation, so every handle taken before this point is now stale.
    for (int i = 0; i < CSPACE_SIZE; i++) slot_free(&cs->caps[i]);
    cs->used = 0;
    spinlock_unlock_irqrestore(&cs->lock, st);
}

void cspace_destroy(cspace_t *cs) {
    if (!cs) return;
    cap_revoke_all(cs);
}

int cspace_insert(cspace_t *cs, cap_type_t type, uint64_t obj, uint32_t rights,
                  uint32_t *out_index) {
    return cspace_insert_ranged(cs, type, obj, 0, rights, out_index);
}

// Insert a capability assuming cs->lock is already held. Validates arguments
// (zero rights, bad type, zero-length MMIO/DMA range are rejected) and picks the
// first free slot. Callers must have ensured a free slot exists.
static int cspace_insert_ranged_locked(cspace_t *cs, cap_type_t type,
                                       uint64_t obj, uint64_t range_len,
                                       uint32_t rights, uint32_t *out_index) {
    if (type == CAP_TYPE_NONE || rights == 0 || (rights & ~CAP_RIGHT_ALL) != 0)
        return -1;
    // A resource capability must have a non-zero bounded range.
    if ((type == CAP_TYPE_MMIO || type == CAP_TYPE_DMA_BUF ||
         type == CAP_TYPE_SBUF || type == CAP_TYPE_IPC_RING) && range_len == 0)
        return -1;
    int i = find_free(cs);
    if (i < 0) return -1;
    cap_t *c = &cs->caps[i];
    c->type = type;
    c->object_ptr = obj;
    c->range_len = range_len;
    c->rights = rights;
    c->generation++;
    c->parent = CAP_NO_SLOT;
    c->first_child = CAP_NO_SLOT;
    c->next_sibling = CAP_NO_SLOT;
    cs->used++;
    *out_index = (uint32_t)i;
    return 0;
}

int cspace_insert_ranged(cspace_t *cs, cap_type_t type, uint64_t obj,
                         uint64_t range_len, uint32_t rights,
                         uint32_t *out_index) {
    if (!cs || !out_index) return -1;
    if (type == CAP_TYPE_NONE || rights == 0 || (rights & ~CAP_RIGHT_ALL) != 0)
        return -1;
    // A resource capability must have a non-zero bounded range.
    if ((type == CAP_TYPE_MMIO || type == CAP_TYPE_DMA_BUF ||
         type == CAP_TYPE_SBUF || type == CAP_TYPE_IPC_RING) && range_len == 0)
        return -1;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    int rc = cspace_insert_ranged_locked(cs, type, obj, range_len, rights,
                                         out_index);
    spinlock_unlock_irqrestore(&cs->lock, st);
    return rc;
}

int cap_mint_template(cspace_t *cs, const svc_cap_entry_t *tpl, int count) {
    if (!cs) return -1;
    // An empty authority is valid (mints nothing) even with a NULL template.
    if (count == 0) return 0;
    if (!tpl || count < 0 || count > SVC_CAP_TEMPLATE_MAX) return -1;

    // Pre-validate every entry before inserting anything (atomic mint).
    for (int i = 0; i < count; i++) {
        const svc_cap_entry_t *e = &tpl[i];
        if (e->type == CAP_TYPE_NONE || e->rights == 0 ||
            (e->rights & ~CAP_RIGHT_ALL) != 0)
            return -1;
        if ((e->type == CAP_TYPE_MMIO || e->type == CAP_TYPE_DMA_BUF ||
             e->type == CAP_TYPE_SBUF || e->type == CAP_TYPE_IPC_RING) &&
            e->range_len == 0)
            return -1;
    }

    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    // The whole template must fit: a partial mint would leave a half-configured
    // service, which is never acceptable for bounded-authority reincarnation.
    int free_slots = 0;
    for (int i = 0; i < CSPACE_SIZE; i++)
        if (cs->caps[i].type == CAP_TYPE_NONE) free_slots++;
    if (free_slots < count) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return -1;
    }
    uint32_t minted[SVC_CAP_TEMPLATE_MAX];
    int n = 0;
    for (int i = 0; i < count; i++) {
        uint32_t idx;
        if (cspace_insert_ranged_locked(cs, tpl[i].type, tpl[i].object_ptr,
                                        tpl[i].range_len, tpl[i].rights,
                                        &idx) != 0) {
            // Defensive rollback: pre-validation plus the free-slot check make
            // this unreachable, but never leave a partial mint behind.
            for (int k = 0; k < n; k++) slot_free(&cs->caps[minted[k]]);
            cs->used -= (uint32_t)n;
            spinlock_unlock_irqrestore(&cs->lock, st);
            return -1;
        }
        minted[n++] = idx;
    }
    spinlock_unlock_irqrestore(&cs->lock, st);
    return 0;
}

int cap_mint_descriptor(cspace_t *cs, cap_type_t type, uint64_t resource_id,
                        uint32_t rights, uint32_t *out_index) {
    if (type != CAP_TYPE_IPC_END && type != CAP_TYPE_VFS_NODE) return -1;
    if (rights == 0 || (rights & ~CAP_DESC_RIGHT_ALL) != 0) return -1;
    // resource_id 0 is reserved (no resource); reject it so a token can never be
    // confused with "no token".
    if (resource_id == 0) return -1;
    return cspace_insert_ranged(cs, type, resource_id, 0, rights, out_index);
}

int cap_descriptor_authorized(cspace_t *cs, uint32_t cap_idx,
                              uint64_t generation, cap_type_t type,
                              uint64_t resource_id, uint32_t right) {
    if (!cs || cap_idx >= CSPACE_SIZE || right == 0) return 0;
    if (type != CAP_TYPE_IPC_END && type != CAP_TYPE_VFS_NODE) return 0;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    int ok = slot_live(cs, cap_idx) &&
             cs->caps[cap_idx].generation == generation &&
             cs->caps[cap_idx].type == type &&
             cs->caps[cap_idx].object_ptr == resource_id &&
             (cs->caps[cap_idx].rights & right) == right;
    spinlock_unlock_irqrestore(&cs->lock, st);
    return ok;
}

int cap_revoke_descriptors(cspace_t *cs, cap_type_t type, uint64_t resource_id) {
    if (!cs || (type != CAP_TYPE_IPC_END && type != CAP_TYPE_VFS_NODE))
        return 0;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    int n = 0;
    for (int i = 0; i < CSPACE_SIZE; i++) {
        if (!slot_live(cs, (uint32_t)i)) continue;
        if (cs->caps[i].type != type || cs->caps[i].object_ptr != resource_id)
            continue;
        // Descriptor tokens are minted without DERIVE, so they have no derived
        // children; unlink from the parent (if any) so the tree does not dangle,
        // then free the slot (slot_free preserves the generation, so any handle
        // to this token is now stale).
        int32_t p = cs->caps[i].parent;
        if (p != CAP_NO_SLOT) unlink_child(cs, (uint32_t)p, (uint32_t)i);
        slot_free(&cs->caps[i]);
        n++;
    }
    cs->used -= (uint32_t)n;
    spinlock_unlock_irqrestore(&cs->lock, st);
    return n;
}

uint64_t cap_resource_access(cspace_t *cs, uint32_t cap_idx,
                             uint64_t offset, uint64_t len,
                             uint32_t access_right) {
    if (!cs || cap_idx >= CSPACE_SIZE) return UINT64_MAX;
    // Only READ and/or WRITE are valid access rights for a device resource.
    if (access_right == 0 ||
        (access_right & ~(CAP_RIGHT_READ | CAP_RIGHT_WRITE)) != 0)
        return UINT64_MAX;
    if (len == 0) return UINT64_MAX;   // zero-length access is meaningless

    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    if (!slot_live(cs, cap_idx)) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return UINT64_MAX;
    }
    const cap_t *c = &cs->caps[cap_idx];
    if (c->type != CAP_TYPE_MMIO && c->type != CAP_TYPE_DMA_BUF) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return UINT64_MAX;
    }
    if ((c->rights & access_right) != access_right) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return UINT64_MAX;
    }
    // Bounds: [offset, offset+len) must lie inside [0, range_len). The
    // subtraction form is overflow-safe: offset <= range_len is required first,
    // then len <= range_len - offset.
    if (offset > c->range_len) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return UINT64_MAX;
    }
    if (len > c->range_len - offset) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return UINT64_MAX;
    }
    uint64_t pa = c->object_ptr + offset;
    // Defensive: the base+offset physical address must not wrap, and must not
    // equal the denial sentinel (UINT64_MAX), which would make a valid access
    // indistinguishable from a denial.
    if (pa < c->object_ptr || pa == UINT64_MAX) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return UINT64_MAX;
    }
    spinlock_unlock_irqrestore(&cs->lock, st);
    return pa;
}

int cap_derive(cspace_t *cs, uint32_t parent_index, uint32_t rights,
               uint32_t *out_index) {
    if (!cs || !out_index || parent_index >= CSPACE_SIZE) return -1;
    if (rights == 0 || (rights & ~CAP_RIGHT_ALL) != 0) return -1;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    if (!slot_live(cs, parent_index)) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return -1;
    }
    // Derivation requires the DERIVE right and never widens the right set.
    if ((cs->caps[parent_index].rights & CAP_RIGHT_DERIVE) == 0) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return -1;
    }
    if ((rights & ~cs->caps[parent_index].rights) != 0) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return -1;
    }
    int i = find_free(cs);
    if (i < 0) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return -1;
    }
    cap_t *child = &cs->caps[i];
    child->type = cs->caps[parent_index].type;
    child->object_ptr = cs->caps[parent_index].object_ptr;
    child->range_len = cs->caps[parent_index].range_len;
    child->rights = rights;
    child->generation++;
    child->parent = (int32_t)parent_index;
    child->first_child = CAP_NO_SLOT;
    child->next_sibling = cs->caps[parent_index].first_child;
    cs->caps[parent_index].first_child = i;
    cs->used++;
    *out_index = (uint32_t)i;
    spinlock_unlock_irqrestore(&cs->lock, st);
    return 0;
}

int cap_revoke(cspace_t *cs, uint32_t index, uint32_t need_right) {
    if (!cs || index >= CSPACE_SIZE) return -1;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    if (!slot_live(cs, index)) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return -1;
    }
    if (need_right != 0 && (cs->caps[index].rights & need_right) != need_right) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return -1;
    }
    uint32_t subtree[CSPACE_SIZE];
    int n = collect_subtree(cs, index, subtree, CSPACE_SIZE);
    if (n <= 0 || n > (int)cs->used) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return -1;   // corrupt tree / inconsistent used count
    }
    // Detach the revoked root from its parent so the parent's child list does
    // not dangle into the (now-freed) subtree.
    int32_t p = cs->caps[index].parent;
    if (p != CAP_NO_SLOT) unlink_child(cs, (uint32_t)p, index);
    for (int i = 0; i < n; i++) slot_free(&cs->caps[subtree[i]]);
    cs->used -= (uint32_t)n;
    spinlock_unlock_irqrestore(&cs->lock, st);
    return 0;
}

int cap_delete(cspace_t *cs, uint32_t index, uint32_t need_right) {
    if (!cs || index >= CSPACE_SIZE) return -1;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    if (!slot_live(cs, index)) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return -1;
    }
    if (need_right != 0 && (cs->caps[index].rights & need_right) != need_right) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return -1;
    }
    if (cs->used == 0) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return -1;
    }
    int32_t p = cs->caps[index].parent;
    if (p != CAP_NO_SLOT) unlink_child(cs, (uint32_t)p, index);

    // Reparent the deleted capability's children to its parent (or make them
    // roots) so no live capability is orphaned.
    int32_t c = cs->caps[index].first_child;
    while (c != CAP_NO_SLOT) {
        if (c < 0 || c >= CSPACE_SIZE) {
            spinlock_unlock_irqrestore(&cs->lock, st);
            return -1;   // corrupt tree
        }
        int32_t next = cs->caps[c].next_sibling;
        cs->caps[c].parent = p;
        if (p != CAP_NO_SLOT) {
            cs->caps[c].next_sibling = cs->caps[p].first_child;
            cs->caps[p].first_child = c;
        } else {
            cs->caps[c].next_sibling = CAP_NO_SLOT;
        }
        c = next;
    }

    slot_free(&cs->caps[index]);
    cs->used--;
    spinlock_unlock_irqrestore(&cs->lock, st);
    return 0;
}

int cap_lookup(cspace_t *cs, uint32_t index, cap_t *out) {
    if (!cs || !out || index >= CSPACE_SIZE) return -1;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    if (!slot_live(cs, index)) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return -1;
    }
    *out = cs->caps[index];
    spinlock_unlock_irqrestore(&cs->lock, st);
    return 0;
}

int cap_has_right(cspace_t *cs, uint32_t index, uint32_t right) {
    if (!cs || index >= CSPACE_SIZE) return 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    int ok = slot_live(cs, index) &&
             (cs->caps[index].rights & right) == right;
    spinlock_unlock_irqrestore(&cs->lock, st);
    return ok;
}

int cap_handle(cspace_t *cs, uint32_t index, cap_handle_t *out) {
    if (!cs || !out || index >= CSPACE_SIZE) return -1;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    if (!slot_live(cs, index)) {
        spinlock_unlock_irqrestore(&cs->lock, st);
        return -1;
    }
    out->index = index;
    out->generation = cs->caps[index].generation;
    spinlock_unlock_irqrestore(&cs->lock, st);
    return 0;
}

int cap_find_by_type(cspace_t *cs, cap_type_t type) {
    if (!cs || type == CAP_TYPE_NONE) return -1;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    int found = -1;
    for (uint32_t i = 0; i < CSPACE_SIZE; i++) {
        if (slot_live(cs, i) && cs->caps[i].type == (uint32_t)type) {
            found = (int)i;
            break;
        }
    }
    spinlock_unlock_irqrestore(&cs->lock, st);
    return found;
}

// Find the nth live capability of a type. Used when a driver is handed several
// capabilities of the same type (inputd gets two CAP_TYPE_MMIO — one per BAR)
// and needs to address them in mint order.
int cap_find_n_by_type(cspace_t *cs, cap_type_t type, uint32_t index) {
    if (!cs || type == CAP_TYPE_NONE) return -1;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    int found = -1;
    uint32_t seen = 0;
    for (uint32_t i = 0; i < CSPACE_SIZE; i++) {
        if (slot_live(cs, i) && cs->caps[i].type == (uint32_t)type) {
            if (seen == index) { found = (int)i; break; }
            seen++;
        }
    }
    spinlock_unlock_irqrestore(&cs->lock, st);
    return found;
}

int cap_handle_valid(cspace_t *cs, const cap_handle_t *handle) {
    if (!cs || !handle || handle->index >= CSPACE_SIZE) return 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    int ok = slot_live(cs, handle->index) &&
             cs->caps[handle->index].generation == handle->generation;
    spinlock_unlock_irqrestore(&cs->lock, st);
    return ok;
}

int cspace_copy(cspace_t *dst, const cspace_t *src) {
    if (!dst || !src || dst == src) return -1;

    // Lock both CSpaces in address order so two concurrent copies (A->B and
    // B->A) cannot deadlock.
    cspace_t *first = (uintptr_t)dst < (uintptr_t)src ? dst : (cspace_t *)src;
    cspace_t *second = (uintptr_t)dst < (uintptr_t)src ? (cspace_t *)src : dst;
    spinlock_irq_state_t s1 = spinlock_lock_irqsave(&first->lock);
    spinlock_irq_state_t s2 = spinlock_lock_irqsave(&second->lock);

    for (int i = 0; i < CSPACE_SIZE; i++) {
        cap_t *d = &dst->caps[i];
        d->rights = 0;
        d->type = CAP_TYPE_NONE;
        d->object_ptr = 0;
        d->range_len = 0;
        d->generation = 0;
        d->parent = CAP_NO_SLOT;
        d->first_child = CAP_NO_SLOT;
        d->next_sibling = CAP_NO_SLOT;
    }
    dst->used = 0;
    for (int i = 0; i < CSPACE_SIZE; i++) {
        if (src->caps[i].type != CAP_TYPE_NONE) {
            dst->caps[i] = src->caps[i];
            // The copy is independent: it is not derived from the source, so
            // revocation in the source CSpace never reaches the destination.
            dst->caps[i].parent = CAP_NO_SLOT;
            dst->caps[i].first_child = CAP_NO_SLOT;
            dst->caps[i].next_sibling = CAP_NO_SLOT;
            dst->used++;
        }
    }

    spinlock_unlock_irqrestore(&second->lock, s2);
    spinlock_unlock_irqrestore(&first->lock, s1);
    return 0;
}

int32_t cap_first_child(cspace_t *cs, uint32_t index) {
    if (!cs || index >= CSPACE_SIZE) return CAP_NO_SLOT;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    int32_t fc = slot_live(cs, index) ? cs->caps[index].first_child
                                      : CAP_NO_SLOT;
    spinlock_unlock_irqrestore(&cs->lock, st);
    return fc;
}

int32_t cap_next_sibling(cspace_t *cs, int32_t index) {
    if (!cs || index < 0 || index >= CSPACE_SIZE) return CAP_NO_SLOT;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&cs->lock);
    int32_t ns = slot_live(cs, (uint32_t)index)
                     ? cs->caps[index].next_sibling
                     : CAP_NO_SLOT;
    spinlock_unlock_irqrestore(&cs->lock, st);
    return ns;
}
