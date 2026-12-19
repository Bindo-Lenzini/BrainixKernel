#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fb.h"
#include "fb_abi.h"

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

    // --- robustness / fuzz ---
    // fb_blit_rgb honours FB_SCALE for every physical column of a pixel and
    // clips a negative origin without walking the source out of bounds.
    {
        uint32_t src[4 * 3];
        for (int i = 0; i < 12; i++) src[i] = 0xFF112233;
        clear_screen(0xFF101010);
        fb_blit_rgb(-2, -2, 4, 3, src);
        check(region_is(0, 0, 2, 1, 0xFF112233), "blit_rgb negative origin");
        check(region_is(2, 0, 2, 1, 0xFF101010), "blit_rgb clips to source");
        check(phys_px(1, 0) == 0xFF112233 && phys_px(1, 1) == 0xFF112233,
              "blit_rgb fills every physical column");
        check(guards_intact(), "blit_rgb negative guards");

        fb_blit_rgb((int)fb_width() - 2, (int)fb_height() - 1, 4, 3, src);
        check(guards_intact(), "blit_rgb past edge guards");
    }

    // ArgB blits with a negative origin must not read before the source row.
    {
        uint32_t src[6 * 4];
        for (int i = 0; i < 24; i++) src[i] = 0x8000FF00;
        clear_screen(0xFF000000);
        fb_blit_argb(-3, -2, 6, 4, src);
        check(guards_intact(), "blit_argb negative guards");
        fb_blit_argb_scaled(-3, -2, 6, 4, 6, 4, src);
        check(guards_intact(), "blit_argb_scaled negative guards");
        fb_blit_argb((int)fb_width() - 1, (int)fb_height() - 1, 6, 4, src);
        fb_blit_argb_scaled((int)fb_width() - 1, (int)fb_height() - 1,
                            6, 4, 6, 4, src);
        check(guards_intact(), "blit_argb past edge guards");
    }

    // Absurd rectangles must saturate instead of overflowing into memory.
    clear_screen(0xFF000000);
    fb_fill_rect(-100000, -100000, 200000, 200000, 0xFF00FF00);
    fb_fill_rect(1000000000, 0, 10, 10, 0xFF00FF00);
    fb_fill_rect(0, 0, 2000000000, 2000000000, 0xFF00FF00);
    fb_blend_rect(-100000, -100000, 200000, 200000, 0xFF0000FF, 128);
    fb_darken_rect(1000000000, 1000000000, 10, 10, 128);
    fb_draw_line_aa(-100000, -100000, 100000, 100000, 0xFFFFFFFF, 255);
    fb_draw_line_aa(1000000000, 0, 1000000000, 10, 0xFFFFFFFF, 255);
    fb_fill_round_rect_aa(1000000000, 1000000000, 10, 10, 4, 0xFFFFFFFF);
    fb_fill_circle_aa(1000000000, 0, 5, 0xFFFFFFFF);
    check(guards_intact(), "absurd rectangles stay in bounds");
    check(fb_clip_active() == 0, "clip inactive outside a scope");

    // Exact alpha-blend: fb_blend_rect must match (c*a + d*(255-a))/255 per
    // R/G/B channel, with the alpha byte forced to 0xFF. Exercises boundary
    // channel/alpha values that stress the division-by-255 boundary (the
    // fb_test fuzz storm only checks bounds, so an off-by-one in the NEON
    // blend would otherwise go unnoticed).
    {
        uint32_t cv[] = { 0, 1, 2, 126, 127, 128, 253, 254, 255 };
        uint32_t av[] = { 0, 1, 2, 63, 127, 128, 200, 253, 254, 255 };
        uint32_t dv[] = { 0, 1, 2, 126, 127, 128, 253, 254, 255 };
        int blend_ok = 1;
        for (int ci = 0; ci < 9 && blend_ok; ci++) {
            for (int ai = 0; ai < 10 && blend_ok; ai++) {
                for (int di = 0; di < 9 && blend_ok; di++) {
                    uint32_t c = cv[ci], a = av[ai], d = dv[di];
                    uint32_t inv = 255 - a;
                    for (int ch = 0; ch < 3 && blend_ok; ch++) {
                        uint32_t shift = (uint32_t)(ch * 8);
                        uint32_t color = 0xFF000000u | (c << shift);
                        uint32_t dst   = 0xFF000000u | (d << shift);
                        fb_fill_rect(0, 0, 1, 1, dst);
                        fb_blend_rect(0, 0, 1, 1, color, a);
                        uint32_t got = fb_getpixel(0, 0);
                        uint32_t exp = (c * a + d * inv) / 255;
                        if (((got >> shift) & 0xFF) != exp) blend_ok = 0;
                        if (((got >> 24) & 0xFF) != 0xFF) blend_ok = 0;
                    }
                }
            }
        }
        check(blend_ok, "fb_blend_rect exact (all channels, boundary alphas)");
    }

    // Clip stack depth: exactly FB_CLIP_STACK levels are honoured, and popping
    // them restores the outer state. Extra pushes are dropped, not corrupting.
    clear_screen(0xFF000000);
    fb_set_clip(4, 4, 40, 40);
    for (int i = 0; i < 8; i++) fb_push_clip(4, 4, 40, 40);
    fb_fill_rect(0, 0, 64, 64, 0xFF00FF00);
    check(region_is(4, 4, 40, 40, 0xFF00FF00), "clip stack deepest draw");
    for (int i = 0; i < 8; i++) fb_pop_clip();
    check(fb_clip_active(), "clip stack still has the outer clip");
    fb_fill_rect(0, 0, 64, 64, 0xFF0000FF);
    check(region_is(4, 4, 40, 40, 0xFF0000FF), "clip stack outer restored");
    check(region_is(0, 0, 4, 4, 0xFF000000), "clip stack outer still clips");
    fb_reset_clip();
    for (int i = 0; i < 12; i++) fb_push_clip(0, 0, 8, 8);  // overflow is a no-op
    for (int i = 0; i < 20; i++) fb_pop_clip();             // extra pops reset
    check(fb_clip_active() == 0, "clip stack over-pop resets cleanly");
    clear_screen(0xFF000000);

    // Deterministic pseudo-random op storm. Every call must stay inside the
    // framebuffer; the guard canaries are the oracle.
    {
        uint32_t state = 0x12345678u;
        uint32_t src[16 * 16];
        for (int i = 0; i < 256; i++) src[i] = 0x80FFAA00u;
        int w = (int)fb_width(), h = (int)fb_height();
        for (int it = 0; it < 4000; it++) {
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            int x = (int)(state % (uint32_t)(2 * w + 64)) - 32;
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            int y = (int)(state % (uint32_t)(2 * h + 64)) - 32;
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            int rw = (int)(state % 200u) + 1;
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            int rh = (int)(state % 200u) + 1;
            switch (state % 6u) {
                case 0: fb_fill_rect(x, y, rw, rh, 0xFF000000); break;
                case 1: fb_blend_rect(x, y, rw, rh, 0xFFFFFFFF, (uint32_t)(state % 256)); break;
                case 2: fb_darken_rect(x, y, rw, rh, 200); break;
                case 3: fb_draw_line_aa(x, y, x + rw, y + rh, 0xFFFFFFFF, 255); break;
                case 4: fb_blit_rgb(x, y, 16, 16, src); break;
                case 5: fb_fill_round_rect_aa(x, y, rw, rh, 6, 0xFF00FF00); break;
            }
            if (state & 0x100u) fb_set_clip(x, y, rw, rh);
            else                fb_reset_clip();
        }
        fb_reset_clip();
        check(guards_intact(), "fuzz storm stays in bounds");
    }

    // 9-patch rounded soft shadow (fb_shadow_rounded): darkens only the border
    // ring with a monotonic quadratic falloff; the window interior (covered by
    // the frame) is untouched and nothing is written beyond the shadow reach.
    clear_screen(0xFFFFFFFF);
    fb_shadow_rounded(100, 100, 200, 150, 12, 110);
    check(phys_px(200 * FB_SCALE, 175 * FB_SCALE) == 0xFFFFFFFF,
          "shadow interior untouched");
    uint32_t sh_near = phys_px(99 * FB_SCALE, 175 * FB_SCALE);
    check(((sh_near >> 16) & 0xFF) < 255, "shadow darkens near edge");
    check(phys_px(91 * FB_SCALE, 175 * FB_SCALE) == 0xFFFFFFFF,
          "shadow fades before reach");
    uint32_t sh_far = phys_px(94 * FB_SCALE, 175 * FB_SCALE);
    check(((sh_near >> 16) & 0xFF) < ((sh_far >> 16) & 0xFF),
          "shadow monotonic falloff");
    check(guards_intact(), "shadow stays in bounds");

    // --- strict damage tracking ---
    // fb_mark_dirty maintains a set of disjoint rects covering exactly the
    // damage: overlapping/edge-sharing rects coalesce, the bbox is exact, and
    // full-screen damage collapses to one full-frame flush (fb_damage_fullscreen).
    // fb_flush() clears the damage set (gpu_flush returns 1 in the host test).
    clear_screen(0xFF000000);
    fb_flush();   // reset damage so the tests start from a clean set
    fb_reset_clip();
    fb_mark_dirty(10, 10, 20, 20);
    check(fb_damage_count() == 1, "damage single rect");
    {
        int x, y, w, h;
        fb_damage_rect(0, &x, &y, &w, &h);
        check(x == 10 && y == 10 && w == 20 && h == 20, "damage rect coords");
        fb_damage_bbox(&x, &y, &w, &h);
        check(x == 10 && y == 10 && w == 20 && h == 20, "damage bbox exact");
    }
    check(fb_damage_fullscreen() == 0, "damage not fullscreen");

    // Edge-sharing rects coalesce (strict union, no overlap).
    fb_mark_dirty(30, 10, 10, 20);   // shares the x=30 edge
    check(fb_damage_count() == 1, "damage edge-adjacent coalesces");
    {
        int x, y, w, h;
        fb_damage_rect(0, &x, &y, &w, &h);
        check(x == 10 && y == 10 && w == 30 && h == 20, "damage union exact");
    }

    // Disjoint rects stay separate.
    fb_mark_dirty(50, 10, 5, 5);
    check(fb_damage_count() == 2, "damage disjoint keeps two");
    // A rect that bridges both coalesces all three into one disjoint rect.
    fb_mark_dirty(15, 12, 40, 12);   // spans 15..55 x 12..24
    check(fb_damage_count() == 1, "damage bridging rect merges");
    {
        int x, y, w, h;
        fb_damage_bbox(&x, &y, &w, &h);
        check(x == 10 && y == 10 && w == 45 && h == 20, "damage bbox after merge");
    }

    // Clipping: damage outside the active clip is dropped.
    fb_flush();   // reset damage for the clip test
    fb_set_clip(0, 0, 100, 100);
    fb_mark_dirty(-50, -50, 20, 20);   // entirely outside -> clipped away
    fb_mark_dirty(90, 90, 100, 100);   // partially outside -> clipped
    {
        int x, y, w, h;
        fb_damage_bbox(&x, &y, &w, &h);
        check(x >= 0 && y >= 0 && x + w <= 100 && y + h <= 100,
              "damage clipped to clip rect");
    }
    fb_reset_clip();

    // Full-screen damage collapses to the fullscreen path.
    fb_flush();
    fb_mark_dirty(0, 0, (int)fb_width(), (int)fb_height());
    check(fb_damage_fullscreen() == 1, "damage fullscreen detected");

    // Damage published for the external presenter (compositor): a union that
    // survives until consumed, with the logical/physical geometry.
    brainix_fb_info_t info;
    fb_flush();
    fb_damage_take(&info, 1);   // drop the full-frame damage recorded by flush
    fb_reset_clip();
    fb_fill_rect(5, 6, 7, 8, 0x11223344);
    fb_flush_dirty();
    fb_damage_take(&info, 1);
    check(info.seq > 0 && info.x == 5 && info.y == 6 &&
          info.w == 7 && info.h == 8, "pending damage consumed");
    check(info.ui_w == fb_width() && info.ui_h == fb_height() &&
          info.fb_w == FB_W_PHYS && info.fb_h == FB_H_PHYS &&
          info.scale == FB_SCALE, "fb geometry reported");
    fb_damage_take(&info, 0);
    check(info.w == 0 && info.h == 0, "pending damage cleared");

    // Overlapping rects must never produce an overlapping pair (strictness):
    // add many random rects, then verify the resulting set is pairwise disjoint.
    {
        fb_flush();
        uint32_t st = 0xC0FFEEu;
        int n = (int)fb_width(), m = (int)fb_height();
        fb_mark_dirty(0, 0, 1, 1);   // seed so the set is non-empty
        for (int it = 0; it < 300; it++) {
            st ^= st << 13; st ^= st >> 17; st ^= st << 5;
            int x = (int)(st % (uint32_t)(n + 40)) - 20;
            st ^= st << 13; st ^= st >> 17; st ^= st << 5;
            int y = (int)(st % (uint32_t)(m + 40)) - 20;
            st ^= st << 13; st ^= st >> 17; st ^= st << 5;
            int w = (int)(st % 80u) + 1;
            st ^= st << 13; st ^= st >> 17; st ^= st << 5;
            int h = (int)(st % 80u) + 1;
            fb_mark_dirty(x, y, w, h);
        }
        int disjoint = 1;
        int cnt = fb_damage_count();
        if (cnt > 1) {
            for (int a = 0; a < cnt && disjoint; a++) {
                int ax, ay, aw, ah;
                fb_damage_rect(a, &ax, &ay, &aw, &ah);
                for (int b = a + 1; b < cnt && disjoint; b++) {
                    int bx, by, bw, bh;
                    fb_damage_rect(b, &bx, &by, &bw, &bh);
                    int ox0 = ax > bx ? ax : bx, oy0 = ay > by ? ay : by;
                    int ox1 = (ax + aw) < (bx + bw) ? (ax + aw) : (bx + bw);
                    int oy1 = (ay + ah) < (by + bh) ? (ay + ah) : (by + bh);
                    if (ox0 < ox1 && oy0 < oy1) disjoint = 0;
                }
            }
        }
        check(disjoint, "damage rects pairwise disjoint (strict)");
    }

    clear_screen(0xFF000000);
    fb_reset_clip();

    check(guards_intact(), "guard canaries intact");

    free(g_buf);
    if (g_failures) {
        fprintf(stderr, "%d test(s) failed\n", g_failures);
        return 1;
    }
    printf("all fb tests passed\n");
    return 0;
}
