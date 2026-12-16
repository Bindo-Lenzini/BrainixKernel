// tests/wl_test.c
//
// Host test for the Wayland-style compositor wire protocol (src/wl.c).
// Verifies the object registry (create/lookup/destroy, duplicate id), message
// encode/decode round-trips for every arg type (incl. string/array payloads),
// header-only decode, and dispatch (decoded message + raw buffer, requests and
// events). Bad-arg and malformed-buffer cases are rejected.
//
// Built by `make wl-test` (WL_HOST_TEST).

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "wl.h"

static int g_failures;
static void check(int cond, const char *msg) {
    if (!cond) { fprintf(stderr, "FAIL: %s\n", msg); g_failures++; }
    else { printf("PASS: %s\n", msg); }
}

// A minimal compositor interface for the tests.
static const wl_sig_t test_requests[] = {
    { "set_title", { WL_ARG_STRING, WL_ARG_UINT }, 2 },   // opcode 0
    { "set_geom",  { WL_ARG_INT, WL_ARG_FIXED }, 2 },     // opcode 1
};
static const wl_sig_t test_events[] = {
    { "configure", { WL_ARG_UINT, WL_ARG_INT, WL_ARG_FIXED,
                     WL_ARG_OBJECT, WL_ARG_ARRAY, WL_ARG_FD }, 6 },  // opcode 0
};
static const wl_interface_t test_iface = {
    "wl_test", 1, test_requests, 2, test_events, 1,
};

// A handler that records the messages it receives.
typedef struct { int calls; wl_message_t last; } handler_state_t;
static int test_handler(void *opaque, const wl_message_t *msg) {
    handler_state_t *st = (handler_state_t *)opaque;
    st->calls++;
    st->last = *msg;
    return 1;
}

static void test_registry(void) {
    wl_registry_t *r = wl_registry_create();
    check(r != 0, "registry create");
    handler_state_t st; memset(&st, 0, sizeof(st));
    check(wl_object_create(r, 1, &test_iface, test_handler, &st) == 1,
          "object create");
    // Duplicate id rejected.
    check(wl_object_create(r, 1, &test_iface, test_handler, &st) == 0,
          "duplicate id rejected");
    check(wl_object_create(r, 0, &test_iface, test_handler, &st) == 0,
          "id 0 rejected");
    // Lookup.
    wl_handler_t h; void *op;
    check(wl_object_lookup(r, 1, &h, &op) == 1, "lookup exists");
    check(h == test_handler && op == &st, "lookup returns handler+opaque");
    check(wl_object_interface(r, 1) == &test_iface, "object interface");
    check(wl_object_lookup(r, 99, &h, &op) == 0, "lookup missing");
    check(wl_object_interface(r, 99) == 0, "missing interface");
    // Grow beyond the initial capacity.
    for (uint32_t id = 2; id <= 40; id++)
        check(wl_object_create(r, id, &test_iface, test_handler, &st) == 1,
              "create grows");
    check(wl_object_lookup(r, 40, &h, &op) == 1, "grown object exists");
    // Destroy (swap-with-last).
    wl_object_destroy(r, 1);
    check(wl_object_lookup(r, 1, &h, &op) == 0, "destroyed object gone");
    wl_object_destroy(r, 40);
    check(wl_object_lookup(r, 40, &h, &op) == 0, "destroyed last gone");
    wl_registry_destroy(r);
    check(1, "registry destroy");
}

static void test_roundtrip_scalars(void) {
    uint8_t buf[256];
    // request opcode 1: set_geom(int i, fixed f)
    wl_message_t m;
    memset(&m, 0, sizeof(m));
    m.object_id = 7; m.opcode = 1; m.count = 2;
    m.args[0].type = WL_ARG_INT;  m.args[0].i = -1234;
    m.args[1].type = WL_ARG_FIXED; m.args[1].i = 384;   // 1.5 in 24.8
    uint32_t n = wl_encode(&m, buf, sizeof(buf));
    check(n == 16, "scalar msg size 16");
    wl_message_t d;
    uint32_t got = wl_decode(buf, n, &d, &test_requests[1]);
    check(got == 16, "scalar decode consumes 16");
    check(d.object_id == 7 && d.opcode == 1, "scalar header round-trip");
    check(d.count == 2, "scalar arg count");
    check(d.args[0].type == WL_ARG_INT && d.args[0].i == -1234, "int round-trip");
    check(d.args[1].type == WL_ARG_FIXED && d.args[1].i == 384, "fixed round-trip");
}

static void test_roundtrip_string(void) {
    uint8_t buf[256];
    wl_message_t m;
    memset(&m, 0, sizeof(m));
    m.object_id = 7; m.opcode = 0; m.count = 2;
    m.args[0].type = WL_ARG_STRING; m.args[0].str = "hello wl"; m.args[0].len = 9;
    m.args[1].type = WL_ARG_UINT;   m.args[1].u = 0xDEADBEEF;
    uint32_t n = wl_encode(&m, buf, sizeof(buf));
    check(n == 8 + 4 + (9 + 1) + 4, "string msg size");
    wl_message_t d;
    uint32_t got = wl_decode(buf, n, &d, &test_requests[0]);
    check(got == n, "string decode consumes all");
    check(d.count == 2, "string arg count");
    check(d.args[0].type == WL_ARG_STRING && d.args[0].len == 9 &&
          memcmp(d.args[0].str, "hello wl", 9) == 0, "string payload");
    check(d.args[0].str[9] == 0, "string NUL terminated");
    check(d.args[1].type == WL_ARG_UINT && d.args[1].u == 0xDEADBEEF,
          "uint after string");
}

static void test_roundtrip_null_string(void) {
    uint8_t buf[256];
    wl_message_t m;
    memset(&m, 0, sizeof(m));
    m.object_id = 7; m.opcode = 0; m.count = 2;
    m.args[0].type = WL_ARG_STRING; m.args[0].str = 0; m.args[0].len = 0;
    m.args[1].type = WL_ARG_UINT;   m.args[1].u = 5;
    uint32_t n = wl_encode(&m, buf, sizeof(buf));
    check(n == 16, "null string msg size");
    wl_message_t d;
    uint32_t got = wl_decode(buf, n, &d, &test_requests[0]);
    check(got == 16, "null string decode");
    check(d.args[0].type == WL_ARG_STRING && d.args[0].str == 0 &&
          d.args[0].len == 0, "null string decoded");
}

static void test_roundtrip_event(void) {
    uint8_t buf[256];
    static const uint8_t data[6] = { 1, 2, 3, 4, 5, 6 };
    wl_message_t m;
    memset(&m, 0, sizeof(m));
    m.object_id = 9; m.opcode = 0; m.count = 6;
    m.args[0].type = WL_ARG_UINT;   m.args[0].u = 42;
    m.args[1].type = WL_ARG_INT;    m.args[1].i = -77;
    m.args[2].type = WL_ARG_FIXED;  m.args[2].i = 0x180;
    m.args[3].type = WL_ARG_OBJECT; m.args[3].u = 3;
    m.args[4].type = WL_ARG_ARRAY;  m.args[4].arr = data; m.args[4].len = 6;
    m.args[5].type = WL_ARG_FD;     m.args[5].u = 11;
    uint32_t n = wl_encode(&m, buf, sizeof(buf));
    check(n == 8 + 5 * 4 + 4 + 6, "event msg size");
    wl_message_t d;
    uint32_t got = wl_decode(buf, n, &d, &test_events[0]);
    check(got == n, "event decode consumes all");
    check(d.count == 6, "event arg count");
    check(d.args[0].u == 42 && d.args[1].i == -77 && d.args[2].i == 0x180 &&
          d.args[3].u == 3 && d.args[5].u == 11, "event scalars");
    check(d.args[4].type == WL_ARG_ARRAY && d.args[4].len == 6 &&
          memcmp(d.args[4].arr, data, 6) == 0, "array payload");
}

static void test_header_only_decode(void) {
    uint8_t buf[256];
    wl_message_t m;
    memset(&m, 0, sizeof(m));
    m.object_id = 4; m.opcode = 1; m.count = 1;
    m.args[0].type = WL_ARG_INT; m.args[0].i = 99;
    uint32_t n = wl_encode(&m, buf, sizeof(buf));
    wl_message_t hdr;
    uint32_t got = wl_decode(buf, n, &hdr, 0);
    check(got == n, "header-only decode consumes all");
    check(hdr.object_id == 4 && hdr.opcode == 1 && hdr.count == 0,
          "header-only fields");
}

static void test_dispatch_decoded(void) {
    wl_registry_t *r = wl_registry_create();
    handler_state_t st; memset(&st, 0, sizeof(st));
    wl_object_create(r, 1, &test_iface, test_handler, &st);
    wl_message_t m;
    memset(&m, 0, sizeof(m));
    m.object_id = 1; m.opcode = 0; m.count = 2;
    m.args[0].type = WL_ARG_STRING; m.args[0].str = "win"; m.args[0].len = 3;
    m.args[1].type = WL_ARG_UINT;   m.args[1].u = 8;
    check(wl_dispatch(r, &m) == 1, "dispatch decoded");
    check(st.calls == 1, "handler called once");
    check(st.last.object_id == 1 && st.last.count == 2, "handler saw message");
    // Unknown object.
    m.object_id = 999;
    check(wl_dispatch(r, &m) == 0, "dispatch unknown object fails");
    wl_registry_destroy(r);
}

static void test_dispatch_buf(void) {
    wl_registry_t *r = wl_registry_create();
    handler_state_t st; memset(&st, 0, sizeof(st));
    wl_object_create(r, 1, &test_iface, test_handler, &st);
    uint8_t buf[256];
    // A request (set_title).
    wl_message_t m;
    memset(&m, 0, sizeof(m));
    m.object_id = 1; m.opcode = 0; m.count = 2;
    m.args[0].type = WL_ARG_STRING; m.args[0].str = "alpha"; m.args[0].len = 5;
    m.args[1].type = WL_ARG_UINT;   m.args[1].u = 7;
    uint32_t n = wl_encode(&m, buf, sizeof(buf));
    check(wl_dispatch_buf(r, buf, n, 0) == 1, "dispatch_buf request");
    check(st.calls == 1, "request handler called");
    check(st.last.count == 2 && st.last.args[0].len == 5 &&
          memcmp(st.last.args[0].str, "alpha", 5) == 0, "request args decoded");
    // An event (configure).
    static const uint8_t data[3] = { 9, 8, 7 };
    wl_message_t e;
    memset(&e, 0, sizeof(e));
    e.object_id = 1; e.opcode = 0; e.count = 6;
    e.args[0].type = WL_ARG_UINT;   e.args[0].u = 1;
    e.args[1].type = WL_ARG_INT;    e.args[1].i = -5;
    e.args[2].type = WL_ARG_FIXED;  e.args[2].i = 0x100;
    e.args[3].type = WL_ARG_OBJECT; e.args[3].u = 2;
    e.args[4].type = WL_ARG_ARRAY;  e.args[4].arr = data; e.args[4].len = 3;
    e.args[5].type = WL_ARG_FD;     e.args[5].u = 12;
    uint32_t ne = wl_encode(&e, buf, sizeof(buf));
    check(wl_dispatch_buf(r, buf, ne, 1) == 1, "dispatch_buf event");
    check(st.calls == 2, "event handler called");
    check(st.last.count == 6 && st.last.args[4].len == 3 &&
          memcmp(st.last.args[4].arr, data, 3) == 0, "event args decoded");
    wl_registry_destroy(r);
}

static void test_bad_args(void) {
    uint8_t buf[256];
    wl_message_t m;
    memset(&m, 0, sizeof(m));
    m.object_id = 1; m.opcode = 0; m.count = 1;
    m.args[0].type = WL_ARG_INT; m.args[0].i = 1;
    uint32_t n = wl_encode(&m, buf, sizeof(buf));
    // Truncated buffer.
    wl_message_t d;
    check(wl_decode(buf, n - 1, &d, &test_requests[0]) == 0,
          "truncated buffer rejected");
    check(wl_decode(buf, 4, &d, &test_requests[0]) == 0,
          "short header rejected");
    // Size mismatch: corrupt the size field to exceed len.
    uint8_t bad[256]; memcpy(bad, buf, n);
    bad[4] = 0xFF; bad[5] = 0xFF;
    check(wl_decode(bad, n, &d, &test_requests[0]) == 0, "bad size rejected");
    // Trailing garbage: a valid message followed by junk bytes.
    uint8_t trail[256]; memcpy(trail, buf, n); trail[n] = 0xAA;
    check(wl_decode(trail, n + 1, &d, &test_requests[0]) == 0,
          "trailing bytes rejected");
    // Null msg / buf.
    check(wl_decode(0, n, &d, &test_requests[0]) == 0, "null buf rejected");
    check(wl_decode(buf, n, 0, &test_requests[0]) == 0, "null msg rejected");
    // Encode with an oversized opcode.
    m.opcode = 0x10000;
    check(wl_encode(&m, buf, sizeof(buf)) == 0, "opcode >16-bit rejected");
    m.opcode = 0;
    // Encode with an unknown arg type.
    m.args[0].type = 99;
    check(wl_encode(&m, buf, sizeof(buf)) == 0, "unknown arg type rejected");
    // Encode into a too-small buffer.
    m.args[0].type = WL_ARG_INT; m.args[0].i = 1;
    check(wl_encode(&m, buf, 8) == 0, "small buffer rejected");
    // Dispatch with no registry.
    check(wl_dispatch(0, &m) == 0, "dispatch null registry");
    check(wl_dispatch_buf(0, buf, n, 0) == 0, "dispatch_buf null registry");
}

int main(void) {
    test_registry();
    test_roundtrip_scalars();
    test_roundtrip_string();
    test_roundtrip_null_string();
    test_roundtrip_event();
    test_header_only_decode();
    test_dispatch_decoded();
    test_dispatch_buf();
    test_bad_args();
    if (g_failures) {
        fprintf(stderr, "WL_TEST: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("all wl tests passed\n");
    return 0;
}
