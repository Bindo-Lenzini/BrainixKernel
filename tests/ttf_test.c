// ttf_test.c — host test for the TrueType multi-family renderer.
//
// Verifies that all embedded families parse and that the monospace default
// keeps the exact n * FB_GLYPH_W cell width while the proportional families
// (Inter/Cantarell) sum per-glyph advances. It links ttf.c (stb_truetype) with
// a minimal fb_blend_glyph_phys_px stub so no framebuffer is needed; only the
// width/scale/selection logic is exercised here (glyph rasterization is
// covered by smoke, which draws the whole UI).
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ttf.h"

extern const uint8_t  g_font_jbm[];
extern const unsigned int g_font_jbm_len;
extern const uint8_t  g_font_inter[];
extern const unsigned int g_font_inter_len;
extern const uint8_t  g_font_cantarell[];
extern const unsigned int g_font_cantarell_len;

// ttf.c calls this for every glyph; a no-op keeps the test free of a real fb.
void fb_blend_glyph_phys_px(int px, int py, const uint8_t *a, int w, int h,
                            int stride, uint32_t fg, uint32_t bg) {
    (void)px; (void)py; (void)a; (void)w; (void)h;
    (void)stride; (void)fg; (void)bg;
}

// The font embeds are build-generated; ttf.c references them as externs but we
// link the generated sources directly in the Makefile rule, so no redeclare
// needed here (the build provides g_font_* symbols).

static int g_failures;
static void check(int c, const char *name) {
    if (!c) { fprintf(stderr, "FAIL: %s\n", name); g_failures++; return; }
    printf("PASS: %s\n", name);
}

int main(void) {
    // The embeds must be non-empty (mkttf.py ran).
    check(g_font_jbm_len > 0, "jbm embedded");
    check(g_font_inter_len > 0, "inter embedded");
    check(g_font_cantarell_len > 0, "cantarell embedded");

    ttf_init();
    check(ttf_available(), "ttf available");
    check(ttf_family_count() == 3, "three families");
    check(ttf_family_current() == 0, "default is JetBrains Mono");
    check(ttf_family_mono(0) == 1, "jbm is monospace");
    check(ttf_family_mono(1) == 0, "inter is proportional");
    check(ttf_family_mono(2) == 0, "cantarell is proportional");
    check(strcmp(ttf_family_name(0), "JetBrains Mono") == 0, "family name 0");
    check(strcmp(ttf_family_name(1), "Inter") == 0, "family name 1");
    check(strcmp(ttf_family_name(2), "Cantarell") == 0, "family name 2");

    // Monospace: exact n * FB_GLYPH_W.
    check(ttf_text_width("abcd", 0) == 4 * 8, "mono width 4 chars");
    check(ttf_text_width("a", 0) == 8, "mono width 1 char");
    check(ttf_text_width("", 0) == 0, "mono width empty");
    check(ttf_text_width("абвг", 0) == 4 * 8, "mono width cyrillic");
    check(ttf_text_width("long string here", 0) == 16 * 8, "mono width 16");

    // Proportional widths are non-trivial and generally narrower/wider than
    // mono for the same text, but must be positive and consistent.
    check(ttf_set_family(1) == 1, "select Inter");
    check(ttf_family_current() == 1, "Inter active");
    int iw4 = ttf_text_width("abcd", 0);
    int iw1 = ttf_text_width("a", 0);
    check(iw4 > 0 && iw1 > 0, "Inter width positive");
    check(iw4 > iw1, "Inter width grows");
    // Proportional: 'i' and 'm' have different advances (not all equal).
    check(ttf_text_width("iiii", 0) != ttf_text_width("mmmm", 0),
          "Inter proportional advances differ");
    // Width is additive: W("ab") == W("a") + W("b") (per-glyph sum).
    check(ttf_text_width("ab", 0) == ttf_text_width("a", 0) + ttf_text_width("b", 0),
          "Inter width additive");

    check(ttf_set_family(2) == 1, "select Cantarell");
    check(ttf_family_current() == 2, "Cantarell active");
    check(ttf_text_width("abcd", 0) > 0, "Cantarell width positive");
    check(ttf_text_width("iiii", 0) != ttf_text_width("mmmm", 0),
          "Cantarell proportional advances differ");

    check(ttf_set_family(99) == 0, "bad index rejected");
    check(ttf_set_family(-1) == 0, "negative index rejected");

    // Back to default.
    check(ttf_set_family(0) == 1, "reselect JBM");
    check(ttf_text_width("abcd", 0) == 4 * 8, "mono width restored");

    if (g_failures) {
        fprintf(stderr, "%d test(s) failed\n", g_failures);
        return 1;
    }
    printf("all ttf tests passed\n");
    return 0;
}
