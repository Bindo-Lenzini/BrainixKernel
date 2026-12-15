// BrainixKernel — vmo.c
//
// Kernel memory objects (see vmo.h). The framebuffer swapchain VMO is a
// contiguous physical allocation with an explicit MAIR attribute (Normal WB)
// and the DMA-coherent flag. The device side never sees the VMO itself — it
// gets a bounded CAP_TYPE_DMA_BUF over the VMO's pages through the capability
// model, so the VMO is the kernel-internal object and the capability is the
// handle.

#include "vmo.h"
#include "physmem.h"
#include "mmu.h"
#include "heap.h"

vmo_t *vmo_alloc_contig(uint32_t pages, uint32_t attr, uint32_t flags) {
    if (pages == 0) return 0;
    if (attr != VMO_ATTR_NORMAL_WB && attr != VMO_ATTR_DEVICE &&
        attr != VMO_ATTR_NORMAL_NC)
        return 0;
    void *kva = phys_alloc_pages(pages);
    if (!kva) return 0;
    vmo_t *vmo = (vmo_t *)kmalloc(sizeof(vmo_t));
    if (!vmo) {
        for (uint32_t i = 0; i < pages; i++)
            phys_free_page((uint8_t *)kva + (uint64_t)i * 4096);
        return 0;
    }
    vmo->pa = KVA_TO_PA(kva);
    vmo->size = (uint64_t)pages * 4096;
    vmo->pages = pages;
    vmo->attr = attr;
    vmo->flags = flags;
    vmo->refcount = 1;
    return vmo;
}

void vmo_unref(vmo_t *vmo) {
    if (!vmo) return;
    if (--vmo->refcount > 0) return;
    for (uint32_t i = 0; i < vmo->pages; i++)
        phys_free_page((uint8_t *)PA_TO_KVA(vmo->pa) + (uint64_t)i * 4096);
    kfree(vmo);
}

vmo_t *vmo_ref(vmo_t *vmo) {
    if (vmo) vmo->refcount++;
    return vmo;
}
