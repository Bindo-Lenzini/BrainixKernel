// BrainixKernel — vmo.h
//
// Kernel memory objects (VMO): the typed backing behind a virtual-memory
// region. A VMO is a bounded physical allocation with an explicit memory
// attribute (MAIR_EL1 index — the cacheability the pages are mapped with) and
// flags that describe how it is used. The zero-copy framebuffer swapchain is a
// VMO: the framebuffer is one VMO_ATTR_NORMAL_WB cacheable, DMA-coherent VMO
// whose pages the device DMA-reads directly through the virtio-gpu backing
// entries. Formalizing the framebuffer as a VMO (rather than a bare
// phys_alloc_pages pointer) makes the memory type part of the object, so the
// device driver knows the coherence contract (cache-clean before present) and
// the MAIR attribute that must back it.
#ifndef BRAINIX_VMO_H
#define BRAINIX_VMO_H

#include <stdint.h>
#include "mmu.h"   // VMO_ATTR_* / VMO_FLAG_*

typedef struct vmo {
    uint64_t pa;        // physical base (contiguous pages)
    uint64_t size;      // bytes
    uint32_t pages;     // page count
    uint32_t attr;      // VMO_ATTR_* (MAIR_EL1 attribute index)
    uint32_t flags;     // VMO_FLAG_*
    uint32_t refcount;  // kernel object reference count
} vmo_t;

// Allocate a contiguous physical VMO of `pages` pages with the given MAIR
// attribute index and flags. Returns 0 on allocation failure or invalid input
// (pages == 0, attr not a valid VMO_ATTR_*). The pages are kernel-owned and
// mapped in the high half (Normal WB for VMO_ATTR_NORMAL_WB); the returned VMO
// is heap-allocated and must be released with vmo_unref.
vmo_t *vmo_alloc_contig(uint32_t pages, uint32_t attr, uint32_t flags);

// Release one reference. At zero the VMO's physical pages are freed and the
// VMO itself is released. NULL is a no-op.
void vmo_unref(vmo_t *vmo);

// Increment the reference count. Returns the VMO (NULL is a no-op).
vmo_t *vmo_ref(vmo_t *vmo);

#endif
