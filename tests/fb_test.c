#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fb.h"

#define FB_W_PHYS 2560
#define FB_H_PHYS 1600
#define GUARD 64

static uint32_t *g_buf;
static uint32_t *g_base;
static int g_failures;

static void check(int condition, const char *name) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", name);
        g_failures++;
        return;
    }
    printf("PASS: %s\n", name);
}

int gpu_flush(void) { return 1; }
int gpu_flush_rect(int x, int y, int w, int h) {
    (void)x; (void)y; (void)w; (void)h;
    return 1;
}

static uint32_t phys_px(int x, int y) {
    return g_base[(size_t)y * FB_W_PHYS + (size_t)x];
}

static int guards_intact(void) {
    for (int i = 0; i < GUARD; i++) {
        if (g_buf[i] != 0xDEADBEEF) return 0;
        if (g_buf[GUARD + (size_t)FB_W_PHYS * FB_H_PHYS + i] != 0xDEADBEEF)
            return 0;
    }
    return 1;
}

static void clear_screen(uint32_t color) {
    fb_reset_clip();
    fb_fill_rect(0, 0, (int)fb_width(), (int)fb_height(), color);
}

static int region_is(int x, int y, int w, int h, uint32_t color) {
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            if (phys_px(i * FB_SCALE, j * FB_SCALE) != color) return 0;
    return 1;
}

static int region_has_nonzero(int x, int y, int w, int h) {
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            if (phys_px(i * FB_SCALE, j * FB_SCALE) != 0) return 1;
    return 0;
}

int main(void) {
    size_t words = GUARD + (size_t)FB_W_PHYS * FB_H_PHYS + GUARD;
    g_buf = malloc(words * sizeof(uint32_t));
    if (!g_buf) {
        fprintf(stderr, "out of memory\n");
        return 1;
    }
    for (int i = 0; i < GUARD; i++) {
        g_buf[i] = 0xDEADBEEF;
        g_buf[GUARD + (size_t)FB_W_PHYS * FB_H_PHYS + i] = 0xDEADBEEF;
    }
    g_base = g_buf + GUARD;

    fb_init(g_base, FB_W_PHYS, FB_H_PHYS, FB_W_PHYS);
    check(fb_width() == FB_W_PHYS / FB_SCALE, "logical width");
    check(fb_height() == FB_H_PHYS / FB_SCALE, "logical height");

    clear_screen(0xFF000000);
    check(region_is(0, 0, 4, 4, 0xFF000000), "fill_rect background");

    fb_fill_rect(100, 50, 20, 10, 0xFF3366CC);
    check(region_is(100, 50, 20, 10, 0xFF3366CC), "fill_rect body");
    check(region_is(120, 50, 2, 10, 0xFF000000), "fill_rect right edge");
    check(region_is(100, 60, 20, 2, 0xFF000000), "fill_rect bottom edge");

    uint32_t sample[8 * 8];
    fb_get_pixels(104, 54, 4, 4, sample);
    int same = 1;
    for (int i = 0; i < 64; i++)
        if (sample[i] != 0xFF3366CC) same = 0;
    check(same, "get_pixels roundtrip");
    uint32_t blue[16];
    for (int i = 0; i < 16; i++) blue[i] = 0xFF0000FF;
    fb_put_pixels(104, 54, 2, 2, blue);
    check(region_is(104, 54, 2, 2, 0xFF0000FF), "put_pixels");

    clear_screen(0xFF000000);
    fb_set_clip(10, 10, 20, 20);
    fb_fill_rect(0, 0, 200, 200, 0xFFAA0000);
    check(region_is(10, 10, 20, 20, 0xFFAA0000), "clip inside");
    check(region_is(0, 0, 10, 10, 0xFF000000), "clip left/top");
    check(region_is(30, 10, 10, 20, 0xFF000000), "clip right");
    check(region_is(10, 30, 20, 10, 0xFF000000), "clip bottom");

    fb_push_clip(15, 15, 10, 10);
    fb_fill_rect(0, 0, 200, 200, 0xFF00AA00);
    check(region_is(15, 15, 10, 10, 0xFF00AA00), "push_clip intersect");
    check(region_is(12, 12, 2, 2, 0xFFAA0000), "push_clip keeps outer");
    fb_pop_clip();
    fb_fill_rect(0, 0, 200, 200, 0xFF0000AA);
    check(region_is(10, 10, 20, 20, 0xFF0000AA), "pop_clip restores");

    fb_set_clip(0, 0, 8, 8);
    fb_push_clip(0, 0, 8, 8);
    fb_push_clip(0, 0, 8, 8);
    fb_pop_clip();
    fb_pop_clip();
    fb_pop_clip();
    fb_reset_clip();
    clear_screen(0xFF000000);
    fb_fill_rect(0, 0, 4, 4, 0xFF00FF00);
    check(region_is(0, 0, 4, 4, 0xFF00FF00), "clip reset");

    check(fb_text_width("abcd") == 4 * FB_GLYPH_W, "text width ascii");
    check(fb_text_width("абвг") == 4 * FB_GLYPH_W, "text width cyrillic");
    check(fb_text_width("") == 0, "text width empty");

    clear_screen(0x00000000);
    fb_draw_string_aa_clip(20, 20, "0123456789012345678901234567890",
                           0xFFFFFFFF, 0, 80);
    check(region_has_nonzero(20, 20, 80, FB_GLYPH_H), "clip text drawn");
    check(!region_has_nonzero(100, 20, 40, FB_GLYPH_H), "clip text truncated");
    check(!region_has_nonzero(20, 20 + FB_GLYPH_H, 80, 4), "text vertical bound");

    clear_screen(0x00000000);
    fb_draw_string_aa_clip(20, 20, "short", 0xFFFFFFFF, 0, 200);
    check(region_has_nonzero(20, 20, 5 * FB_GLYPH_W, FB_GLYPH_H),
          "clip text no truncation");
    check(!region_has_nonzero(20 + 6 * FB_GLYPH_W, 20, 40, FB_GLYPH_H),
          "clip text exact width");

    clear_screen(0x00000000);
    fb_draw_string_small_aa(10, 10, "Test", 0xFFFFFFFF, 0);
    check(region_has_nonzero(10, 10, 4 * FB_GLYPH_W, FB_SMALL_H),
          "small font drawn");
    check(!region_has_nonzero(10, 10 + FB_SMALL_H, 4 * FB_GLYPH_W, 4),
          "small font height");

    clear_screen(0x00000000);
    fb_push_clip(0, 0, 64, 64);
    fb_draw_string_aa(60, 60, "WWWW", 0xFFFFFFFF, 0);
    check(region_has_nonzero(60, 60, 4, 4), "glyph inside clip");
    fb_pop_clip();
    check(!region_has_nonzero(64, 60, 8, 4), "glyph clipped outside");

    clear_screen(0x00000000);
    fb_draw_string_aa(-4, -4, "ABC", 0xFFFFFFFF, 0);
    fb_draw_string_aa((int)fb_width() - 1, (int)fb_height() - 1, "ABC",
                      0xFFFFFFFF, 0);
    check(guards_intact(), "edge glyphs stay in bounds");

    check(guards_intact(), "guard canaries intact");

    free(g_buf);
    if (g_failures) {
        fprintf(stderr, "%d test(s) failed\n", g_failures);
        return 1;
    }
    printf("all fb tests passed\n");
    return 0;
}
