// BrainixKernel — include/dmabuf.h
//
// dma-buf: a shared buffer object that a producer exports and a consumer
// imports (Linux dma-buf model, simplified). It is the plumbing between the
// renderer (Vulkan/WSI) and the display (KMS): the renderer produces a frame
// into a dma-buf, the compositor imports it as a KMS framebuffer, and the KMS
// layer scans it out. The buffer is alive while any holder keeps a reference.
//
// A dma-buf wraps an opaque backing (in the kernel a VMO, whose physical pages
// the device scans out; in host tests a heap buffer) plus a CPU-mapped address
// for rendering. It carries the geometry (width/height/fourcc/stride) so the
// KMS layer can build a framebuffer from it without re-parsing the backing.
//
// Pure C11, no kernel deps beyond the allocator, so it is unit-tested on the
// host (tests/dmabuf_test.c, DMABUF_HOST_TEST).

#ifndef BRAINIX_DMABUF_H
#define BRAINIX_DMABUF_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dmabuf dmabuf_t;

// Create a dma-buf. `backing` is the opaque memory owner (the kernel passes a
// VMO; host tests pass the buffer itself); `cpu_addr` is the CPU-mapped
// address the renderer writes to (KVA in the kernel, the buffer in host
// tests). The dma-buf holds one reference (the creator's). `stride` is bytes
// per row; `fourcc` is a DRM fourcc (KMS_FOURCC_*).
dmabuf_t *dmabuf_create(uint32_t w, uint32_t h, uint32_t fourcc,
                        uint32_t stride, void *backing, void *cpu_addr);

// Reference counting. The dma-buf is freed when the last reference is dropped.
void dmabuf_ref(dmabuf_t *d);
void dmabuf_unref(dmabuf_t *d);

// Accessors.
uint32_t dmabuf_width(dmabuf_t *d);
uint32_t dmabuf_height(dmabuf_t *d);
uint32_t dmabuf_fourcc(dmabuf_t *d);
uint32_t dmabuf_stride(dmabuf_t *d);
void    *dmabuf_backing(dmabuf_t *d);     // the opaque memory owner
void    *dmabuf_cpu_addr(dmabuf_t *d);    // CPU-mapped address for rendering
uint32_t dmabuf_refcount(dmabuf_t *d);

#ifdef __cplusplus
}
#endif

#endif // BRAINIX_DMABUF_H
