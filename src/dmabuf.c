// BrainixKernel — src/dmabuf.c
//
// dma-buf implementation (see include/dmabuf.h). Reference-counted shared
// buffer. Pure C11, host-testable.

#include "dmabuf.h"

#ifdef DMABUF_HOST_TEST
#include <stdlib.h>
#include <string.h>
#define db_alloc malloc
#define db_free   free
#else
#include "heap.h"
#define db_alloc kmalloc
#define db_free   kfree
#endif

struct dmabuf {
    uint32_t w, h, fourcc, stride;
    void *backing;      // opaque memory owner (VMO in kernel, buffer in tests)
    void *cpu_addr;     // CPU-mapped address for rendering
    uint32_t refcount;
};

dmabuf_t *dmabuf_create(uint32_t w, uint32_t h, uint32_t fourcc,
                        uint32_t stride, void *backing, void *cpu_addr) {
    if (!w || !h || !fourcc || !stride || !backing || !cpu_addr) return 0;
    dmabuf_t *d = (dmabuf_t *)db_alloc(sizeof(*d));
    if (!d) return 0;
    d->w = w; d->h = h; d->fourcc = fourcc; d->stride = stride;
    d->backing = backing; d->cpu_addr = cpu_addr;
    d->refcount = 1;
    return d;
}

void dmabuf_ref(dmabuf_t *d) {
    if (d) d->refcount++;
}

void dmabuf_unref(dmabuf_t *d) {
    if (!d) return;
    if (d->refcount > 0) d->refcount--;
    if (d->refcount == 0) db_free(d);
}

uint32_t dmabuf_width(dmabuf_t *d) { return d ? d->w : 0; }
uint32_t dmabuf_height(dmabuf_t *d) { return d ? d->h : 0; }
uint32_t dmabuf_fourcc(dmabuf_t *d) { return d ? d->fourcc : 0; }
uint32_t dmabuf_stride(dmabuf_t *d) { return d ? d->stride : 0; }
void    *dmabuf_backing(dmabuf_t *d) { return d ? d->backing : 0; }
void    *dmabuf_cpu_addr(dmabuf_t *d) { return d ? d->cpu_addr : 0; }
uint32_t dmabuf_refcount(dmabuf_t *d) { return d ? d->refcount : 0; }
