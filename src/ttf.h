// BrainixKernel — ttf.h
// TrueType/OpenType font rendering via stb_truetype. Multiple families are
// embedded: JetBrains Mono (monospace, the default) plus Inter and Cantarell
// (proportional sans, Fedora-style UI fonts). The default family keeps the 8px
// logical cell grid exact; the proportional families advance per glyph and are
// selected at runtime with ttf_set_family.
//
// The kernel is normally built -mgeneral-regs-only (no FP registers), so ttf.c
// is one of the two TUs compiled with FP/SIMD enabled (see the Makefile) so
// stb_truetype's float math works. CPACR_EL1.FPEN is enabled on every CPU and
// the scheduler saves/restores FP state at context switch, so FP use here is
// confined to GUI task context (never IRQ). Userland never touches FP.
#ifndef BRAINIX_TTF_H
#define BRAINIX_TTF_H

#include <stdint.h>

// Parse the embedded fonts. Call once after fb_init. JetBrains Mono (index 0)
// is the default so the UI layout is unchanged unless a proportional family is
// selected.
void ttf_init(void);

// 1 if the active family parsed successfully and rendering is available. When
// 0 the callers fall back to the legacy bitmap font.
int  ttf_available(void);

// Font-family selection. ttf_family_count()/ttf_family_name() enumerate the
// embedded families; ttf_set_family() selects one (returns 1 on success);
// ttf_family_current() is the active index; ttf_family_mono() reports whether
// a family is monospace (constant advance).
int         ttf_set_family(int idx);
int         ttf_family_count(void);
const char *ttf_family_name(int idx);
int         ttf_family_current(void);
int         ttf_family_mono(int idx);

// Pixel width of a UTF-8 string in logical px. Exact for monospace (n * cell);
// for proportional families the per-glyph advances are summed.
int  ttf_text_width(const char *s, int small);

// Line height in logical px for the given size class.
int  ttf_line_height(int small);

// Draw a UTF-8 string at logical (x,y). fg blended over bg (bg==0 blends over
// the existing framebuffer). small selects the smaller UI text. max_w > 0
// truncates with "..." to fit the width.
void ttf_draw_string(int x, int y, const char *s, uint32_t fg, uint32_t bg,
                     int small, int max_w);

// Draw a single codepoint.
void ttf_draw_cp(int x, int y, uint32_t cp, uint32_t fg, uint32_t bg, int small);

#endif
