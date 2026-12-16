// tests/wl_compositor_test.c
//
// Host test for the compositor interface set + server-side surface state
// machine (src/wl_compositor.c). Drives the client surface lifecycle through
// the wire protocol: create_surface -> attach -> damage -> frame -> commit,
// then verifies the server's committed state (buffer, damage, transform,
// scale, dirty, output) and the events it emits (wl_surface.enter,
// wl_callback.done). Also regions, destroy, and malformed-input rejection.
//
// Built by `make wl-compositor-test` (WL_COMPOSITOR_HOST_TEST + WL_HOST_TEST).

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "wl.h"
#include "wl_compositor.h"

static int g_failures;
static void check(int cond, const char *msg) {
    if (!cond) { fprintf(stderr, "FAIL: %s\n", msg); g_failures++; }
    else { printf("PASS: %s\n", msg); }
}

// An event sink that records the events the server emits.
#define MAX_EVENTS 32
typedef struct {
    int count;
    wl_message_t events[MAX_EVENTS];
} event_sink_t;
static void sink_fn(void *opaque, const wl_message_t *msg) {
    event_sink_t *k = (event_sink_t *)opaque;
    if (k->count < MAX_EVENTS) k->events[k->count++] = *msg;
}

// Send a request to the server (encode + dispatch).
static int send(wl_cs_server_t *s, wl_message_t *m) {
    uint8_t buf[512];
    uint32_t n = wl_encode(m, buf, sizeof(buf));
    return n != 0 && wl_cs_dispatch(s, buf, n);
}

static void test_create_surface(void) {
    event_sink_t k; memset(&k, 0, sizeof(k));
    wl_cs_server_t *s = wl_cs_create(sink_fn, &k);
    check(s != 0, "server create");
    check(wl_cs_surface_count(s) == 0, "no surfaces yet");
    wl_message_t m; memset(&m, 0, sizeof(m));
    m.object_id = WL_CS_COMPOSITOR_ID; m.opcode = WL_COMPOSITOR_CREATE_SURFACE;
    m.count = 1; m.args[0].type = WL_ARG_NEW_ID; m.args[0].u = 10;
    check(send(s, &m) == 1, "create_surface request");
    check(wl_cs_surface_count(s) == 1, "one surface");
    check(wl_cs_surface_at(s, 0) == 10, "surface id 10");
    check(wl_cs_surface_buffer(s, 10) == 0, "no buffer yet");
    check(wl_cs_surface_is_dirty(s, 10) == 0, "not dirty yet");
    check(wl_cs_surface_damage_count(s, 10) == 0, "no damage yet");
    check(wl_cs_surface_scale(s, 10) == 1, "default scale 1");
    check(wl_object_interface(wl_cs_registry(s), 10) == &wl_surface_interface,
          "surface object bound to wl_surface");
    wl_cs_destroy(s);
    check(1, "server destroy");
}

static void test_attach_damage_commit(void) {
    event_sink_t k; memset(&k, 0, sizeof(k));
    wl_cs_server_t *s = wl_cs_create(sink_fn, &k);
    wl_message_t m; memset(&m, 0, sizeof(m));
    m.object_id = WL_CS_COMPOSITOR_ID; m.opcode = WL_COMPOSITOR_CREATE_SURFACE;
    m.count = 1; m.args[0].type = WL_ARG_NEW_ID; m.args[0].u = 10;
    send(s, &m);
    // attach(buffer=20, x=3, y=5)
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_ATTACH; m.count = 3;
    m.args[0].type = WL_ARG_OBJECT; m.args[0].u = 20;
    m.args[1].type = WL_ARG_INT; m.args[1].i = 3;
    m.args[2].type = WL_ARG_INT; m.args[2].i = 5;
    check(send(s, &m) == 1, "attach request");
    // damage(10,10,100,50)
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_DAMAGE; m.count = 4;
    m.args[0].type = WL_ARG_INT; m.args[0].i = 10;
    m.args[1].type = WL_ARG_INT; m.args[1].i = 10;
    m.args[2].type = WL_ARG_INT; m.args[2].i = 100;
    m.args[3].type = WL_ARG_INT; m.args[3].i = 50;
    check(send(s, &m) == 1, "damage request");
    // frame(callback=30)
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_FRAME; m.count = 1;
    m.args[0].type = WL_ARG_NEW_ID; m.args[0].u = 30;
    check(send(s, &m) == 1, "frame request");
    // Before commit: pending, not live.
    check(wl_cs_surface_buffer(s, 10) == 0, "buffer not committed yet");
    // commit
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_COMMIT; m.count = 0;
    check(send(s, &m) == 1, "commit request");
    // Committed state.
    check(wl_cs_surface_buffer(s, 10) == 20, "committed buffer");
    check(wl_cs_surface_is_dirty(s, 10) == 1, "surface dirty after commit");
    check(wl_cs_surface_damage_count(s, 10) == 1, "one damage rect");
    int32_t x, y, w, h;
    check(wl_cs_surface_damage_at(s, 10, 0, &x, &y, &w, &h) == 1 &&
          x == 10 && y == 10 && w == 100 && h == 50, "damage rect values");
    check(wl_cs_surface_output(s, 10) == WL_CS_OUTPUT_ID, "surface on output");
    check(wl_cs_frame_serial(s) == 1, "frame serial advanced");
    // Events: enter (surface 10, output 2) then done (callback 30, uint 0).
    check(k.count == 2, "two events emitted");
    check(k.count >= 1 && k.events[0].object_id == 10 &&
          k.events[0].opcode == WL_SURFACE_ENTER &&
          k.events[0].args[0].u == WL_CS_OUTPUT_ID, "enter event");
    check(k.count >= 2 && k.events[1].object_id == 30 &&
          k.events[1].opcode == WL_CALLBACK_DONE &&
          k.events[1].args[0].u == 0, "done event (serial 0)");
    // The callback object is destroyed after done.
    check(wl_object_interface(wl_cs_registry(s), 30) == 0,
          "callback object removed after done");
    // Clear dirty, second commit with a new buffer and frame.
    wl_cs_surface_clear_dirty(s, 10);
    check(wl_cs_surface_is_dirty(s, 10) == 0, "dirty cleared");
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_ATTACH; m.count = 3;
    m.args[0].type = WL_ARG_OBJECT; m.args[0].u = 21;
    m.args[1].type = WL_ARG_INT; m.args[1].i = 0;
    m.args[2].type = WL_ARG_INT; m.args[2].i = 0;
    send(s, &m);
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_FRAME; m.count = 1;
    m.args[0].type = WL_ARG_NEW_ID; m.args[0].u = 31;
    send(s, &m);
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_COMMIT; m.count = 0;
    send(s, &m);
    check(wl_cs_surface_buffer(s, 10) == 21, "second commit buffer");
    check(k.count == 3, "one more event (no second enter, one done)");
    check(k.count >= 3 && k.events[2].object_id == 31 &&
          k.events[2].opcode == WL_CALLBACK_DONE && k.events[2].args[0].u == 1,
          "second done (serial 1)");
    wl_cs_destroy(s);
}

static void test_empty_attach_not_mapped(void) {
    event_sink_t k; memset(&k, 0, sizeof(k));
    wl_cs_server_t *s = wl_cs_create(sink_fn, &k);
    wl_message_t m; memset(&m, 0, sizeof(m));
    m.object_id = WL_CS_COMPOSITOR_ID; m.opcode = WL_COMPOSITOR_CREATE_SURFACE;
    m.count = 1; m.args[0].type = WL_ARG_NEW_ID; m.args[0].u = 10;
    send(s, &m);
    // attach(NULL) + commit: no buffer, not dirty, not mapped, no enter.
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_ATTACH; m.count = 3;
    m.args[0].type = WL_ARG_OBJECT; m.args[0].u = 0;
    m.args[1].type = WL_ARG_INT; m.args[1].i = 0;
    m.args[2].type = WL_ARG_INT; m.args[2].i = 0;
    send(s, &m);
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_COMMIT; m.count = 0;
    send(s, &m);
    check(wl_cs_surface_buffer(s, 10) == 0, "no buffer committed");
    check(wl_cs_surface_is_dirty(s, 10) == 0, "not dirty with no buffer");
    check(wl_cs_surface_output(s, 10) == 0, "not on an output");
    check(k.count == 0, "no events for an unmapped surface");
    wl_cs_destroy(s);
}

static void test_transform_scale(void) {
    event_sink_t k; memset(&k, 0, sizeof(k));
    wl_cs_server_t *s = wl_cs_create(sink_fn, &k);
    wl_message_t m; memset(&m, 0, sizeof(m));
    m.object_id = WL_CS_COMPOSITOR_ID; m.opcode = WL_COMPOSITOR_CREATE_SURFACE;
    m.count = 1; m.args[0].type = WL_ARG_NEW_ID; m.args[0].u = 10;
    send(s, &m);
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_SET_TRANSFORM; m.count = 1;
    m.args[0].type = WL_ARG_INT; m.args[0].i = 90;   // rotate 90
    send(s, &m);
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_SET_SCALE; m.count = 1;
    m.args[0].type = WL_ARG_INT; m.args[0].i = 2;
    send(s, &m);
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_COMMIT; m.count = 0;
    send(s, &m);
    check(wl_cs_surface_transform(s, 10) == 90, "transform committed");
    check(wl_cs_surface_scale(s, 10) == 2, "scale committed");
    wl_cs_destroy(s);
}

static void test_region(void) {
    event_sink_t k; memset(&k, 0, sizeof(k));
    wl_cs_server_t *s = wl_cs_create(sink_fn, &k);
    wl_message_t m; memset(&m, 0, sizeof(m));
    m.object_id = WL_CS_COMPOSITOR_ID; m.opcode = WL_COMPOSITOR_CREATE_REGION;
    m.count = 1; m.args[0].type = WL_ARG_NEW_ID; m.args[0].u = 40;
    check(send(s, &m) == 1, "create_region request");
    check(wl_object_interface(wl_cs_registry(s), 40) == &wl_region_interface,
          "region object bound to wl_region");
    wl_cs_destroy(s);
}

static void test_destroy_surface(void) {
    event_sink_t k; memset(&k, 0, sizeof(k));
    wl_cs_server_t *s = wl_cs_create(sink_fn, &k);
    wl_message_t m; memset(&m, 0, sizeof(m));
    m.object_id = WL_CS_COMPOSITOR_ID; m.opcode = WL_COMPOSITOR_CREATE_SURFACE;
    m.count = 1; m.args[0].type = WL_ARG_NEW_ID; m.args[0].u = 10;
    send(s, &m);
    check(wl_cs_surface_count(s) == 1, "surface created");
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_DESTROY; m.count = 0;
    check(send(s, &m) == 1, "destroy surface request");
    check(wl_cs_surface_count(s) == 0, "surface destroyed");
    check(wl_object_interface(wl_cs_registry(s), 10) == 0, "object removed");
    wl_cs_destroy(s);
}

static void test_bad_args(void) {
    event_sink_t k; memset(&k, 0, sizeof(k));
    wl_cs_server_t *s = wl_cs_create(sink_fn, &k);
    // A message to an unknown object.
    wl_message_t m; memset(&m, 0, sizeof(m));
    m.object_id = 999; m.opcode = WL_SURFACE_ATTACH; m.count = 3;
    m.args[0].type = WL_ARG_OBJECT; m.args[0].u = 1;
    m.args[1].type = WL_ARG_INT; m.args[1].i = 0;
    m.args[2].type = WL_ARG_INT; m.args[2].i = 0;
    check(send(s, &m) == 0, "unknown object dispatch fails");
    // Null server.
    check(wl_cs_dispatch(0, (const uint8_t *)"", 8) == 0, "null server");
    // Truncated buffer.
    check(wl_cs_dispatch(s, (const uint8_t *)"\x00\x00\x00\x00\x00\x00", 6) == 0,
          "truncated buffer rejected");
    // A surface request with too few args (attach with 2 args).
    memset(&m, 0, sizeof(m));
    m.object_id = WL_CS_COMPOSITOR_ID; m.opcode = WL_COMPOSITOR_CREATE_SURFACE;
    m.count = 1; m.args[0].type = WL_ARG_NEW_ID; m.args[0].u = 10;
    send(s, &m);
    memset(&m, 0, sizeof(m));
    m.object_id = 10; m.opcode = WL_SURFACE_ATTACH; m.count = 2;
    m.args[0].type = WL_ARG_OBJECT; m.args[0].u = 1;
    m.args[1].type = WL_ARG_INT; m.args[1].i = 0;
    check(send(s, &m) == 0, "attach with too few args rejected");
    wl_cs_destroy(s);
}

int main(void) {
    test_create_surface();
    test_attach_damage_commit();
    test_empty_attach_not_mapped();
    test_transform_scale();
    test_region();
    test_destroy_surface();
    test_bad_args();
    if (g_failures) {
        fprintf(stderr, "WL_COMPOSITOR_TEST: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("all wl compositor tests passed\n");
    return 0;
}
