#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include "heap.h"
#include "physmem.h"

#define TEST_PAGE_COUNT 64

static uint8_t g_pages[TEST_PAGE_COUNT][PAGE_SIZE]
    __attribute__((aligned(PAGE_SIZE)));
static uint8_t g_page_used[TEST_PAGE_COUNT];
static int g_failures;

static void check(int condition, const char *name) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", name);
        g_failures++;
        return;
    }
    printf("PASS: %s\n", name);
}

void *phys_alloc_page(void) {
    for (uint32_t i = 0; i < TEST_PAGE_COUNT; i++) {
        if (!g_page_used[i]) {
            g_page_used[i] = 1;
            return g_pages[i];
        }
    }
    return 0;
}

void *phys_alloc_pages(uint64_t count) {
    if (count == 0 || count > TEST_PAGE_COUNT) return 0;
    for (uint32_t start = 0; start + count <= TEST_PAGE_COUNT; start++) {
        uint64_t i = 0;
        while (i < count && !g_page_used[start + i]) i++;
        if (i != count) {
            start += (uint32_t)i;
            continue;
        }
        for (i = 0; i < count; i++) g_page_used[start + i] = 1;
        return g_pages[start];
    }
    return 0;
}

void phys_free_page(void *page) {
    for (uint32_t i = 0; i < TEST_PAGE_COUNT; i++) {
        if (page == g_pages[i]) {
            g_page_used[i] = 0;
            return;
        }
    }
}

static uint32_t used_page_count(void) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < TEST_PAGE_COUNT; i++) count += g_page_used[i];
    return count;
}

int main(void) {
    heap_init();
    check(kmalloc(0) == 0, "zero-sized allocation is rejected");

    uint8_t *small = (uint8_t *)kmalloc(32);
    uint8_t *slab_max = (uint8_t *)kmalloc(2048);
    check(small && slab_max &&
          ((uintptr_t)small & 15u) == 0 &&
          ((uintptr_t)slab_max & 15u) == 0,
          "slab allocations are available and aligned");

    uint8_t *page_sized = (uint8_t *)kmalloc(4096);
    check(page_sized && ((uintptr_t)page_sized & 15u) == 0,
          "4096-byte payload uses the large-allocation path");
    if (page_sized) {
        page_sized[0] = 0xA5;
        page_sized[4095] = 0x5A;
        check(page_sized[0] == 0xA5 && page_sized[4095] == 0x5A,
              "full 4096-byte payload is writable");
    }

    uint8_t *max = (uint8_t *)kmalloc(HEAP_MAX_ALLOC);
    check(max != 0, "maximum supported allocation succeeds");
    check(kmalloc(HEAP_MAX_ALLOC + 1u) == 0,
          "allocation above the configured limit is rejected");

    if (page_sized) kfree(page_sized);
    if (max) kfree(max);
    check(used_page_count() == 2,
          "large allocation pages are all returned to physmem");

    if (small) kfree(small);
    if (slab_max) kfree(slab_max);
    uint8_t *reused_small = (uint8_t *)kmalloc(32);
    check(reused_small != 0 && used_page_count() == 2,
          "freed slab objects are reused without another page");
    if (reused_small) kfree(reused_small);
    return g_failures == 0 ? 0 : 1;
}
