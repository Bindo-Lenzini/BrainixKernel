// BrainixKernel — include/wl.h
//
// A Wayland-style compositor wire protocol (from-scratch, the BKOS-native
// equivalent of the Xwayland/display-server layer). This is the transport and
// object model a compositor and its clients share:
//
//   - Messages: a message is (object_id, opcode, args[]). Each arg is typed
//     (uint/int/fixed/string/object/array/fd). Messages are encoded to and
//     decoded from a byte buffer (the wire format).
//
//   - Interfaces: an interface is a named set of requests (client->server) and
//     events (server->client), each with an argument signature. The registry
//     (wl_display) advertises the global interfaces.
//
//   - Objects: a client and the server share objects by id. Each object is
//     bound to an interface and has a handler (a function that dispatches a
//     request/event). The registry manages object ids and dispatch.
//
// Direction is explicit: a server receives requests (opcode indexes the
// interface's `requests` table); a client receives events (opcode indexes the
// `events` table). The opcode is a 16-bit index, exactly like the Wayland
// wire protocol.
//
// This is the protocol layer a compositor server uses to talk to clients
// (windows/surfaces). The message encode/decode and the object registry are
// pure logic, so they are unit-tested on the host (tests/wl_test.c). The
// transport (an IPC socket in BKOS, a memory buffer in tests) is the caller's
// responsibility.
//
// Pure C11, no kernel deps beyond the allocator.

#ifndef BRAINIX_WL_H
#define BRAINIX_WL_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// Argument types (the wire types of a message argument).
// ---------------------------------------------------------------------------
enum {
    WL_ARG_UINT = 0,    // u32
    WL_ARG_INT  = 1,    // i32
    WL_ARG_FIXED = 2,   // 24.8 fixed-point (i32)
    WL_ARG_STRING = 3,  // length-prefixed (u32 len + bytes + NUL), 0 = NULL
    WL_ARG_OBJECT = 4,  // a wl_object id (u32, 0 = NULL)
    WL_ARG_ARRAY  = 5,  // length-prefixed byte array (u32 len + bytes)
    WL_ARG_FD     = 6,  // a file-descriptor handle (u32)
    WL_ARG_NEW_ID = 7,  // a new object id (u32, the client allocates it)
};

#define WL_ARG_COUNT 8

// ---------------------------------------------------------------------------
// A single argument value. For WL_ARG_STRING/ARRAY, `str`/`arr` point to the
// data (or 0 for NULL); `len` is the length (string excludes the NUL).
// ---------------------------------------------------------------------------
typedef struct {
    uint8_t type;      // WL_ARG_*
    uint32_t u;        // WL_ARG_UINT / OBJECT / FD value
    int32_t  i;        // WL_ARG_INT / FIXED value
    const char *str;   // WL_ARG_STRING (0 = NULL)
    const void *arr;   // WL_ARG_ARRAY (0 = NULL)
    uint32_t len;      // string/array length
} wl_arg_t;

#define WL_MAX_ARGS 8

// ---------------------------------------------------------------------------
// A message: (object_id, opcode, args). The opcode indexes either the
// interface's `requests` or `events` table depending on the direction.
// ---------------------------------------------------------------------------
typedef struct {
    uint32_t object_id;
    uint32_t opcode;      // 16-bit request/event index
    uint32_t count;       // number of decoded args
    wl_arg_t args[WL_MAX_ARGS];
} wl_message_t;

// ---------------------------------------------------------------------------
// A request/event signature (name + argument types).
// ---------------------------------------------------------------------------
typedef struct {
    const char *name;
    uint8_t  arg_types[WL_MAX_ARGS];
    uint8_t  arg_count;
} wl_sig_t;

// An interface: a named set of requests (client->server) and events
// (server->client). `requests[i]` has opcode i; `events[i]` opcode i.
typedef struct {
    const char *name;
    uint32_t version;
    const wl_sig_t *requests;   // request_count entries
    uint32_t request_count;
    const wl_sig_t *events;     // event_count entries
    uint32_t event_count;
} wl_interface_t;

// ---------------------------------------------------------------------------
// A handler: dispatch a request (server side) or event (client side) received
// on an object. `opaque` is the per-object user pointer. Return 0 on error.
// ---------------------------------------------------------------------------
typedef int (*wl_handler_t)(void *opaque, const wl_message_t *msg);

// ---------------------------------------------------------------------------
// Registry / connection state. Owns a set of objects (id -> interface +
// handler + opaque). Used by both the server and a client.
// ---------------------------------------------------------------------------
typedef struct wl_registry wl_registry_t;

wl_registry_t *wl_registry_create(void);
void           wl_registry_destroy(wl_registry_t *r);

// Create an object bound to `iface` (or a plain object with no interface).
// `id` is the object id (>= 1, the caller allocates ids); returns 1 on
// success. `handler` dispatches messages; `opaque` is the per-object user ptr.
int  wl_object_create(wl_registry_t *r, uint32_t id, const wl_interface_t *iface,
                      wl_handler_t handler, void *opaque);
// Destroy an object (removes it from the registry).
void wl_object_destroy(wl_registry_t *r, uint32_t id);
// Look up an object's handler+opaque by id. Returns 0 if not found.
int  wl_object_lookup(wl_registry_t *r, uint32_t id, wl_handler_t *handler,
                      void **opaque);
// The interface bound to an object (0 if none).
const wl_interface_t *wl_object_interface(wl_registry_t *r, uint32_t id);

// ---------------------------------------------------------------------------
// Message encode/decode (the wire format).
// ---------------------------------------------------------------------------

// Encode a message into `buf` (capacity `cap` bytes). Returns the encoded byte
// count, or 0 if the message does not fit (or is invalid).
uint32_t wl_encode(const wl_message_t *msg, uint8_t *buf, uint32_t cap);

// Decode a message from `buf` (length `len` bytes) into `msg`, using `sig` to
// know the argument types. `sig` may be NULL to decode only the header
// (msg->count = 0; the body is validated for size). Returns the number of
// bytes consumed, or 0 on error. `buf` must stay valid while `msg` is used
// (string/array args point into it).
uint32_t wl_decode(const uint8_t *buf, uint32_t len, wl_message_t *msg,
                   const wl_sig_t *sig);

// The encoded size of a message (for buffer sizing).
uint32_t wl_message_size(const wl_message_t *msg);

// ---------------------------------------------------------------------------
// Dispatch. `wl_dispatch` delivers an already-decoded message to the object's
// handler. `wl_dispatch_buf` decodes a raw buffer (using the object's
// interface signature, `is_event` selects the event table over the request
// table) and delivers it. Both return the handler's result (1 on success, 0
// on error or if the object is gone).
// ---------------------------------------------------------------------------
int wl_dispatch(wl_registry_t *r, const wl_message_t *msg);
int wl_dispatch_buf(wl_registry_t *r, const uint8_t *buf, uint32_t len,
                    int is_event);

#ifdef __cplusplus
}
#endif

#endif // BRAINIX_WL_H
