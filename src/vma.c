#include "vma.h"
#include "task.h"
#include "heap.h"
#include "mmu.h"
#include "physmem.h"

static uint32_t wx_prot(uint32_t prot) {
    if ((prot & VM_EXEC) && (prot & VM_WRITE))
        prot &= ~VM_WRITE;
    return prot;
}

int vm_add(struct task *t, uint64_t start, uint64_t end,
           uint32_t prot, uint32_t flags,
           const uint8_t *file, uint64_t file_off,
           uint64_t filesz, uint64_t seg_vaddr)
{
    if (!t || end <= start) return 0;
    start &= ~0xFFFull;
    end = (end + 0xFFFull) & ~0xFFFull;

    vm_area_t *v = (vm_area_t *)kmalloc(sizeof(*v));
    if (!v) return 0;
    v->start = start;
    v->end = end;
    v->prot = wx_prot(prot);
    v->flags = flags;
    v->file = file;
    v->file_off = file_off;
    v->filesz = filesz;
    v->seg_vaddr = seg_vaddr;
    v->next = t->vma;
    t->vma = v;
    return 1;
}

vm_area_t *vm_find(struct task *t, uint64_t va) {
    if (!t) return 0;
    for (vm_area_t *v = t->vma; v; v = v->next) {
        if (va >= v->start && va < v->end) return v;
    }
    return 0;
}

void vm_clear(struct task *t) {
    if (!t) return;
    vm_area_t *v = t->vma;
    while (v) {
        vm_area_t *n = v->next;
        kfree(v);
        v = n;
    }
    t->vma = 0;
}

int vm_clone(struct task *dst, const struct task *src) {
    if (!dst || !src) return 0;
    vm_clear(dst);
    for (vm_area_t *v = src->vma; v; v = v->next) {
        if (!vm_add(dst, v->start, v->end, v->prot, v->flags,
                    v->file, v->file_off, v->filesz, v->seg_vaddr))
            return 0;
    }
    return 1;
}

int vm_handle_fault(struct task *t, uint64_t va, int is_write, int is_exec) {
    if (!t || !task_ttbr0(t)) return 0;
    if (va >= USER_VA_LIMIT) return 0;

    vm_area_t *v = vm_find(t, va);
    if (!v) return 0;
    if (is_write && !(v->prot & VM_WRITE)) return 0;
    if (is_exec && !(v->prot & VM_EXEC)) return 0;

    uint64_t page_va = va & ~0xFFFull;
    uint8_t *pg = (uint8_t *)phys_alloc_page();
    if (!pg) return 0;
    for (int i = 0; i < (int)PAGE_SIZE; i++) pg[i] = 0;

    if ((v->flags & VM_ELF) && v->file) {
        uint64_t seg_off = page_va - v->seg_vaddr;
        if (seg_off < v->filesz) {
            uint64_t n = v->filesz - seg_off;
            if (n > PAGE_SIZE) n = PAGE_SIZE;
            const uint8_t *src = v->file + v->file_off + seg_off;
            for (uint64_t i = 0; i < n; i++) pg[i] = src[i];
        }
    }

    if (!mmu_map_user_page_prot(task_ttbr0(t), page_va, KVA_TO_PA(pg),
                                v->prot, task_asid(t))) {
        phys_free_page(pg);
        return 0;
    }
    return 1;
}
