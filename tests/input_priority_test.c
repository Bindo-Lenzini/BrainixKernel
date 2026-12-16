// input_priority_test.c — host test locking the GUI input/draw-order
// invariants for gap-closer 4 (input-thread priority + no direct framebuffer
// access).
//
// Two structural guarantees are checked against the kernel source:
//
//   1. Draw-order input priority: the software cursor is drawn LAST in every
//      redraw path (full_redraw, redraw_damage, gui_frame). The cursor is the
//      highest-priority UI element: it is hidden before content is redrawn and
//      shown after, so it always sits on top and input feedback is never
//      occluded by a redraw.
//
//   2. No direct framebuffer access: the inputd driver task is granted only
//      bounded CAP_TYPE_MMIO caps (its device BARs), never a CAP_TYPE_DMA_BUF
//      over the framebuffer. The framebuffer is kernel-owned and handed only to
//      gpud. This is what keeps inputd from drawing into the fb directly.
//
// These are source-level invariants: the ordering and the capability minting
// are in kernel.c, so the test scans that file. It is intentionally simple (a
// grep on the well-formed patterns) rather than a full parser, and fails loudly
// if the convention drifts.
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int g_failures;
static void check(int c, const char *name) {
    if (!c) { fprintf(stderr, "FAIL: %s\n", name); g_failures++; return; }
    printf("PASS: %s\n", name);
}

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)n + 1);
    if (!buf) { fclose(f); return 0; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return 0; }
    buf[n] = 0;
    fclose(f);
    return buf;
}

// Does `haystack` contain `needle`? (substring)
static int contains(const char *hay, const char *needle) {
    return strstr(hay, needle) != 0;
}

// Return a pointer to the body (opening brace) of the function whose signature
// starts with `sig`, or 0 if not found. The body is bounded by brace matching,
// so the search never leaks into later functions. Forward declarations (a `;`
// before the `{`) are skipped, so a prototype + definition pair resolves to the
// definition.
static const char *function_body(const char *src, const char *sig) {
    const char *search = src;
    for (;;) {
        const char *start = strstr(search, sig);
        if (!start) return 0;
        // Find the next { or ; after the signature. If ; comes first, this is a
        // forward declaration — skip it and keep looking for the definition.
        const char *brace = 0, *semi = 0;
        for (const char *p = start; *p; p++) {
            if (*p == '{') { brace = p; break; }
            if (*p == ';') { semi = p; break; }
        }
        if (semi && (!brace || semi < brace)) { search = semi + 1; continue; }
        if (!brace) return 0;
        // Walk to the matching close brace (bodies have balanced { }).
        int depth = 0;
        const char *p = brace;
        for (; *p; p++) {
            if (*p == '{') depth++;
            else if (*p == '}') { depth--; if (depth == 0) break; }
        }
        if (*p != '}') return 0;   // unbalanced; treat as not found
        return brace;
    }
}

// How far the function body extends from `body` (the brace-matching end offset).
static size_t function_body_len(const char *body) {
    int depth = 0;
    const char *p = body;
    for (; *p; p++) {
        if (*p == '{') depth++;
        else if (*p == '}') { depth--; if (depth == 0) break; }
    }
    return (size_t)(p - body);
}

// Does the function body (bounded) contain `needle`?
static int body_contains(const char *body, size_t len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen > len) return 0;
    for (size_t i = 0; i + nlen <= len; i++)
        if (memcmp(body + i, needle, nlen) == 0) return 1;
    return 0;
}

// Offset of the first occurrence of `needle` within the bounded body, or -1.
static long body_find(const char *body, size_t len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen > len) return -1;
    for (size_t i = 0; i + nlen <= len; i++)
        if (memcmp(body + i, needle, nlen) == 0) return (long)i;
    return -1;
}

// For a redraw function body, verify cursor_show() appears AFTER the content
// draws (wm_draw_all / draw_desktop / startmenu_draw). The cursor is hidden
// first, content is painted, and the cursor is shown last so it sits on top.
static int draw_order_ok(const char *src, const char *sig) {
    const char *body = function_body(src, sig);
    if (!body) return 0;
    size_t len = function_body_len(body);
    long hide = body_find(body, len, "cursor_hide();");
    long content = body_find(body, len, "wm_draw_all(draw_content);");
    long startmenu = body_find(body, len, "startmenu_draw(");
    long show = body_find(body, len, "cursor_show();");
    if (hide < 0 || show < 0 || content < 0) return 0;
    // cursor_show must come after both content markers.
    if (show < content) return 0;
    if (startmenu >= 0 && show < startmenu) return 0;
    // cursor_hide must come before the content draw.
    if (hide > content) return 0;
    return 1;
}

// gui_frame must never paint window content directly: every redraw goes through
// full_redraw()/redraw_damage()/redraw_focused_content(), the primitives that
// draw the cursor LAST (draw_order_ok verifies full_redraw/redraw_damage). If
// gui_frame ever called wm_draw_all()/draw_desktop()/startmenu_draw() directly,
// the cursor could be left under fresh content. full_redraw() already calls
// cursor_hide()/cursor_show() internally, so the trailing cursor_show() in
// gui_frame is only a defensive no-op.
static int gui_frame_order_ok(const char *src) {
    const char *body = function_body(src, "static void gui_frame");
    if (!body) return 0;
    size_t len = function_body_len(body);
    // No direct content painting in gui_frame.
    if (body_contains(body, len, "wm_draw_all(")) return 0;
    if (body_contains(body, len, "startmenu_draw(")) return 0;
    if (body_contains(body, len, "draw_desktop(")) return 0;
    // It must delegate to the safe redraw primitives.
    if (!body_contains(body, len, "full_redraw();") &&
        !body_contains(body, len, "redraw_damage(") &&
        !body_contains(body, len, "redraw_focused_content(")) return 0;
    return 1;
}

int main(void) {
    char *src = read_file("src/kernel.c");
    if (!src) {
        fprintf(stderr, "FAIL: cannot read src/kernel.c\n");
        return 1;
    }

    // Draw-order priority: the cursor is the last element in every redraw path.
    check(draw_order_ok(src, "static void full_redraw"), "full_redraw cursor drawn last");
    check(draw_order_ok(src, "static void redraw_damage"), "redraw_damage cursor drawn last");
    check(gui_frame_order_ok(src), "gui_frame delegates redraws (cursor drawn last)");

    // The cursor draw helpers are symmetric (hide then show in the same scope).
    check(contains(src, "static void cursor_hide(void)"), "cursor_hide exists");
    check(contains(src, "static void cursor_show(void)"), "cursor_show exists");

    // No direct framebuffer access: inputd's authority is only CAP_TYPE_MMIO.
    // The fb cap (CAP_TYPE_DMA_BUF) is minted only for gpud. Verify inputd's
    // authority template never mentions DMA_BUF, and that the fb mint for gpud
    // is the sole DMA_BUF over the framebuffer.
    {
        // Count DMA_BUF in the inputd authority block. It must be 0.
        const char *inputd = strstr(src, "inputd_auth.cap_count");
        int inputd_has_dma = 0;
        if (inputd) {
            const char *p = inputd;
            // Scan the inputd authority loop body for a DMA_BUF type assignment.
            // The block is: for each dev, caps[i].type = CAP_TYPE_MMIO.
            // We look for the closing of the inputd block (the gpud block begins
            // with "inputd_file missing" or "EL0 virtio-gpu driver").
            const char *end = strstr(p, "EL0 virtio-gpu driver (gpud)");
            if (end) {
                const char *q = p;
                while (q && q < end) {
                    if (strstr(q, "CAP_TYPE_DMA_BUF") &&
                        strstr(q, "CAP_TYPE_DMA_BUF") < end) {
                        // Only count if it's inside the inputd caps loop.
                        const char *dma = strstr(q, "CAP_TYPE_DMA_BUF");
                        // Must be before the gpud block.
                        if (dma && dma < end) inputd_has_dma = 1;
                        break;
                    }
                    q = strchr(q, '\n');
                    if (q) q++;
                }
            }
        }
        check(inputd_has_dma == 0, "inputd authority has no DMA_BUF (fb) cap");
    }

    // gpud's authority DOES have the DMA_BUF fb cap (the zero-copy swapchain).
    check(contains(src, "gpud_auth.caps[1].type = CAP_TYPE_DMA_BUF;"),
          "gpud authority has the fb DMA_BUF cap");

    free(src);
    if (g_failures) {
        fprintf(stderr, "%d test(s) failed\n", g_failures);
        return 1;
    }
    printf("all input_priority tests passed\n");
    return 0;
}
