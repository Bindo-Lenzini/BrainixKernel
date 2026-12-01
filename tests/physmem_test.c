#include <stdint.h>
#include <stdio.h>
#include <pthread.h>

#include "dtb.h"
#include "mmu.h"
#include "physmem.h"

#define ALLOC_THREAD_COUNT 4
#define ALLOCS_PER_THREAD 2
#define ALLOC_STRESS_ROUNDS 100

char _end;

static void *concurrent_pages[ALLOC_STRESS_ROUNDS]
                             [ALLOC_THREAD_COUNT]
                             [ALLOCS_PER_THREAD];
static int concurrent_release[ALLOC_STRESS_ROUNDS];
static unsigned int concurrent_arrived;

static void *allocate_concurrently(void *argument) {
    unsigned int thread_id = (unsigned int)(uintptr_t)argument;
    for (unsigned int round = 0; round < ALLOC_STRESS_ROUNDS; round++) {
        for (unsigned int i = 0; i < ALLOCS_PER_THREAD; i++) {
            concurrent_pages[round][thread_id][i] = phys_alloc_page();
        }
        __atomic_add_fetch(&concurrent_arrived, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&concurrent_release[round],
                                __ATOMIC_ACQUIRE)) {
        }
        for (unsigned int i = 0; i < ALLOCS_PER_THREAD; i++) {
            phys_free_page(concurrent_pages[round][thread_id][i]);
        }
    }
    return 0;
}

int dtb_get_ram_banks(ram_bank_t *out, int max) {
    if (!out || max < 1) return 0;
    uint64_t kernel_end_pa = (uint64_t)(uintptr_t)&_end -
                             KERNEL_VA_OFFSET;
    uint64_t base = (kernel_end_pa + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    out[0].base = base + PAGE_SIZE;
    out[0].size = 16 * PAGE_SIZE;
    return 1;
}

const void *dtb_get_ptr(void) {
    return 0;
}

static int check(int condition, const char *description) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", description);
        return 0;
    }
    printf("PASS: %s\n", description);
    return 1;
}

int main(void) {
    physmem_init();
    int failures = 0;
    uint64_t initial_free = physmem_free_pages();

    failures += !check(initial_free == 16,
                       "host fixture initializes a bounded physical bank");
    failures += !check(phys_alloc_pages(0) == 0 &&
                       phys_alloc_pages(initial_free + 1) == 0 &&
                       phys_alloc_pages(UINT64_MAX) == 0 &&
                       physmem_free_pages() == initial_free,
                       "zero, oversized and overflowing requests fail without touching bitmap");

    void *pages = phys_alloc_pages(2);
    failures += !check(pages != 0 &&
                       physmem_free_pages() == initial_free - 2,
                       "valid contiguous allocation reserves exactly requested pages");
    if (pages) {
        phys_free_page(pages);
        phys_free_page((uint8_t *)pages + PAGE_SIZE);
    }
    failures += !check(physmem_free_pages() == initial_free,
                       "free returns contiguous pages to allocator");

    void *blocker = phys_alloc_page();
    void *run = phys_alloc_pages(3);
    failures += !check(blocker != 0 && run != 0 &&
                       (uint8_t *)run == (uint8_t *)blocker + PAGE_SIZE,
                       "linear scan finds the next contiguous run after fragmentation");
    if (run) {
        for (uint64_t i = 0; i < 3; i++)
            phys_free_page((uint8_t *)run + i * PAGE_SIZE);
    }
    if (blocker) phys_free_page(blocker);
    failures += !check(physmem_free_pages() == initial_free,
                       "fragmented allocation cleanup restores every page");

    void *mapped_page = phys_alloc_page();
    int mapping_added = mapped_page &&
        phys_mapping_add(mapped_page, 1, 0);
    failures += !check(mapping_added &&
                       !phys_mapping_add(mapped_page, 0, 1),
                       "physical mapping tracker rejects writable/executable aliases");
    if (mapped_page) {
        phys_free_page(mapped_page);
        failures += !check(phys_get_ref(mapped_page) == 1,
                           "mapped physical pages cannot be freed before unmapping");
        phys_mapping_remove(mapped_page, 1, 0);
        phys_free_page(mapped_page);
    }
    failures += !check(physmem_free_pages() == initial_free,
                       "mapping tracker cleanup restores the allocator");

    pthread_t workers[ALLOC_THREAD_COUNT];
    unsigned int workers_started = 0;
    for (; workers_started < ALLOC_THREAD_COUNT; workers_started++) {
        if (pthread_create(&workers[workers_started], 0,
                           allocate_concurrently,
                           (void *)(uintptr_t)workers_started) != 0) {
            fprintf(stderr, "FAIL: create physical allocator worker\n");
            break;
        }
    }
    if (workers_started != ALLOC_THREAD_COUNT) {
        for (unsigned int round = 0; round < ALLOC_STRESS_ROUNDS; round++)
            __atomic_store_n(&concurrent_release[round], 1, __ATOMIC_RELEASE);
        for (unsigned int i = 0; i < workers_started; i++)
            pthread_join(workers[i], 0);
        return 1;
    }

    int concurrent_unique = 1;
    for (unsigned int round = 0; round < ALLOC_STRESS_ROUNDS; round++) {
        unsigned int expected = (round + 1) * ALLOC_THREAD_COUNT;
        while (__atomic_load_n(&concurrent_arrived, __ATOMIC_ACQUIRE) <
               expected) {
        }

        void *allocated[ALLOC_THREAD_COUNT * ALLOCS_PER_THREAD];
        unsigned int count = 0;
        for (unsigned int thread = 0; thread < ALLOC_THREAD_COUNT; thread++) {
            for (unsigned int i = 0; i < ALLOCS_PER_THREAD; i++) {
                void *page = concurrent_pages[round][thread][i];
                if (!page) {
                    concurrent_unique = 0;
                    continue;
                }
                for (unsigned int prior = 0; prior < count; prior++) {
                    if (allocated[prior] == page) concurrent_unique = 0;
                }
                allocated[count++] = page;
            }
        }
        __atomic_store_n(&concurrent_release[round], 1, __ATOMIC_RELEASE);
    }
    for (unsigned int i = 0; i < ALLOC_THREAD_COUNT; i++)
        pthread_join(workers[i], 0);
    failures += !check(concurrent_unique,
                       "four-thread allocation stress returns distinct live pages");
    failures += !check(physmem_free_pages() == initial_free,
                       "concurrent allocation stress returns all pages");
    return failures != 0;
}
