// BrainixKernel — src/wl_compositor.c
//
// The concrete compositor interface set + server-side surface state machine
// (see include/wl_compositor.h). The interface tables are pure data; the state
// machine models a client window (surface) on the compositor's side:
//
//   create_surface -> attach(buffer,x,y) -> damage(...) -> frame(cb) -> commit
//     commit applies pending state (buffer, damage, transform, scale) to the
//     live state, marks the surface dirty, and fires the pending frame
//     callbacks (wl_callback.done) plus one wl_surface.enter when the surface
//     is first mapped. This is exactly the buffer-commit cycle a compositor
//     uses to draw a client's frame and schedule the next one.
//
// Pure C11, host-testable. The transport and renderer are the caller's job;
// the server only emits events through the event sink (wl_cs_event_fn).

#include "wl_compositor.h"

#ifdef WL_COMPOSITOR_HOST_TEST
#include <stdlib.h>
#include <string.h>
#define cs_alloc malloc
#define cs_free   free
#else
#include "heap.h"
// The kernel has no libc; memset/memcpy are defined by src/ttf.c (always
// linked).
extern void *memset(void *dst, int c, size_t n);
extern void *memcpy(void *dst, const void *src, size_t n);
#define cs_alloc kmalloc
#define cs_free   kfree
#endif

// ---------------------------------------------------------------------------
// Interface tables
// ---------------------------------------------------------------------------

// wl_compositor (version 4)
static const wl_sig_t compositor_reqs[] = {
    { "create_surface", { WL_ARG_NEW_ID }, 1 },
    { "create_region",  { WL_ARG_NEW_ID }, 1 },
};
const wl_interface_t wl_compositor_interface = {
    "wl_compositor", 4, compositor_reqs, 2, 0, 0,
};

// wl_surface (version 4)
static const wl_sig_t surface_reqs[] = {
    { "destroy",            { 0 }, 0 },
    { "attach",             { WL_ARG_OBJECT, WL_ARG_INT, WL_ARG_INT }, 3 },
    { "damage",             { WL_ARG_INT, WL_ARG_INT, WL_ARG_INT, WL_ARG_INT }, 4 },
    { "frame",              { WL_ARG_NEW_ID }, 1 },
    { "set_opaque_region",  { WL_ARG_OBJECT }, 1 },
    { "set_input_region",   { WL_ARG_OBJECT }, 1 },
    { "commit",             { 0 }, 0 },
    { "set_buffer_transform", { WL_ARG_INT }, 1 },
    { "set_buffer_scale",   { WL_ARG_INT }, 1 },
};
static const wl_sig_t surface_evs[] = {
    { "enter", { WL_ARG_OBJECT }, 1 },
    { "leave", { WL_ARG_OBJECT }, 1 },
};
const wl_interface_t wl_surface_interface = {
    "wl_surface", 4, surface_reqs, 9, surface_evs, 2,
};

// wl_region (version 1)
static const wl_sig_t region_reqs[] = {
    { "destroy",  { 0 }, 0 },
    { "add",      { WL_ARG_INT, WL_ARG_INT, WL_ARG_INT, WL_ARG_INT }, 4 },
    { "subtract", { WL_ARG_INT, WL_ARG_INT, WL_ARG_INT, WL_ARG_INT }, 4 },
};
const wl_interface_t wl_region_interface = {
    "wl_region", 1, region_reqs, 3, 0, 0,
};

// wl_buffer (version 1)
static const wl_sig_t buffer_reqs[] = {
    { "destroy", { 0 }, 0 },
};
static const wl_sig_t buffer_evs[] = {
    { "release", { 0 }, 0 },
};
const wl_interface_t wl_buffer_interface = {
    "wl_buffer", 1, buffer_reqs, 1, buffer_evs, 1,
};

// wl_callback (version 1)
static const wl_sig_t callback_evs[] = {
    { "done", { WL_ARG_UINT }, 1 },
};
const wl_interface_t wl_callback_interface = {
    "wl_callback", 1, 0, 0, callback_evs, 1,
};

// wl_output (version 4)
static const wl_sig_t output_reqs[] = {
    { "release", { 0 }, 0 },
};
static const wl_sig_t output_evs[] = {
    { "geometry", { WL_ARG_INT, WL_ARG_INT, WL_ARG_INT, WL_ARG_INT, WL_ARG_INT,
                    WL_ARG_STRING, WL_ARG_STRING, WL_ARG_INT }, 8 },
    { "mode",     { WL_ARG_UINT, WL_ARG_INT, WL_ARG_INT, WL_ARG_INT }, 4 },
    { "scale",    { WL_ARG_INT }, 1 },
    { "done",     { 0 }, 0 },
};
const wl_interface_t wl_output_interface = {
    "wl_output", 4, output_reqs, 1, output_evs, 4,
};

// wl_seat (version 7) / wl_pointer (version 7)
static const wl_sig_t seat_reqs[] = {
    { "get_pointer", { WL_ARG_NEW_ID }, 1 },
    { "get_keyboard", { WL_ARG_NEW_ID }, 1 },
    { "get_touch",   { WL_ARG_NEW_ID }, 1 },
    { "release",     { 0 }, 0 },
};
static const wl_sig_t seat_evs[] = {
    { "capabilities", { WL_ARG_UINT }, 1 },
    { "name",         { WL_ARG_STRING }, 1 },
};
const wl_interface_t wl_seat_interface = {
    "wl_seat", 7, seat_reqs, 4, seat_evs, 2,
};
static const wl_sig_t pointer_reqs[] = {
    { "set_cursor", { WL_ARG_UINT, WL_ARG_OBJECT, WL_ARG_INT, WL_ARG_INT }, 4 },
    { "release",    { 0 }, 0 },
};
static const wl_sig_t pointer_evs[] = {
    { "enter",  { WL_ARG_UINT, WL_ARG_OBJECT, WL_ARG_FIXED, WL_ARG_FIXED }, 4 },
    { "leave",  { WL_ARG_UINT, WL_ARG_OBJECT }, 2 },
    { "motion", { WL_ARG_UINT, WL_ARG_FIXED, WL_ARG_FIXED }, 3 },
    { "button", { WL_ARG_UINT, WL_ARG_UINT, WL_ARG_UINT, WL_ARG_UINT }, 4 },
    { "axis",   { WL_ARG_UINT, WL_ARG_UINT, WL_ARG_FIXED }, 3 },
    { "frame",  { 0 }, 0 },
};
const wl_interface_t wl_pointer_interface = {
    "wl_pointer", 7, pointer_reqs, 2, pointer_evs, 6,
};

// ---------------------------------------------------------------------------
// Server-side state machine
// ---------------------------------------------------------------------------

#define WL_CS_MAX_SURFACES  32
#define WL_CS_MAX_REGIONS   32
#define WL_CS_MAX_BUFFERS   32
#define WL_CS_MAX_DAMAGE    16
#define WL_CS_MAX_CALLBACKS 16

typedef struct { int32_t x, y, w, h; } cs_rect_t;

typedef struct {
    uint32_t id;
    struct wl_cs_server *server;
    // pending state (set by attach/damage/frame/transform/scale, applied on
    // commit).
    uint32_t p_buffer; int32_t p_dx, p_dy;
    uint32_t p_damage_n; cs_rect_t p_damage[WL_CS_MAX_DAMAGE];
    int32_t p_transform, p_scale;
    uint32_t p_cb_n; uint32_t p_cbs[WL_CS_MAX_CALLBACKS];
    // live state (committed).
    uint32_t l_buffer; int32_t l_dx, l_dy;
    uint32_t l_damage_n; cs_rect_t l_damage[WL_CS_MAX_DAMAGE];
    int32_t l_transform, l_scale;
    uint32_t output_id;   // 0 = not on an output
    int dirty;            // a commit attached a buffer since the last read
    int mapped;           // has ever committed a buffer
} cs_surface_t;

struct wl_cs_server {
    wl_registry_t *reg;
    wl_cs_event_fn event_fn;
    void *event_opaque;
    cs_surface_t surfaces[WL_CS_MAX_SURFACES];
    uint32_t nsurf;
    uint32_t regions[WL_CS_MAX_REGIONS];
    uint32_t nreg;
    uint32_t buffers[WL_CS_MAX_BUFFERS];
    uint32_t nbuf;
    uint32_t frame_serial;
};

static cs_surface_t *find_surface(wl_cs_server_t *s, uint32_t id) {
    for (uint32_t i = 0; i < s->nsurf; i++)
        if (s->surfaces[i].id == id) return &s->surfaces[i];
    return 0;
}

// Emit an event to the client through the event sink.
static void emit(wl_cs_server_t *s, const wl_message_t *msg) {
    if (s->event_fn) s->event_fn(s->event_opaque, msg);
}

static int cs_commit(cs_surface_t *su) {
    wl_cs_server_t *s = su->server;
    su->l_buffer = su->p_buffer;
    su->l_dx = su->p_dx; su->l_dy = su->p_dy;
    su->l_transform = su->p_transform; su->l_scale = su->p_scale;
    su->l_damage_n = su->p_damage_n;
    memcpy(su->l_damage, su->p_damage, su->p_damage_n * sizeof(cs_rect_t));
    su->p_damage_n = 0;
    if (su->l_buffer) {
        su->dirty = 1;
        if (!su->mapped) {
            su->mapped = 1;
            su->output_id = WL_CS_OUTPUT_ID;
            wl_message_t ev; memset(&ev, 0, sizeof(ev));
            ev.object_id = su->id;
            ev.opcode = WL_SURFACE_ENTER;
            ev.count = 1;
            ev.args[0].type = WL_ARG_OBJECT; ev.args[0].u = WL_CS_OUTPUT_ID;
            emit(s, &ev);
        }
    }
    for (uint32_t i = 0; i < su->p_cb_n; i++) {
        wl_message_t ev; memset(&ev, 0, sizeof(ev));
        ev.object_id = su->p_cbs[i];
        ev.opcode = WL_CALLBACK_DONE;
        ev.count = 1;
        ev.args[0].type = WL_ARG_UINT; ev.args[0].u = s->frame_serial;
        emit(s, &ev);
        wl_object_destroy(s->reg, su->p_cbs[i]);
    }
    su->p_cb_n = 0;
    s->frame_serial++;
    return 1;
}

static int cs_surface_handler(void *opaque, const wl_message_t *msg) {
    cs_surface_t *su = (cs_surface_t *)opaque;
    switch (msg->opcode) {
    case WL_SURFACE_ATTACH:
        if (msg->count < 3) return 0;
        su->p_buffer = msg->args[0].u;
        su->p_dx = msg->args[1].i; su->p_dy = msg->args[2].i;
        return 1;
    case WL_SURFACE_DAMAGE:
        if (msg->count < 4) return 0;
        if (su->p_damage_n < WL_CS_MAX_DAMAGE) {
            su->p_damage[su->p_damage_n].x = msg->args[0].i;
            su->p_damage[su->p_damage_n].y = msg->args[1].i;
            su->p_damage[su->p_damage_n].w = msg->args[2].i;
            su->p_damage[su->p_damage_n].h = msg->args[3].i;
            su->p_damage_n++;
        }
        return 1;
    case WL_SURFACE_FRAME: {
        if (msg->count < 1) return 0;
        uint32_t cb = msg->args[0].u;
        if (su->p_cb_n < WL_CS_MAX_CALLBACKS) {
            su->p_cbs[su->p_cb_n++] = cb;
            wl_object_create(su->server->reg, cb, &wl_callback_interface, 0, 0);
        }
        return 1;
    }
    case WL_SURFACE_COMMIT:
        return cs_commit(su);
    case WL_SURFACE_SET_TRANSFORM:
        if (msg->count < 1) return 0;
        su->p_transform = msg->args[0].i;
        return 1;
    case WL_SURFACE_SET_SCALE:
        if (msg->count < 1) return 0;
        su->p_scale = msg->args[0].i;
        return 1;
    case WL_SURFACE_SET_OPAQUE_REGION:
    case WL_SURFACE_SET_INPUT_REGION:
        // A region reference; accepted (the model does not clip yet).
        return 1;
    case WL_SURFACE_DESTROY: {
        wl_cs_server_t *s = su->server;
        for (uint32_t i = 0; i < s->nsurf; i++) {
            if (&s->surfaces[i] == su) {
                s->surfaces[i] = s->surfaces[s->nsurf - 1];
                s->nsurf--;
                break;
            }
        }
        wl_object_destroy(s->reg, su->id);
        return 1;
    }
    default:
        return 0;
    }
}

static int cs_compositor_handler(void *opaque, const wl_message_t *msg) {
    wl_cs_server_t *s = (wl_cs_server_t *)opaque;
    if (msg->count < 1) return 0;
    uint32_t id = msg->args[0].u;
    switch (msg->opcode) {
    case WL_COMPOSITOR_CREATE_SURFACE: {
        if (s->nsurf >= WL_CS_MAX_SURFACES) return 0;
        cs_surface_t *su = &s->surfaces[s->nsurf++];
        memset(su, 0, sizeof(*su));
        su->id = id; su->server = s; su->p_scale = 1; su->l_scale = 1;
        return wl_object_create(s->reg, id, &wl_surface_interface,
                                cs_surface_handler, su);
    }
    case WL_COMPOSITOR_CREATE_REGION: {
        if (s->nreg >= WL_CS_MAX_REGIONS) return 0;
        s->regions[s->nreg++] = id;
        return wl_object_create(s->reg, id, &wl_region_interface, 0, 0);
    }
    default:
        return 0;
    }
}

wl_cs_server_t *wl_cs_create(wl_cs_event_fn event_fn, void *event_opaque) {
    wl_cs_server_t *s = (wl_cs_server_t *)cs_alloc(sizeof(*s));
    if (!s) return 0;
    memset(s, 0, sizeof(*s));
    s->event_fn = event_fn; s->event_opaque = event_opaque;
    s->reg = wl_registry_create();
    if (!s->reg) { cs_free(s); return 0; }
    // The compositor global (opaque = the server, so requests reach it).
    wl_object_create(s->reg, WL_CS_COMPOSITOR_ID, &wl_compositor_interface,
                     cs_compositor_handler, s);
    // Output + seat globals (no handler needed for the model).
    wl_object_create(s->reg, WL_CS_OUTPUT_ID, &wl_output_interface, 0, 0);
    wl_object_create(s->reg, WL_CS_SEAT_ID, &wl_seat_interface, 0, 0);
    return s;
}

void wl_cs_destroy(wl_cs_server_t *s) {
    if (!s) return;
    wl_registry_destroy(s->reg);
    cs_free(s);
}

wl_registry_t *wl_cs_registry(wl_cs_server_t *s) { return s ? s->reg : 0; }

int wl_cs_dispatch(wl_cs_server_t *s, const uint8_t *buf, uint32_t len) {
    if (!s) return 0;
    // A client sends requests (is_event = 0).
    return wl_dispatch_buf(s->reg, buf, len, 0);
}

int    wl_cs_surface_count(wl_cs_server_t *s) { return s ? (int)s->nsurf : 0; }
uint32_t wl_cs_surface_at(wl_cs_server_t *s, int i) {
    return (s && i >= 0 && i < (int)s->nsurf) ? s->surfaces[i].id : 0;
}
uint32_t wl_cs_surface_buffer(wl_cs_server_t *s, uint32_t id) {
    cs_surface_t *su = s ? find_surface(s, id) : 0;
    return su ? su->l_buffer : 0;
}
int wl_cs_surface_is_dirty(wl_cs_server_t *s, uint32_t id) {
    cs_surface_t *su = s ? find_surface(s, id) : 0;
    return su ? su->dirty : 0;
}
void wl_cs_surface_clear_dirty(wl_cs_server_t *s, uint32_t id) {
    cs_surface_t *su = s ? find_surface(s, id) : 0;
    if (su) su->dirty = 0;
}
int wl_cs_surface_damage_count(wl_cs_server_t *s, uint32_t id) {
    cs_surface_t *su = s ? find_surface(s, id) : 0;
    return su ? (int)su->l_damage_n : 0;
}
int wl_cs_surface_damage_at(wl_cs_server_t *s, uint32_t id, int i,
                            int32_t *x, int32_t *y, int32_t *w, int32_t *h) {
    cs_surface_t *su = s ? find_surface(s, id) : 0;
    if (!su || i < 0 || i >= (int)su->l_damage_n) return 0;
    const cs_rect_t *r = &su->l_damage[i];
    if (x) *x = r->x;
    if (y) *y = r->y;
    if (w) *w = r->w;
    if (h) *h = r->h;
    return 1;
}
int32_t wl_cs_surface_transform(wl_cs_server_t *s, uint32_t id) {
    cs_surface_t *su = s ? find_surface(s, id) : 0;
    return su ? su->l_transform : 0;
}
int32_t wl_cs_surface_scale(wl_cs_server_t *s, uint32_t id) {
    cs_surface_t *su = s ? find_surface(s, id) : 0;
    return su ? su->l_scale : 0;
}
uint32_t wl_cs_surface_output(wl_cs_server_t *s, uint32_t id) {
    cs_surface_t *su = s ? find_surface(s, id) : 0;
    return su ? su->output_id : 0;
}
uint32_t wl_cs_frame_serial(wl_cs_server_t *s) { return s ? s->frame_serial : 0; }
