// BrainixKernel — include/wl_compositor.h
//
// The concrete compositor interface set built on the Wayland-style wire
// protocol core (include/wl.h): wl_compositor, wl_surface, wl_region,
// wl_buffer, wl_callback, wl_output, wl_seat, wl_pointer. These are the
// interfaces a compositor server and its clients exchange — the BKOS-native
// equivalent of the Xwayland/display-server layer's window protocol.
//
// The interface *definitions* (request/event tables with argument signatures)
// are pure data and live here. The server-side *surface state machine*
// (attach -> damage -> commit -> frame callback, the compositor's model of a
// client window) is in src/wl_compositor.c and is host-testable.
//
// Pure C11, no kernel deps beyond the allocator.

#ifndef BRAINIX_WL_COMPOSITOR_H
#define BRAINIX_WL_COMPOSITOR_H

#include <stdint.h>
#include "wl.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// wl_compositor (version 4)
// ---------------------------------------------------------------------------
extern const wl_interface_t wl_compositor_interface;   // global
// requests: create_surface(new_id), create_region(new_id)

// ---------------------------------------------------------------------------
// wl_surface (version 4)
// ---------------------------------------------------------------------------
extern const wl_interface_t wl_surface_interface;
// requests: destroy, attach(object buffer,int,int), damage(int,int,int,int),
//           frame(new_id), commit, set_buffer_transform(int),
//           set_buffer_scale(int)
// events:   enter(object output), leave(object output)

// ---------------------------------------------------------------------------
// wl_region (version 1)
// ---------------------------------------------------------------------------
extern const wl_interface_t wl_region_interface;
// requests: destroy, add(int,int,int,int), subtract(int,int,int,int)

// ---------------------------------------------------------------------------
// wl_buffer (version 1)
// ---------------------------------------------------------------------------
extern const wl_interface_t wl_buffer_interface;
// requests: destroy
// events:   release

// ---------------------------------------------------------------------------
// wl_callback (version 1)
// ---------------------------------------------------------------------------
extern const wl_interface_t wl_callback_interface;
// events:   done(uint callback_data)

// ---------------------------------------------------------------------------
// wl_output (version 4)
// ---------------------------------------------------------------------------
extern const wl_interface_t wl_output_interface;   // global
// requests: release
// events:   geometry(int,int,int,int,int,string,string,int),
//           mode(uint,int,int,int), scale(int), done

// ---------------------------------------------------------------------------
// wl_seat (version 7) / wl_pointer (version 7)
// ---------------------------------------------------------------------------
extern const wl_interface_t wl_seat_interface;     // global
// requests: get_pointer(new_id), release
// events:   capabilities(uint), name(string)
extern const wl_interface_t wl_pointer_interface;
// requests: set_cursor(uint,object,int,int), release
// events:   enter(uint,object,fixed,fixed), leave(uint,object),
//           motion(uint,fixed,fixed), button(uint,uint,uint,uint),
//           axis(uint,uint,fixed), frame

// ---------------------------------------------------------------------------
// Opcode helpers (used by tests and the state machine).
// ---------------------------------------------------------------------------
enum {
    WL_COMPOSITOR_CREATE_SURFACE = 0,
    WL_COMPOSITOR_CREATE_REGION  = 1,
};
enum {
    WL_SURFACE_DESTROY = 0,
    WL_SURFACE_ATTACH  = 1,
    WL_SURFACE_DAMAGE  = 2,
    WL_SURFACE_FRAME   = 3,
    WL_SURFACE_SET_OPAQUE_REGION = 4,
    WL_SURFACE_SET_INPUT_REGION  = 5,
    WL_SURFACE_COMMIT  = 6,
    WL_SURFACE_SET_TRANSFORM = 7,
    WL_SURFACE_SET_SCALE     = 8,
};
enum {
    WL_SURFACE_ENTER = 0,
    WL_SURFACE_LEAVE = 1,
};
enum {
    WL_CALLBACK_DONE = 0,
};

// ---------------------------------------------------------------------------
// Server-side state machine (src/wl_compositor.c). A compositor server that
// owns the compositor/output/seat globals and models client surfaces.
// ---------------------------------------------------------------------------
typedef struct wl_cs_server wl_cs_server_t;

// Event sink: the server emits events (wl_surface.enter, wl_callback.done) to
// the client through this callback. `opaque` is the caller's pointer.
typedef void (*wl_cs_event_fn)(void *opaque, const wl_message_t *msg);

// Create the server: registers the compositor (id 1), output (id 2) and seat
// (id 3) globals in a server-side object registry.
wl_cs_server_t *wl_cs_create(wl_cs_event_fn event_fn, void *event_opaque);
void wl_cs_destroy(wl_cs_server_t *s);

// The server-side object registry (for inspection).
wl_registry_t *wl_cs_registry(wl_cs_server_t *s);

// Process one client request buffer. Returns 1 on success, 0 on error.
int wl_cs_dispatch(wl_cs_server_t *s, const uint8_t *buf, uint32_t len);

// Fixed global object ids.
enum {
    WL_CS_COMPOSITOR_ID = 1,
    WL_CS_OUTPUT_ID     = 2,
    WL_CS_SEAT_ID       = 3,
};

// Surface introspection (the committed/live state).
int      wl_cs_surface_count(wl_cs_server_t *s);
uint32_t wl_cs_surface_at(wl_cs_server_t *s, int index);       // surface id
uint32_t wl_cs_surface_buffer(wl_cs_server_t *s, uint32_t id); // live fb id
int      wl_cs_surface_is_dirty(wl_cs_server_t *s, uint32_t id);
void     wl_cs_surface_clear_dirty(wl_cs_server_t *s, uint32_t id);
int      wl_cs_surface_damage_count(wl_cs_server_t *s, uint32_t id);
int      wl_cs_surface_damage_at(wl_cs_server_t *s, uint32_t id, int i,
                                 int32_t *x, int32_t *y, int32_t *w, int32_t *h);
int32_t  wl_cs_surface_transform(wl_cs_server_t *s, uint32_t id);
int32_t  wl_cs_surface_scale(wl_cs_server_t *s, uint32_t id);
uint32_t wl_cs_surface_output(wl_cs_server_t *s, uint32_t id);
uint32_t wl_cs_frame_serial(wl_cs_server_t *s);

#ifdef __cplusplus
}
#endif

#endif // BRAINIX_WL_COMPOSITOR_H
