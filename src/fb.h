// BrainixKernel — fb.h
#ifndef BRAINIX_FB_H
#define BRAINIX_FB_H

#include <stdint.h>

// Множитель: 1 логический пиксель = FB_SCALE × FB_SCALE физических.
// Фреймбуфер реально 2560×1600, но весь UI работает в 1280×800.
#define FB_SCALE 2

// Шаг глифа одинаковый у обоих кеглей — вся вёрстка считает ширину как
// «символы × FB_GLYPH_W». TrueType (JetBrains Mono) рендерится с тем же
// логическим шагом (advance = FB_GLYPH_W × FB_SCALE физических), а высота
// строки увеличена до 18, чтобы влезали выносные элементы TrueType-глифов.
#define FB_GLYPH_W   8
#define FB_GLYPH_H   18
#define FB_SMALL_H   14
#define FB_LINE_H    FB_GLYPH_H
#define FB_SMALL_LINE_H (FB_SMALL_H + 2)

void fb_init(uint32_t *base, uint32_t w_phys, uint32_t h_phys,
             uint32_t stride_phys);

uint32_t fb_width(void);   // логическая ширина (1280)
uint32_t fb_height(void);  // логическая высота (800)
uint32_t fb_phys_width(void);   // физическая ширина (2560)
uint32_t fb_phys_height(void);  // физическая высота (1600)
uint32_t fb_scale(void);        // физических пикселей на логический (2)

// External presenter (the EL0 compositor) owns the scanout. While set, the
// kernel records damage but does not post its own GPU flush; the compositor
// consumes the damage through SYS_FB_INFO and presents it.
void fb_set_external_present(int on);
int  fb_external_present(void);

// Consume (or peek, consume == 0) the union of damage recorded since the last
// consuming call. `out` must be a brainix_fb_info_t (see <fb_abi.h>).
struct brainix_fb_info;
void fb_damage_take(struct brainix_fb_info *out, int consume);

void fb_putpixel(int x, int y, uint32_t color);
uint32_t fb_getpixel(int x, int y);
void fb_fill_rect(int x, int y, int w, int h, uint32_t color);
void fb_fill_gradient_v(int x, int y, int w, int h, uint32_t top, uint32_t bot);
void fb_darken_rect(int x, int y, int w, int h, uint32_t factor);

// Rounded soft shadow (9-patch style): darkens only the ring of pixels around
// a rounded rect (logical coords, radius r) with a quadratic distance falloff.
// alpha is the peak opacity (0-255) at the window boundary. O(perimeter) work.
void fb_shadow_rounded(int x, int y, int w, int h, int r, uint32_t alpha);

void fb_blend_rect(int x, int y, int w, int h, uint32_t color, uint32_t alpha);
void fb_blend_round_rect_aa(int x, int y, int w, int h, int r,
                            uint32_t color, uint32_t alpha);

void fb_draw_cp_aa(int x, int y, uint32_t cp, uint32_t fg, uint32_t bg);
void fb_draw_char_aa(int x, int y, char c, uint32_t fg, uint32_t bg);
void fb_draw_string_aa(int x, int y, const char *s, uint32_t fg, uint32_t bg);

void fb_draw_cp_small_aa(int x, int y, uint32_t cp, uint32_t fg, uint32_t bg);
void fb_draw_string_small_aa(int x, int y, const char *s,
                             uint32_t fg, uint32_t bg);

int  fb_text_width(const char *s);
void fb_draw_string_aa_clip(int x, int y, const char *s,
                            uint32_t fg, uint32_t bg, int max_w);
void fb_draw_string_small_aa_clip(int x, int y, const char *s,
                                  uint32_t fg, uint32_t bg, int max_w);

void fb_draw_line_aa(int x0, int y0, int x1, int y1,
                     uint32_t color, uint32_t alpha);

void fb_fill_round_rect_v_grad_aa(int x, int y, int w, int h, int r,
                                  uint32_t top, uint32_t bot);
void fb_fill_round_rect_top_v_grad_aa(int x, int y, int w, int h, int r,
                                      uint32_t top, uint32_t bot);

void fb_blit_argb(int x, int y, int w, int h, const uint32_t *pixels);
void fb_blit_argb_scaled(int x, int y, int dw, int dh,
                         int sw, int sh, const uint32_t *pixels);
void fb_blit_rgb(int x, int y, int w, int h, const uint32_t *pixels);

void fb_fill_circle_aa(int cx, int cy, int r, uint32_t color);
void fb_fill_round_rect_aa(int x, int y, int w, int h, int r, uint32_t color);
void fb_fill_round_rect_top_aa(int x, int y, int w, int h, int r, uint32_t color);
void fb_fill_round_rect_bot_aa(int x, int y, int w, int h, int r, uint32_t color);

void fb_mark_dirty(int x, int y, int w, int h);
void fb_set_clip(int x, int y, int w, int h);
void fb_reset_clip(void);
void fb_push_clip(int x, int y, int w, int h);
void fb_pop_clip(void);

// ---- Strict damage tracking ----
// The dirty region is maintained as a set of *disjoint* rectangles covering
// exactly the damage (fb_mark_dirty clips to screen+clip and unions the new
// rect into the set, coalescing edge-sharing/overlapping rects). These queries
// let the caller make a flush decision: fb_damage_fullscreen() returns 1 when
// the damage bounding box covers the whole logical screen (so a single
// full-frame flush is cheaper than many partial transfers), and
// fb_damage_bbox() returns that bounding box. fb_damage_rects() returns the
// count + array of the exact dirty rects for a partial flush.
int  fb_damage_fullscreen(void);
void fb_damage_bbox(int *x, int *y, int *w, int *h);
int  fb_damage_count(void);
void fb_damage_rect(int i, int *x, int *y, int *w, int *h);

// Blit a physical-resolution alpha bitmap (a[h][stride]) to the framebuffer
// at physical (px,py), alpha-blending fg over the existing pixel (bg == 0) or
// over bg. Respects the clip and marks the dirty rect. Used by ttf.c for
// TrueType glyphs rendered at FB_SCALE resolution.
void fb_blend_glyph_phys_px(int px, int py, const uint8_t *a, int w, int h,
                            int stride, uint32_t fg, uint32_t bg);
int  fb_clip_active(void);
void fb_flush(void);
void fb_flush_dirty(void);
void fb_get_pixels(int x, int y, int w, int h, uint32_t *out);
void fb_put_pixels(int x, int y, int w, int h, const uint32_t *in);
void fb_blit_pixels(int x, int y, int w, int h, const uint32_t *in);

#endif
