// BrainixKernel — user VMAs, demand paging, W^X policy.
#ifndef BRAINIX_VMA_H
#define BRAINIX_VMA_H

#include <stdint.h>
#include "mmu.h"

#define VM_ANON  8u
#define VM_ELF   16u

struct task;

typedef struct vm_area {
    uint64_t start;
    uint64_t end;
    uint32_t prot;
    uint32_t flags;
    const uint8_t *file;
    uint64_t file_off;
    uint64_t filesz;
    uint64_t seg_vaddr;
    struct vm_area *next;
} vm_area_t;

int  vm_add(struct task *t, uint64_t start, uint64_t end,
            uint32_t prot, uint32_t flags,
            const uint8_t *file, uint64_t file_off,
            uint64_t filesz, uint64_t seg_vaddr);
vm_area_t *vm_find(struct task *t, uint64_t va);
void vm_clear(struct task *t);
int  vm_clone(struct task *dst, const struct task *src);
int  vm_handle_fault(struct task *t, uint64_t va, int is_write, int is_exec);

#endif
