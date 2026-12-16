// BrainixKernel — src/wl.c
//
// Wayland-style compositor wire protocol (see include/wl.h). Message
// encode/decode + object registry + dispatch. Pure C11, host-testable.
//
// Wire format (per message, little-endian like the Wayland protocol):
//   u32 object_id
//   u16 size          (bytes, including the 8-byte header)
//   u16 opcode        (request/event index)
//   args, each per type:
//     UINT      u32
//     INT       i32
//     FIXED     i32 (24.8 fixed-point)
//     STRING    u32 len (includes NUL) + bytes + NUL; len=0 => NULL
//     OBJECT    u32 id
//     ARRAY     u32 len + bytes
//     FD        u32 handle
// Strings/arrays are not aligned beyond the u32 length.

#include "wl.h"

#ifdef WL_HOST_TEST
#include <stdlib.h>
#include <string.h>
#define wl_alloc malloc
#define wl_free   free
#else
#include "heap.h"
// The kernel has no libc; memset/memcpy are defined by src/ttf.c (always
// linked).
extern void *memset(void *dst, int c, size_t n);
extern void *memcpy(void *dst, const void *src, size_t n);
#define wl_alloc kmalloc
#define wl_free   kfree
#endif

// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------

struct wl_object {
    uint32_t id;
    const wl_interface_t *iface;
    wl_handler_t handler;
    void *opaque;
};

struct wl_registry {
    struct wl_object *objs;
    uint32_t count, cap;
};

wl_registry_t *wl_registry_create(void) {
    wl_registry_t *r = (wl_registry_t *)wl_alloc(sizeof(*r));
    if (!r) return 0;
    r->objs = 0; r->count = 0; r->cap = 0;
    return r;
}

void wl_registry_destroy(wl_registry_t *r) {
    if (!r) return;
    if (r->objs) wl_free(r->objs);
    wl_free(r);
}

static int find_slot(wl_registry_t *r, uint32_t id) {
    for (uint32_t i = 0; i < r->count; i++)
        if (r->objs[i].id == id) return (int)i;
    return -1;
}

int wl_object_create(wl_registry_t *r, uint32_t id, const wl_interface_t *iface,
                     wl_handler_t handler, void *opaque) {
    if (!r || id == 0) return 0;
    if (find_slot(r, id) >= 0) return 0;       // id already in use
    if (r->count >= r->cap) {
        uint32_t ncap = r->cap ? r->cap * 2 : 16;
        struct wl_object *n = (struct wl_object *)wl_alloc(ncap * sizeof(*n));
        if (!n) return 0;
        if (r->objs) { memcpy(n, r->objs, r->count * sizeof(*n)); wl_free(r->objs); }
        r->objs = n; r->cap = ncap;
    }
    r->objs[r->count].id = id;
    r->objs[r->count].iface = iface;
    r->objs[r->count].handler = handler;
    r->objs[r->count].opaque = opaque;
    r->count++;
    return 1;
}

void wl_object_destroy(wl_registry_t *r, uint32_t id) {
    if (!r) return;
    int idx = find_slot(r, id);
    if (idx < 0) return;
    r->objs[idx] = r->objs[r->count - 1];   // swap-with-last
    r->count--;
}

int wl_object_lookup(wl_registry_t *r, uint32_t id, wl_handler_t *handler,
                     void **opaque) {
    if (!r) return 0;
    int idx = find_slot(r, id);
    if (idx < 0) return 0;
    if (handler) *handler = r->objs[idx].handler;
    if (opaque) *opaque = r->objs[idx].opaque;
    return 1;
}

const wl_interface_t *wl_object_interface(wl_registry_t *r, uint32_t id) {
    if (!r) return 0;
    int idx = find_slot(r, id);
    return idx < 0 ? 0 : r->objs[idx].iface;
}

// ---------------------------------------------------------------------------
// Message encode/decode
// ---------------------------------------------------------------------------

uint32_t wl_message_size(const wl_message_t *msg) {
    if (!msg) return 0;
    uint32_t size = 8;   // header: object_id + size + opcode
    for (uint32_t i = 0; i < msg->count && i < WL_MAX_ARGS; i++) {
        switch (msg->args[i].type) {
        case WL_ARG_UINT: case WL_ARG_INT: case WL_ARG_FIXED:
        case WL_ARG_OBJECT: case WL_ARG_FD: case WL_ARG_NEW_ID:
            size += 4; break;
        case WL_ARG_STRING:
            if (!msg->args[i].str) size += 4;             // NULL: len=0
            else size += 4 + msg->args[i].len + 1;        // len + bytes + NUL
            break;
        case WL_ARG_ARRAY:
            size += 4 + msg->args[i].len;                 // len + bytes
            break;
        default: return 0;
        }
    }
    return size;
}

static void put32(uint8_t *buf, uint32_t v) {
    buf[0] = (uint8_t)v; buf[1] = (uint8_t)(v >> 8);
    buf[2] = (uint8_t)(v >> 16); buf[3] = (uint8_t)(v >> 24);
}

uint32_t wl_encode(const wl_message_t *msg, uint8_t *buf, uint32_t cap) {
    if (!msg || !buf) return 0;
    uint32_t size = wl_message_size(msg);
    if (size == 0 || size > cap || size > 0xFFFF) return 0;
    if (msg->opcode > 0xFFFF) return 0;
    put32(buf, msg->object_id);
    buf[4] = (uint8_t)size; buf[5] = (uint8_t)(size >> 8);
    buf[6] = (uint8_t)msg->opcode; buf[7] = (uint8_t)(msg->opcode >> 8);
    uint32_t off = 8;
    for (uint32_t i = 0; i < msg->count && i < WL_MAX_ARGS; i++) {
        const wl_arg_t *a = &msg->args[i];
        switch (a->type) {
        case WL_ARG_UINT: case WL_ARG_OBJECT: case WL_ARG_FD: case WL_ARG_NEW_ID:
            put32(buf + off, a->u); off += 4; break;
        case WL_ARG_INT: case WL_ARG_FIXED:
            put32(buf + off, (uint32_t)a->i); off += 4; break;
        case WL_ARG_STRING:
            if (!a->str) { put32(buf + off, 0); off += 4; }
            else {
                put32(buf + off, a->len + 1); off += 4;
                for (uint32_t k = 0; k < a->len; k++) buf[off++] = (uint8_t)a->str[k];
                buf[off++] = 0;   // NUL
            }
            break;
        case WL_ARG_ARRAY:
            put32(buf + off, a->len); off += 4;
            for (uint32_t k = 0; k < a->len; k++) buf[off++] = ((const uint8_t*)a->arr)[k];
            break;
        default: return 0;
        }
    }
    return off;   // == size
}

static uint32_t get32(const uint8_t *buf) {
    return (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
           ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
}

uint32_t wl_decode(const uint8_t *buf, uint32_t len, wl_message_t *msg,
                   const wl_sig_t *sig) {
    if (!buf || !msg || len < 8) return 0;
    uint32_t size = get32(buf + 4) & 0xFFFF;
    if (size < 8 || size > len) return 0;
    msg->object_id = get32(buf);
    msg->opcode = (uint32_t)buf[6] | ((uint32_t)buf[7] << 8);
    uint32_t off = 8;
    msg->count = 0;
    if (!sig) {
        // Header-only decode: validate the body size and stop.
        return size;
    }
    uint32_t nargs = sig->arg_count;
    if (nargs > WL_MAX_ARGS) nargs = WL_MAX_ARGS;
    for (uint32_t i = 0; i < nargs && off + 4 <= size; i++) {
        wl_arg_t *a = &msg->args[i];
        memset(a, 0, sizeof(*a));
        a->type = sig->arg_types[i];
        switch (a->type) {
        case WL_ARG_UINT: case WL_ARG_OBJECT: case WL_ARG_FD: case WL_ARG_NEW_ID:
            a->u = get32(buf + off); off += 4; break;
        case WL_ARG_INT: case WL_ARG_FIXED:
            a->i = (int32_t)get32(buf + off); off += 4; break;
        case WL_ARG_STRING: {
            uint32_t slen = get32(buf + off); off += 4;
            if (slen == 0) { a->str = 0; a->len = 0; }
            else {
                if (off + slen > size) return 0;
                a->str = (const char *)(buf + off);
                a->len = slen - 1;           // exclude NUL
                off += slen;
            }
            break;
        }
        case WL_ARG_ARRAY: {
            uint32_t alen = get32(buf + off); off += 4;
            if (off + alen > size) return 0;
            a->arr = buf + off; a->len = alen; off += alen;
            break;
        }
        default: return 0;
        }
        msg->count++;
    }
    if (off != size) return 0;   // trailing bytes (or mismatch) => error
    return off;
}

// ---------------------------------------------------------------------------
// Dispatch
// ---------------------------------------------------------------------------

int wl_dispatch(wl_registry_t *r, const wl_message_t *msg) {
    if (!r || !msg) return 0;
    wl_handler_t h; void *op;
    if (!wl_object_lookup(r, msg->object_id, &h, &op)) return 0;
    if (!h) return 0;
    return h(op, msg);
}

int wl_dispatch_buf(wl_registry_t *r, const uint8_t *buf, uint32_t len,
                    int is_event) {
    if (!r || !buf) return 0;
    // Decode the header first (no signature) to learn the object + opcode.
    wl_message_t hdr;
    uint32_t got = wl_decode(buf, len, &hdr, 0);
    if (got == 0) return 0;
    const wl_interface_t *iface = wl_object_interface(r, hdr.object_id);
    const wl_sig_t *sig = 0;
    if (iface) {
        if (is_event) {
            if (hdr.opcode < iface->event_count) sig = &iface->events[hdr.opcode];
        } else {
            if (hdr.opcode < iface->request_count) sig = &iface->requests[hdr.opcode];
        }
    }
    wl_message_t msg;
    got = wl_decode(buf, len, &msg, sig);
    if (got == 0) return 0;
    return wl_dispatch(r, &msg);
}
