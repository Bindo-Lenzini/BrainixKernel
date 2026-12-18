#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "mmu.h"
#include "physmem.h"

#define TEST_PAGE_LIMIT 128
#define PTE_VALID       (1ull << 0)
#define PTE_AP_RDONLY   (1ull << 7)
#define PTE_SW_COW      (1ull << 55)
#define PTE_SW_SHARED   (1ull << 56)
#define PTE_AP_USER_RW  (1ull << 6)
#define PTE_UXN         (1ull << 54)
#define PTE_PA_MASK     0x0000FFFFFFFFF000ULL

typedef struct {
    uint8_t *address;
    uint16_t refs;
    uint16_t writable_mappings;
    uint16_t executable_mappings;
} test_page_t;

static test_page_t pages[TEST_PAGE_LIMIT];
static int fail_after = -1;

void *phys_alloc_page(void) {
    if (fail_after == 0) {
        fail_after = -1;
        return NULL;
    }
    if (fail_after > 0) fail_after--;

    for (int i = 0; i < TEST_PAGE_LIMIT; i++) {
        if (pages[i].address) continue;
        void *page = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
        if (!page) return NULL;
        memset(page, 0, PAGE_SIZE);
        pages[i].address = page;
        pages[i].refs = 1;
        pages[i].writable_mappings = 0;
        pages[i].executable_mappings = 0;
        return page;
    }
    return NULL;
}

void phys_free_page(void *address) {
    for (int i = 0; i < TEST_PAGE_LIMIT; i++) {
        if (pages[i].address != address) continue;
        if (pages[i].refs > 1) {
            pages[i].refs--;
        } else {
            if (pages[i].writable_mappings ||
                pages[i].executable_mappings) return;
            free(pages[i].address);
            pages[i].address = NULL;
            pages[i].refs = 0;
            pages[i].writable_mappings = 0;
            pages[i].executable_mappings = 0;
        }
        return;
    }
}

void phys_inc_ref(void *address) {
    for (int i = 0; i < TEST_PAGE_LIMIT; i++) {
        if (pages[i].address == address && pages[i].refs != UINT16_MAX) {
            pages[i].refs++;
            return;
        }
    }
}

uint16_t phys_get_ref(void *address) {
    for (int i = 0; i < TEST_PAGE_LIMIT; i++) {
        if (pages[i].address == address) return pages[i].refs;
    }
    return 0;
}

int phys_mapping_add(void *address, int writable, int executable) {
    if (!address || (writable && executable)) return 0;
    for (int i = 0; i < TEST_PAGE_LIMIT; i++) {
        test_page_t *page = &pages[i];
        if (page->address != address || page->refs == 0) continue;
        if ((writable && page->executable_mappings != 0) ||
            (executable && page->writable_mappings != 0) ||
            (writable && page->writable_mappings == UINT16_MAX) ||
            (executable && page->executable_mappings == UINT16_MAX)) {
            return 0;
        }
        if (writable) page->writable_mappings++;
        if (executable) page->executable_mappings++;
        return 1;
    }
    return 0;
}

void phys_mapping_remove(void *address, int writable, int executable) {
    if (!address || (writable && executable)) return;
    for (int i = 0; i < TEST_PAGE_LIMIT; i++) {
        test_page_t *page = &pages[i];
        if (page->address != address) continue;
        if (writable && page->writable_mappings != 0)
            page->writable_mappings--;
        if (executable && page->executable_mappings != 0)
            page->executable_mappings--;
        return;
    }
}

static int active_pages(void) {
    int count = 0;
    for (int i = 0; i < TEST_PAGE_LIMIT; i++)
        if (pages[i].address) count++;
    return count;
}

static uint64_t *leaf_entry(uint64_t l0_pa, uint64_t va) {
    uint64_t *table = PA_TO_KVA(l0_pa);
    for (int level = 0; level < 3; level++) {
        uint64_t index = (va >> (39 - 9 * level)) & 0x1FF;
        if (!(table[index] & PTE_VALID)) return NULL;
        table = PA_TO_KVA(table[index] & PTE_PA_MASK);
    }
    uint64_t index = (va >> 12) & 0x1FF;
    return &table[index];
}

static int check(int condition, const char *description) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", description);
        return 0;
    }
    printf("PASS: %s\n", description);
    return 1;
}

#define ASID_TEST_THREAD_COUNT 6
#define ASID_TEST_PER_THREAD   32

typedef struct {
    uint16_t ids[ASID_TEST_PER_THREAD];
    int count;
} asid_thread_result_t;

static void *allocate_asids(void *context) {
    asid_thread_result_t *result = (asid_thread_result_t *)context;
    for (int i = 0; i < ASID_TEST_PER_THREAD; i++) {
        uint16_t asid = mmu_alloc_asid();
        if (asid == 0) break;
        result->ids[result->count++] = asid;
    }
    return NULL;
}

int main(void) {
    const uint64_t va = USER_CODE_BASE;
    uint64_t parent_l0 = mmu_create_user_as();
    uint8_t *original_page = phys_alloc_page();
    int passed = 1;

    if (!parent_l0 || !original_page) {
        fprintf(stderr, "FAIL: test fixture allocation\n");
        return 1;
    }
    original_page[0] = 0x5A;
    if (!mmu_map_user_page_prot(parent_l0, va, KVA_TO_PA(original_page),
                                VM_READ | VM_WRITE, 1)) {
        fprintf(stderr, "FAIL: map writable source page\n");
        return 1;
    }

    uint64_t *parent_entry = leaf_entry(parent_l0, va);
    if (!parent_entry) {
        fprintf(stderr, "FAIL: source page table lookup\n");
        return 1;
    }
    uint64_t original_entry = *parent_entry;
    int baseline_pages = active_pages();
    passed &= check(phys_get_ref(original_page) == 1,
                    "source page starts with one reference");

    uint64_t alias_l0 = mmu_create_user_as();
    passed &= check(alias_l0 &&
                    !mmu_map_user_page_prot(alias_l0, va,
                                            KVA_TO_PA(original_page),
                                            VM_READ | VM_EXEC, 3) &&
                    active_pages() == baseline_pages + 1 &&
                    phys_get_ref(original_page) == 1,
                    "writable page cannot acquire an executable alias or leak tables");
    if (alias_l0) mmu_destroy_user_as(alias_l0, 3);

    uint64_t map_root = mmu_create_user_as();
    uint8_t *map_page = phys_alloc_page();
    if (!map_root || !map_page) {
        fprintf(stderr, "FAIL: mapping rollback fixture\n");
        return 1;
    }
    int map_baseline = active_pages();
    for (int successful_allocations = 0; successful_allocations < 3;
         successful_allocations++) {
        fail_after = successful_allocations;
        int mapped = mmu_map_user_page_prot(
            map_root, USER_CODE_BASE, KVA_TO_PA(map_page),
            VM_READ | VM_WRITE, 4);
        fail_after = -1;
        passed &= check(!mapped && active_pages() == map_baseline,
                        "failed user mapping releases partial page tables");
    }
    mmu_destroy_user_as(map_root, 4);
    phys_free_page(map_page);

    for (int successful_allocations = 0; successful_allocations < 3;
         successful_allocations++) {
        uint64_t child_l0 = mmu_create_user_as();
        if (!child_l0) {
            fprintf(stderr, "FAIL: child root allocation\n");
            return 1;
        }
        fail_after = successful_allocations;
        int cloned = mmu_clone_user_as_cow(parent_l0, 1, child_l0, 2);
        fail_after = -1;
        passed &= check(!cloned, "COW clone reports intermediate allocation failure");
        passed &= check(active_pages() == baseline_pages,
                        "failed COW clone releases all partial tables");
        passed &= check(*parent_entry == original_entry &&
                        phys_get_ref(original_page) == 1,
                        "failed COW clone leaves parent mappings unchanged");
    }

    uint64_t child_l0 = mmu_create_user_as();
    if (!child_l0) {
        fprintf(stderr, "FAIL: saturation child root allocation\n");
        return 1;
    }
    for (int i = 0; i < TEST_PAGE_LIMIT; i++) {
        if (pages[i].address == original_page) pages[i].refs = UINT16_MAX;
    }
    int saturated_clone = mmu_clone_user_as_cow(parent_l0, 1, child_l0, 2);
    for (int i = 0; i < TEST_PAGE_LIMIT; i++) {
        if (pages[i].address == original_page) pages[i].refs = 1;
    }
    passed &= check(!saturated_clone && active_pages() == baseline_pages,
                    "COW clone rejects saturated refcount without leaking tables");
    passed &= check(*parent_entry == original_entry,
                    "refcount overflow rejection leaves parent writable");

    child_l0 = mmu_create_user_as();
    if (!child_l0 ||
        !mmu_clone_user_as_cow(parent_l0, 1, child_l0, 2)) {
        fprintf(stderr, "FAIL: successful COW clone setup\n");
        return 1;
    }
    uint64_t shared_entry = *parent_entry;
    passed &= check((shared_entry & (PTE_AP_RDONLY | PTE_SW_COW)) ==
                    (PTE_AP_RDONLY | PTE_SW_COW) &&
                    phys_get_ref(original_page) == 2,
                    "successful COW clone shares and protects writable page");

    int shared_pages = active_pages();
    fail_after = 0;
    int fault_handled = mmu_cow_fault(parent_l0, 1, va);
    fail_after = -1;
    passed &= check(!fault_handled && active_pages() == shared_pages,
                    "COW fault reports copy allocation failure without leaking");
    passed &= check(*parent_entry == shared_entry &&
                    phys_get_ref(original_page) == 2 &&
                    original_page[0] == 0x5A,
                    "failed COW fault preserves shared mapping and contents");

    passed &= check(mmu_cow_fault(parent_l0, 1, va),
                    "COW fault succeeds when allocation becomes available");
    uint64_t copied_entry = *parent_entry;
    uint8_t *copied_page = PA_TO_KVA(copied_entry & PTE_PA_MASK);
    passed &= check((copied_entry & PTE_SW_COW) == 0 &&
                    copied_page != original_page && copied_page[0] == 0x5A &&
                    phys_get_ref(original_page) == 1,
                    "successful COW fault copies data and drops shared reference");

    mmu_destroy_user_as(child_l0, 2);
    mmu_destroy_user_as(parent_l0, 1);
    passed &= check(active_pages() == 0,
                    "COW test teardown releases all address-space pages");

    const uint64_t shared_va = USER_HEAP_BASE;
    parent_l0 = mmu_create_user_as();
    uint8_t *shared_backing = phys_alloc_page();
    if (!parent_l0 || !shared_backing) {
        fprintf(stderr, "FAIL: shared-page fixture allocation\n");
        return 1;
    }
    shared_backing[0] = 0x33;
    phys_inc_ref(shared_backing);
    if (!mmu_map_user_shared_page(parent_l0, shared_va,
                                  KVA_TO_PA(shared_backing), 1)) {
        fprintf(stderr, "FAIL: map shared page\n");
        return 1;
    }
    child_l0 = mmu_create_user_as();
    if (!child_l0 ||
        !mmu_clone_user_as_cow(parent_l0, 1, child_l0, 2)) {
        fprintf(stderr, "FAIL: clone address space with shared page\n");
        return 1;
    }
    uint64_t *shared_parent_entry = leaf_entry(parent_l0, shared_va);
    uint64_t *shared_child_entry = leaf_entry(child_l0, shared_va);
    passed &= check(shared_parent_entry && shared_child_entry &&
                    ((*shared_parent_entry & PTE_PA_MASK) ==
                     (*shared_child_entry & PTE_PA_MASK)) &&
                    (*shared_parent_entry & PTE_SW_SHARED) &&
                    (*shared_child_entry & PTE_SW_SHARED) &&
                    !(*shared_child_entry & (PTE_AP_RDONLY | PTE_SW_COW)) &&
                    (*shared_child_entry & PTE_AP_USER_RW) &&
                    phys_get_ref(shared_backing) == 3,
                    "COW fork preserves shared writable mapping and references");
    shared_backing[0] = 0x7C;
    passed &= check(!mmu_cow_fault(child_l0, 2, shared_va) &&
                    PA_TO_KVA(*shared_child_entry & PTE_PA_MASK) ==
                        shared_backing &&
                    shared_backing[0] == 0x7C,
                    "shared page writes remain visible without COW fault");

    int pages_before_unmap = active_pages();
    passed &= check(mmu_unmap_user_page(child_l0, shared_va, 2) &&
                    leaf_entry(child_l0, shared_va) == NULL &&
                    phys_get_ref(shared_backing) == 2 &&
                    (*shared_parent_entry & PTE_VALID) &&
                    active_pages() == pages_before_unmap - 3,
                    "unmapping a shared page releases its reference and empty tables");
    passed &= check(!mmu_unmap_user_page(child_l0, shared_va, 2),
                    "unmapping an absent page is rejected");

    mmu_destroy_user_as(child_l0, 2);
    mmu_destroy_user_as(parent_l0, 1);
    passed &= check(phys_get_ref(shared_backing) == 1,
                    "shared backing survives address-space teardown");
    phys_free_page(shared_backing);
    passed &= check(active_pages() == 0,
                    "shared-page reference teardown releases all pages");

    uint64_t readonly_src = mmu_create_user_as();
    uint8_t *readonly_page = phys_alloc_page();
    if (!readonly_src || !readonly_page ||
        !mmu_map_user_page_prot(readonly_src, USER_CODE_BASE,
                                KVA_TO_PA(readonly_page), VM_READ, 1)) {
        fprintf(stderr, "FAIL: read-only clone fixture\n");
        return 1;
    }
    int clone_baseline = active_pages();
    uint64_t readonly_dst = mmu_create_user_as();
    if (!readonly_dst) {
        fprintf(stderr, "FAIL: read-only clone destination\n");
        return 1;
    }
    fail_after = 0;
    int failed_copy_clone =
        mmu_clone_user_as(readonly_src, readonly_dst, 2);
    fail_after = -1;
    passed &= check(!failed_copy_clone && active_pages() == clone_baseline,
                    "failed eager clone releases its partial address space");

    readonly_dst = mmu_create_user_as();
    if (!readonly_dst ||
        !mmu_clone_user_as(readonly_src, readonly_dst, 2)) {
        fprintf(stderr, "FAIL: read-only clone\n");
        return 1;
    }
    uint64_t *readonly_entry = leaf_entry(readonly_dst, USER_CODE_BASE);
    passed &= check(readonly_entry &&
                    (*readonly_entry & PTE_AP_RDONLY) &&
                    (*readonly_entry & PTE_UXN),
                    "eager clone preserves read-only non-executable permissions");
    mmu_destroy_user_as(readonly_dst, 2);
    mmu_destroy_user_as(readonly_src, 1);
    passed &= check(active_pages() == 0,
                    "eager clone teardown releases every mapping");

    static uint16_t allocated_asids[ASID_MAX];
    uint16_t pool = mmu_test_asid_limit();
    int asid_count = 0;
    while (asid_count < pool) {
        uint16_t asid = mmu_alloc_asid();
        if (asid == 0) break;
        allocated_asids[asid_count++] = asid;
    }
    passed &= check(asid_count == pool,
                    "ASID allocator hands out the whole pool");
    // The pool is exhausted: allocation fails instead of stealing an ASID
    // that a live address space may still be using.
    uint16_t exhausted = mmu_alloc_asid();
    passed &= check(exhausted == 0,
                    "ASID allocator fails closed when the pool is exhausted");
    mmu_release_asid(2);
    uint16_t reused_asid = mmu_alloc_asid();
    passed &= check(reused_asid == 2,
                    "released ASID becomes reusable after invalidation");
    for (int i = 0; i < asid_count; i++) {
        if (allocated_asids[i] != 2) mmu_release_asid(allocated_asids[i]);
    }
    mmu_release_asid(reused_asid);
    (void)exhausted;
    passed &= check(mmu_alloc_asid() == 1,
                    "ASID allocator returns to its initial state after release");
    mmu_release_asid(1);

    // A small artificial pool makes exhaustion cheap to exercise.
    mmu_test_reset_asids();
    mmu_test_set_asid_limit(3);
    uint16_t a1 = mmu_alloc_asid();
    uint16_t a2 = mmu_alloc_asid();
    uint16_t a3 = mmu_alloc_asid();
    uint16_t a4 = mmu_alloc_asid();
    passed &= check(a1 == 1 && a2 == 2 && a3 == 3 && a4 == 0,
                    "ASID pool shrinks to its limit and then refuses");
    mmu_test_set_asid_limit(ASID_MAX);
    mmu_test_reset_asids();

    pthread_t threads[ASID_TEST_THREAD_COUNT];
    asid_thread_result_t results[ASID_TEST_THREAD_COUNT] = {0};
    int started = 0;
    for (; started < ASID_TEST_THREAD_COUNT; started++) {
        if (pthread_create(&threads[started], NULL, allocate_asids,
                           &results[started]) != 0) {
            break;
        }
    }
    int joined = 1;
    for (int i = 0; i < started; i++) {
        if (pthread_join(threads[i], NULL) != 0) joined = 0;
    }

    int unique = started == ASID_TEST_THREAD_COUNT && joined;
    for (int i = 0; i < started; i++) {
        if (results[i].count != ASID_TEST_PER_THREAD) unique = 0;
        for (int j = 0; j < results[i].count; j++) {
            uint16_t asid = results[i].ids[j];
            if (asid < ASID_USER_FIRST || asid > pool) unique = 0;
            for (int other = 0; other <= i; other++) {
                int limit = other == i ? j : results[other].count;
                for (int k = 0; k < limit; k++) {
                    if (results[other].ids[k] == asid) unique = 0;
                }
            }
        }
    }
    for (int i = 0; i < started; i++) {
        for (int j = 0; j < results[i].count; j++)
            mmu_release_asid(results[i].ids[j]);
    }
    passed &= check(unique,
                    "concurrent ASID allocations remain unique and in range");
    return passed ? 0 : 1;
}
