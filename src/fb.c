// BrainixKernel — fb.c
// 2× retina + SSAA (2×2 oversampling на каждый физический пиксель).
// Все AA-примитивы (rounded rect, circle, blend) считают alpha в
// физических пикселях — никакой мозаики 2×2.

#include <stdint.h>
#include "fb.h"
#include "fb_abi.h"
#include "spinlock.h"
#include "gpu.h"
#include "font8x16_aa.h"
#include "font8x14_aa.h"

// fb_shadow_rounded uses the rounded-rect SDF (sqrtf). The kernel has no libm:
// sqrtf is provided by the shim in ttf.c (single fsqrt). Host test builds
// (FB_HOST_TEST) use the host libm instead.
#ifdef FB_HOST_TEST
#include <math.h>
#else
extern float sqrtf(float x);
#endif

// TrueType text (JetBrains Mono via stb_truetype) replaces the bitmap font in
// the kernel build. fb.c routes the public text functions to ttf.c when the
// font is available; host test builds (FB_HOST_TEST) keep the bitmap font so
// they don't need ttf.c/libm. ttf.c uses FP/SIMD (compiled separately), so the
// ABI across this boundary is integer-only — no float args/returns.
#ifndef FB_HOST_TEST
extern int  ttf_available(void);
extern int  ttf_text_width(const char *s, int small);
extern void ttf_draw_string(int x, int y, const char *s, uint32_t fg,
                            uint32_t bg, int small, int max_w);
extern void ttf_draw_cp(int x, int y, uint32_t cp, uint32_t fg, uint32_t bg,
                        int small);
#endif

// ---------------------------------------------------------------------------
// NEON (SIMD) pixel primitives. Only fb.c uses FP registers; it is compiled
// with SIMD enabled (Makefile) and the kernel enables CPACR_EL1.FPEN on every
// CPU. The FP state is preserved across context switches by the scheduler.
// On non-AArch64 (host x86 test builds) these fall back to the scalar loops,
// which are kept alongside and produce bit-identical results.
// ---------------------------------------------------------------------------
#if defined(__aarch64__)
#include <arm_neon.h>

// Fill n pixels with a constant color using 128-bit stores. Bit-exact with the
// scalar loop; the trailing 0..7 pixels are written scalarly. st1 is
// unaligned-safe, so no 16-byte alignment requirement on the destination.
static void fb_fill_run_neon(uint32_t *dst, int n, uint32_t color) {
    uint32x4_t v = vdupq_n_u32(color);
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        vst1q_u32(dst + i, v);
        vst1q_u32(dst + i + 4, v);
    }
    if (i + 4 <= n) { vst1q_u32(dst + i, v); i += 4; }
    for (; i < n; i++) dst[i] = color;
}

// Copy n pixels src->dst using 128-bit loads/stores. Bit-exact with the scalar
// loop; the trailing 0..7 pixels are copied scalarly.
static void fb_copy_run_neon(uint32_t *dst, const uint32_t *src, int n) {
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        uint32x4_t a = vld1q_u32(src + i);
        uint32x4_t b = vld1q_u32(src + i + 4);
        vst1q_u32(dst + i, a);
        vst1q_u32(dst + i + 4, b);
    }
    if (i + 4 <= n) {
        vst1q_u32(dst + i, vld1q_u32(src + i));
        i += 4;
    }
    for (; i < n; i++) dst[i] = src[i];
}
#endif


static uint32_t *g_base        = 0;
static uint32_t  g_w_phys      = 0;
static uint32_t  g_h_phys      = 0;
static uint32_t  g_stride_phys = 0;
static uint32_t  g_w_log       = 0;
static uint32_t  g_h_log       = 0;

static int       g_ready       = 0;

#define FB_MAX_DIRTY_RECTS 32
typedef struct { int x0, y0, x1, y1; } fb_rect_t;

static fb_rect_t g_rects[FB_MAX_DIRTY_RECTS];
static int       g_nrects = 0;
static int       g_dirty  = 0;

// Damage bounding box (logical, clipped to screen+active clip). It is the
// smallest rect that covers every dirty rect; fb_damage_fullscreen() reports
// whether it covers the whole screen, so the caller can collapse many small
// rects into one full-frame flush (cheaper for the device, and partial virtio
// transfers are not perfectly handled by QEMU anyway).
static int g_dmg_x0, g_dmg_y0, g_dmg_x1, g_dmg_y1;

// Damage pending for the external presenter (the EL0 compositor). The kernel
// GUI records the union of every flushed frame here; the compositor consumes
// it with SYS_FB_INFO and copies/presents only that rect. `g_frame_seq` is
// bumped once per flushed frame with damage, so the compositor can sleep until
// something actually changed.
static spinlock_t g_pend_lock = SPINLOCK_INIT;
static uint32_t   g_frame_seq;
static int        g_pend_valid;
static int        g_pend_x0, g_pend_y0, g_pend_x1, g_pend_y1;
static volatile int g_external_present;

static int g_clip_on = 0;
static int g_clip_x0 = 0, g_clip_y0 = 0, g_clip_x1 = 0, g_clip_y1 = 0;

#define FB_CLIP_STACK 8
typedef struct { int on, x0, y0, x1, y1; } fb_clip_saved_t;
static fb_clip_saved_t g_clip_stack[FB_CLIP_STACK];
static int g_clip_sp = 0;

static inline int imin_i(int a, int b) { return a < b ? a : b; }
static inline int imax_i(int a, int b) { return a > b ? a : b; }

void fb_set_clip(int x, int y, int w, int h) {
    int64_t x1i = (int64_t)x + w, y1i = (int64_t)y + h;
    int x1, y1;
    if (x1i > (int64_t)g_w_log) x1 = (int)g_w_log; else x1 = (int)x1i;
    if (y1i > (int64_t)g_h_log) y1 = (int)g_h_log; else y1 = (int)y1i;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    g_clip_on = 1;
    g_clip_x0 = x; g_clip_y0 = y;
    g_clip_x1 = (x1 < x) ? x : x1;
    g_clip_y1 = (y1 < y) ? y : y1;
}
void fb_reset_clip(void) { g_clip_on = 0; g_clip_sp = 0; }

// True while a clip is installed. Used by callers that must only sample the
// framebuffer when the whole frame was just repainted (e.g. the backdrop
// capture, which reads the live pixels).
int fb_clip_active(void) { return g_clip_on; }

void fb_push_clip(int x, int y, int w, int h) {
    if (g_clip_sp >= FB_CLIP_STACK) return;

    int64_t x1i = (int64_t)x + w, y1i = (int64_t)y + h;
    int x1 = (x1i > (int64_t)g_w_log) ? (int)g_w_log : (int)x1i;
    int y1 = (y1i > (int64_t)g_h_log) ? (int)g_h_log : (int)y1i;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 < x) x1 = x;
    if (y1 < y) y1 = y;
    if (g_clip_on) {
        if (x  < g_clip_x0) x  = g_clip_x0;
        if (y  < g_clip_y0) y  = g_clip_y0;
        if (x1 > g_clip_x1) x1 = g_clip_x1;
        if (y1 > g_clip_y1) y1 = g_clip_y1;
    }

    fb_clip_saved_t *s = &g_clip_stack[g_clip_sp++];
    s->on = g_clip_on;
    s->x0 = g_clip_x0; s->y0 = g_clip_y0;
    s->x1 = g_clip_x1; s->y1 = g_clip_y1;

    g_clip_on = 1;
    g_clip_x0 = x; g_clip_y0 = y;
    g_clip_x1 = x1; g_clip_y1 = y1;
}

void fb_pop_clip(void) {
    if (g_clip_sp <= 0) { fb_reset_clip(); return; }
    fb_clip_saved_t *s = &g_clip_stack[--g_clip_sp];
    g_clip_on = s->on;
    g_clip_x0 = s->x0; g_clip_y0 = s->y0;
    g_clip_x1 = s->x1; g_clip_y1 = s->y1;
}

// Multiply a logical value by FB_SCALE with saturation. Window geometry is
// clamped before it reaches fb, but a saturated multiply keeps a bogus
// coordinate from overflowing int and wrapping into a "valid" rectangle.
static inline int sat_scale(int64_t v) {
    int64_t s = v * FB_SCALE;
    if (s > 0x7FFFFFFF) return 0x7FFFFFFF;
    if (s < -0x7FFFFFFF) return -0x7FFFFFFF;
    return (int)s;
}

static int clip_phys(int *x0, int *y0, int *x1, int *y1) {
    if (*x0 < 0) *x0 = 0;
    if (*y0 < 0) *y0 = 0;
    if (*x1 > (int)g_w_phys) *x1 = (int)g_w_phys;
    if (*y1 > (int)g_h_phys) *y1 = (int)g_h_phys;
    if (g_clip_on) {
        int cx0 = g_clip_x0 * FB_SCALE, cy0 = g_clip_y0 * FB_SCALE;
        int cx1 = g_clip_x1 * FB_SCALE, cy1 = g_clip_y1 * FB_SCALE;
        if (*x0 < cx0) *x0 = cx0;
        if (*y0 < cy0) *y0 = cy0;
        if (*x1 > cx1) *x1 = cx1;
        if (*y1 > cy1) *y1 = cy1;
    }
    return *x0 < *x1 && *y0 < *y1;
}

static inline uint32_t mix_u32(uint32_t fg, uint32_t bg, uint32_t a) {
    uint32_t inv = 255 - a;
    uint32_t fr  = (fg >> 16) & 0xFF, fgg = (fg >> 8) & 0xFF, fb_ = fg & 0xFF;
    uint32_t br  = (bg >> 16) & 0xFF, bgg = (bg >> 8) & 0xFF, bb_ = bg & 0xFF;
    uint32_t r = (fr * a + br * inv) / 255;
    uint32_t g = (fgg * a + bgg * inv) / 255;
    uint32_t b = (fb_ * a + bb_ * inv) / 255;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

void fb_mark_dirty(int x, int y, int w, int h) {
    if (!g_base || w <= 0 || h <= 0) return;

    int64_t x1i = (int64_t)x + w, y1i = (int64_t)y + h;
    int x1, y1;
    if (x1i > (int64_t)g_w_log) x1 = (int)g_w_log; else x1 = (int)x1i;
    if (y1i > (int64_t)g_h_log) y1 = (int)g_h_log; else y1 = (int)y1i;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (g_clip_on) {
        if (x < g_clip_x0) x = g_clip_x0;
        if (y < g_clip_y0) y = g_clip_y0;
        if (x1 > g_clip_x1) x1 = g_clip_x1;
        if (y1 > g_clip_y1) y1 = g_clip_y1;
    }
    if (x >= x1 || y >= y1) return;

    g_dirty = 1;

    // Grow the damage bounding box.
    if (g_nrects == 0) {
        g_dmg_x0 = x; g_dmg_y0 = y; g_dmg_x1 = x1; g_dmg_y1 = y1;
    } else {
        if (x  < g_dmg_x0) g_dmg_x0 = x;
        if (y  < g_dmg_y0) g_dmg_y0 = y;
        if (x1 > g_dmg_x1) g_dmg_x1 = x1;
        if (y1 > g_dmg_y1) g_dmg_y1 = y1;
    }

    // Strict region union: absorb every existing rect the new rect overlaps or
    // is adjacent to (edge-sharing), then rescan — the grown rect may now touch
    // another one. The loop runs to a fixpoint so the dirty set is always a
    // set of *disjoint* rects covering exactly the damage (no overlaps, no
    // duplicate flushes). O(n^2) in the worst case, but n <= 32 and the merge
    // path is the common case (a drag coalesces old+new window positions).
    for (;;) {
        int merged = 0;
        for (int i = 0; i < g_nrects; i++) {
            fb_rect_t *r = &g_rects[i];
            if (x <= r->x1 + 1 && x1 + 1 >= r->x0 &&
                y <= r->y1 + 1 && y1 + 1 >= r->y0) {
                if (x  > r->x0) x  = r->x0;
                if (y  > r->y0) y  = r->y0;
                if (x1 < r->x1) x1 = r->x1;
                if (y1 < r->y1) y1 = r->y1;
                // Remove r by shifting the tail down.
                for (int k = i; k + 1 < g_nrects; k++) g_rects[k] = g_rects[k + 1];
                g_nrects--;
                merged = 1;
                break;   // rescan: the grown rect may overlap another now
            }
        }
        if (!merged) break;
    }

    if (g_nrects < FB_MAX_DIRTY_RECTS) {
        g_rects[g_nrects].x0 = x; g_rects[g_nrects].y0 = y;
        g_rects[g_nrects].x1 = x1; g_rects[g_nrects].y1 = y1;
        g_nrects++;
        return;
    }

    // Rect list full: coalesce into the rect whose union grows the least (the
    // previous bounding-box fallback). Strictness is best-effort under the cap;
    // the union is still a correct over-approximation of the damage.
    int best = 0;
    int64_t best_cost = -1;
    for (int i = 0; i < g_nrects; i++) {
        fb_rect_t *r = &g_rects[i];
        int nx0 = imin_i(r->x0, x), ny0 = imin_i(r->y0, y);
        int nx1 = imax_i(r->x1, x1), ny1 = imax_i(r->y1, y1);
        int64_t cost = (int64_t)(nx1 - nx0) * (ny1 - ny0);
        if (best_cost < 0 || cost < best_cost) { best_cost = cost; best = i; }
    }
    fb_rect_t *r = &g_rects[best];
    if (x  < r->x0) r->x0 = x;
    if (y  < r->y0) r->y0 = y;
    if (x1 > r->x1) r->x1 = x1;
    if (y1 > r->y1) r->y1 = y1;
}

int fb_damage_fullscreen(void) {
    return g_dirty && g_dmg_x0 <= 0 && g_dmg_y0 <= 0 &&
           g_dmg_x1 >= (int)g_w_log && g_dmg_y1 >= (int)g_h_log;
}

void fb_damage_bbox(int *x, int *y, int *w, int *h) {
    if (x) *x = g_dmg_x0;
    if (y) *y = g_dmg_y0;
    if (w) *w = (g_dmg_x1 - g_dmg_x0) > 0 ? (g_dmg_x1 - g_dmg_x0) : 0;
    if (h) *h = (g_dmg_y1 - g_dmg_y0) > 0 ? (g_dmg_y1 - g_dmg_y0) : 0;
}

int fb_damage_count(void) { return g_nrects; }

void fb_damage_rect(int i, int *x, int *y, int *w, int *h) {
    if (i < 0 || i >= g_nrects) return;
    fb_rect_t *r = &g_rects[i];
    if (x) *x = r->x0;
    if (y) *y = r->y0;
    if (w) *w = r->x1 - r->x0;
    if (h) *h = r->y1 - r->y0;
}

void fb_init(uint32_t *base, uint32_t w_phys, uint32_t h_phys,
             uint32_t stride_phys) {
    if (stride_phys == 0) stride_phys = w_phys;
    if (!base || w_phys < FB_SCALE || h_phys < FB_SCALE ||
        stride_phys < w_phys || w_phys > 8192 || h_phys > 8192) {
        g_base = 0;
        g_ready = 0;
        return;
    }
    g_base        = base;
    g_w_phys      = w_phys;
    g_h_phys      = h_phys;
    g_stride_phys = stride_phys;
    g_w_log       = w_phys / FB_SCALE;
    g_h_log       = h_phys / FB_SCALE;
    g_ready = 1;
    g_dirty = 0;
    g_nrects = 0;
    g_dmg_x0 = 0; g_dmg_y0 = 0; g_dmg_x1 = 0; g_dmg_y1 = 0;
    g_clip_on = 0;
    g_clip_sp = 0;
    g_frame_seq = 0;
    g_pend_valid = 0;
    g_pend_x0 = g_pend_y0 = g_pend_x1 = g_pend_y1 = 0;
    g_external_present = 0;
}

uint32_t fb_width(void)  { return g_w_log; }
uint32_t fb_height(void) { return g_h_log; }
uint32_t fb_phys_width(void)  { return g_w_phys; }
uint32_t fb_phys_height(void) { return g_h_phys; }
uint32_t fb_scale(void) { return FB_SCALE; }

void fb_set_external_present(int on) { g_external_present = on ? 1 : 0; }
int  fb_external_present(void) { return g_external_present; }

static void damage_record(int x0, int y0, int x1, int y1) {
    if (x1 <= x0 || y1 <= y0) return;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_pend_lock);
    if (!g_pend_valid) {
        g_pend_x0 = x0; g_pend_y0 = y0;
        g_pend_x1 = x1; g_pend_y1 = y1;
        g_pend_valid = 1;
    } else {
        if (x0 < g_pend_x0) g_pend_x0 = x0;
        if (y0 < g_pend_y0) g_pend_y0 = y0;
        if (x1 > g_pend_x1) g_pend_x1 = x1;
        if (y1 > g_pend_y1) g_pend_y1 = y1;
    }
    g_frame_seq++;
    spinlock_unlock_irqrestore(&g_pend_lock, st);
}

void fb_damage_take(brainix_fb_info_t *out, int consume) {
    if (!out) return;
    out->version = BRAINIX_FB_INFO_VERSION;
    out->ui_w = g_w_log;
    out->ui_h = g_h_log;
    out->fb_w = g_w_phys;
    out->fb_h = g_h_phys;
    out->scale = FB_SCALE;
    for (int i = 0; i < 3; i++) out->reserved[i] = 0;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_pend_lock);
    out->seq = g_frame_seq;
    if (g_pend_valid) {
        out->x = (uint32_t)g_pend_x0;
        out->y = (uint32_t)g_pend_y0;
        out->w = (uint32_t)(g_pend_x1 - g_pend_x0);
        out->h = (uint32_t)(g_pend_y1 - g_pend_y0);
    } else {
        out->x = out->y = out->w = out->h = 0;
    }
    if (consume) {
        g_pend_valid = 0;
        g_pend_x0 = g_pend_y0 = g_pend_x1 = g_pend_y1 = 0;
    }
    spinlock_unlock_irqrestore(&g_pend_lock, st);
}

void fb_putpixel(int x, int y, uint32_t color) {
    if (!g_base) return;
    if (x < 0 || y < 0) return;
    if ((uint32_t)x >= g_w_log || (uint32_t)y >= g_h_log) return;
    if (g_clip_on &&
        (x < g_clip_x0 || x >= g_clip_x1 ||
         y < g_clip_y0 || y >= g_clip_y1)) return;
    fb_mark_dirty(x, y, 1, 1);
    int px = x * FB_SCALE;
    int py = y * FB_SCALE;
    for (int j = 0; j < FB_SCALE; j++) {
        uint32_t *row = g_base + (uint32_t)(py + j) * g_stride_phys;
        for (int i = 0; i < FB_SCALE; i++) row[px + i] = color;
    }
    g_dirty = 1;
}

uint32_t fb_getpixel(int x, int y) {
    if (!g_base) return 0;
    if (x < 0 || y < 0) return 0;
    if ((uint32_t)x >= g_w_log || (uint32_t)y >= g_h_log) return 0;
    return g_base[(uint32_t)(y * FB_SCALE) * g_stride_phys +
                  (uint32_t)(x * FB_SCALE)];
}

void fb_fill_rect(int x, int y, int w, int h, uint32_t color) {
    if (!g_base || w <= 0 || h <= 0) return;
    fb_mark_dirty(x, y, w, h);
    int x0 = sat_scale(x);
    int y0 = sat_scale(y);
    int x1 = sat_scale((int64_t)x + w);
    int y1 = sat_scale((int64_t)y + h);
    if (!clip_phys(&x0, &y0, &x1, &y1)) return;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *row = g_base + (uint32_t)yy * g_stride_phys;
#if defined(__aarch64__)
        fb_fill_run_neon(row + x0, x1 - x0, color);
#else
        for (int xx = x0; xx < x1; xx++) row[xx] = color;
#endif
    }
    g_dirty = 1;
}

void fb_fill_gradient_v(int x, int y, int w, int h, uint32_t top, uint32_t bot) {
    if (h <= 0) return;
    int denom = (h > 1) ? (h - 1) : 1;
    for (int j = 0; j < h; j++) {
        uint32_t t = (uint32_t)j * 255 / denom;
        uint32_t inv = 255 - t;
        uint32_t r = (((top >> 16) & 0xFF) * inv + ((bot >> 16) & 0xFF) * t) / 255;
        uint32_t g = (((top >> 8)  & 0xFF) * inv + ((bot >> 8)  & 0xFF) * t) / 255;
        uint32_t b = (( top        & 0xFF) * inv + ( bot        & 0xFF) * t) / 255;
        fb_fill_rect(x, y + j, w, 1, 0xFF000000u | (r << 16) | (g << 8) | b);
    }
}

void fb_darken_rect(int x, int y, int w, int h, uint32_t factor) {
    if (!g_base) return;
    fb_mark_dirty(x, y, w, h);
    int x0 = sat_scale(x);
    int y0 = sat_scale(y);
    int x1 = sat_scale((int64_t)x + w);
    int y1 = sat_scale((int64_t)y + h);
    if (!clip_phys(&x0, &y0, &x1, &y1)) return;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *row = g_base + (uint32_t)yy * g_stride_phys;
        for (int xx = x0; xx < x1; xx++) {
            uint32_t c = row[xx];
            uint32_t r = (((c >> 16) & 0xFF) * factor) / 255;
            uint32_t g = (((c >> 8)  & 0xFF) * factor) / 255;
            uint32_t b = (( c        & 0xFF) * factor) / 255;
            row[xx] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    g_dirty = 1;
}

// ---------------------------------------------------------------------------
// Rounded soft shadow (9-patch style).
//
// Darkens only the ring of PAD physical pixels around a rounded rectangle, with
// a quadratic falloff of the signed distance to the rounded-rect boundary, so
// the shadow hugs the window's rounded corners. The old rectangular box shadow
// (fb_darken_rect strips) was visually inconsistent with radius-12 windows.
//
// The window interior is skipped (the frame is drawn on top afterwards), so the
// cost is O(perimeter · PAD) — a full-rect layered SSAA shadow would re-blend
// the entire window footprint several times per redraw and stall frame pacing.
//
// (x,y,w,h,r) are LOGICAL; alpha in [0,255] is the peak shadow opacity at the
// window boundary (the caller scales it by the focused state). The shadow is
// black (0x000000) blended over the existing backdrop. sqrtf is the kernel
// shim defined in ttf.c (fb.c is FP-enabled and linked with it).
// ---------------------------------------------------------------------------
void fb_shadow_rounded(int x, int y, int w, int h, int r, uint32_t alpha) {
    if (!g_base || alpha == 0 || w <= 0 || h <= 0) return;
    if (r < 0) r = 0;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;

    const int PAD = 16;                            // physical reach (8 logical)
    int X = x * FB_SCALE, Y = y * FB_SCALE;
    int W = w * FB_SCALE, H = h * FB_SCALE;
    int R = r * FB_SCALE;

    fb_mark_dirty(x - PAD / FB_SCALE, y - PAD / FB_SCALE,
                  w + 2 * (PAD / FB_SCALE), h + 2 * (PAD / FB_SCALE));

    int x0 = X - PAD, y0 = Y - PAD;
    int x1 = X + W + PAD, y1 = Y + H + PAD;
    if (!clip_phys(&x0, &y0, &x1, &y1)) return;

    // R-inset core rectangle: the SDF is distance to this core minus R, which
    // gives the exact signed distance to the rounded-rect boundary.
    int core_x0 = X + R, core_x1 = X + W - R;
    int core_y0 = Y + R, core_y1 = Y + H - R;
    const float inv_pad = 1.0f / (float)PAD;

    for (int py = y0; py < y1; py++) {
        uint32_t *row = g_base + (uint32_t)py * g_stride_phys;

        int ddy = 0;
        if (py < core_y0) ddy = core_y0 - py;
        else if (py > core_y1) ddy = py - core_y1;
        float fy2 = (float)(ddy * ddy);

        // Interior rows scan only the left/right strips; the middle is covered
        // by the window frame. Top/bottom rows scan the full width.
        int xs0[2], xs1[2], nspans = 0;
        if (py >= Y && py < Y + H) {
            if (x0 < X)     { xs0[nspans] = x0; xs1[nspans] = X;     nspans++; }
            if (x1 > X + W) { xs0[nspans] = X + W; xs1[nspans] = x1; nspans++; }
        } else {
            xs0[0] = x0; xs1[0] = x1; nspans = 1;
        }

        for (int s = 0; s < nspans; s++) {
            for (int px = xs0[s]; px < xs1[s]; px++) {
                int ddx = 0;
                if (px < core_x0) ddx = core_x0 - px;
                else if (px > core_x1) ddx = px - core_x1;
                float dist = (ddx == 0 && ddy == 0)
                             ? 0.0f
                             : sqrtf((float)(ddx * ddx) + fy2);
                float sd = dist - (float)R;
                if (sd <= 0.0f) continue;          // inside the window
                float t = sd * inv_pad;
                if (t >= 1.0f) continue;           // beyond the reach
                float f = 1.0f - t;
                uint32_t a = (uint32_t)(alpha * f * f);
                if (a == 0) continue;
                row[px] = mix_u32(0x000000u, row[px], a);
            }
        }
    }
    g_dirty = 1;
}

int font_index(uint32_t cp) {
    if (cp >= 0x20 && cp <= 0x7F) return (int)(cp - 0x20);
    if (cp >= 0x0410 && cp <= 0x044F) {
        int idx = 96 + (int)(cp - 0x0410);
        if (idx < font8x16_aa_count) return idx;
    }
    if (cp == 0x00D7) return (int)('x' - 0x20);
    if (cp == 0x2014 || cp == 0x2013) return (int)('-' - 0x20);
    if (cp == 0x00AB) return (int)('<' - 0x20);
    if (cp == 0x00BB) return (int)('>' - 0x20);
    return -1;
}

static void draw_glyph_aa(int x, int y, uint32_t cp, uint32_t fg, uint32_t bg,
                          const uint8_t *glyphs, int stride,
                          int rows, int height)
{
    fb_mark_dirty(x, y, FB_GLYPH_W, height);
    if (!g_base) return;
    int idx = font_index(cp);
    if (idx < 0) return;
    const uint8_t *glyph = glyphs + (uint64_t)idx * (uint64_t)stride;

    // 64-bit: x * FB_SCALE must not overflow int for out-of-range x.
    int64_t px0 = (int64_t)x * FB_SCALE;
    int64_t py0 = (int64_t)y * FB_SCALE;

    for (int row = 0; row < rows; row++) {
        for (int col = 0; col < 16; col++) {
            uint32_t a = glyph[row * 16 + col];
            int64_t px = px0 + col;
            int64_t py = py0 + row;
            if (px < 0 || py < 0) continue;
            if (px >= (int64_t)g_w_phys || py >= (int64_t)g_h_phys) continue;
            if (g_clip_on &&
                (px < (int64_t)g_clip_x0 * FB_SCALE || px >= (int64_t)g_clip_x1 * FB_SCALE ||
                 py < (int64_t)g_clip_y0 * FB_SCALE || py >= (int64_t)g_clip_y1 * FB_SCALE)) continue;

            uint32_t color;
            if (a == 0) {
                if (bg == 0) continue;
                color = bg;
            } else if (bg == 0) {
                uint32_t dst = g_base[(uint32_t)py * g_stride_phys + (uint32_t)px];
                color = mix_u32(fg, dst, a);
            } else {
                color = mix_u32(fg, bg, a);
            }
            g_base[(uint32_t)py * g_stride_phys + (uint32_t)px] = color;
        }
    }
    g_dirty = 1;
}

void fb_blend_glyph_phys_px(int px, int py, const uint8_t *a, int w, int h,
                            int stride, uint32_t fg, uint32_t bg) {
    if (!a || w <= 0 || h <= 0) return;
    // Logical dirty rect from the physical span (floor division for negatives).
    int x0l = px >= 0 ? px / FB_SCALE : -((FB_SCALE - 1 - px) / FB_SCALE);
    int y0l = py >= 0 ? py / FB_SCALE : -((FB_SCALE - 1 - py) / FB_SCALE);
    int xe = px + w - 1, ye = py + h - 1;
    int x1l = xe >= 0 ? xe / FB_SCALE : -((FB_SCALE - 1 - xe) / FB_SCALE);
    int y1l = ye >= 0 ? ye / FB_SCALE : -((FB_SCALE - 1 - ye) / FB_SCALE);
    fb_mark_dirty(x0l, y0l, x1l - x0l + 1, y1l - y0l + 1);
    if (!g_base) return;
    for (int row = 0; row < h; row++) {
        for (int col = 0; col < w; col++) {
            uint32_t al = a[(uint32_t)row * stride + col];
            int64_t x = (int64_t)px + col;
            int64_t y = (int64_t)py + row;
            if (x < 0 || y < 0) continue;
            if (x >= (int64_t)g_w_phys || y >= (int64_t)g_h_phys) continue;
            if (g_clip_on &&
                (x < (int64_t)g_clip_x0 * FB_SCALE ||
                 x >= (int64_t)g_clip_x1 * FB_SCALE ||
                 y < (int64_t)g_clip_y0 * FB_SCALE ||
                 y >= (int64_t)g_clip_y1 * FB_SCALE)) continue;

            uint32_t color;
            if (al == 0) {
                if (bg == 0) continue;
                color = bg;
            } else if (bg == 0) {
                uint32_t dst = g_base[(uint32_t)y * g_stride_phys + (uint32_t)x];
                color = mix_u32(fg, dst, al);
            } else {
                color = mix_u32(fg, bg, al);
            }
            g_base[(uint32_t)y * g_stride_phys + (uint32_t)x] = color;
        }
    }
    g_dirty = 1;
}

void fb_draw_cp_aa(int x, int y, uint32_t cp, uint32_t fg, uint32_t bg) {
#ifndef FB_HOST_TEST
    if (ttf_available()) { ttf_draw_cp(x, y, cp, fg, bg, 0); return; }
#endif
    draw_glyph_aa(x, y, cp, fg, bg, &font8x16_aa[0][0][0], 32 * 16,
                  32, FB_GLYPH_H);
}

void fb_draw_cp_small_aa(int x, int y, uint32_t cp, uint32_t fg, uint32_t bg) {
#ifndef FB_HOST_TEST
    if (ttf_available()) { ttf_draw_cp(x, y, cp, fg, bg, 1); return; }
#endif
    draw_glyph_aa(x, y, cp, fg, bg, &font8x14_aa[0][0][0], 28 * 16,
                  28, FB_SMALL_H);
}

void fb_draw_char_aa(int x, int y, char c, uint32_t fg, uint32_t bg) {
    fb_draw_cp_aa(x, y, (uint32_t)(uint8_t)c, fg, bg);
}

static int u8_decode(const char *s, uint32_t *out) {
    uint8_t b0 = (uint8_t)s[0];
    if (b0 < 0x80) { *out = b0; return 1; }
    if ((b0 & 0xE0) == 0xC0) {
        uint8_t b1 = (uint8_t)s[1];
        if (b1 == 0 || (b1 & 0xC0) != 0x80 || b0 < 0xC2) { *out = '?'; return 1; }
        *out = ((uint32_t)(b0 & 0x1F) << 6) | (b1 & 0x3F);
        return 2;
    }
    if ((b0 & 0xF0) == 0xE0) {
        uint8_t b1 = (uint8_t)s[1];
        if (b1 == 0) { *out = '?'; return 1; }
        uint8_t b2 = (uint8_t)s[2];
        if (b2 == 0 || (b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) { *out = '?'; return 1; }
        if (b0 == 0xE0 && b1 < 0xA0) { *out = '?'; return 1; }
        if (b0 == 0xED && b1 >= 0xA0) { *out = '?'; return 1; }
        *out = ((uint32_t)(b0 & 0x0F) << 12) |
               ((uint32_t)(b1 & 0x3F) << 6) | (b2 & 0x3F);
        return 3;
    }
    if ((b0 & 0xF8) == 0xF0) {
        uint8_t b1 = (uint8_t)s[1];
        if (b1 == 0) { *out = '?'; return 1; }
        uint8_t b2 = (uint8_t)s[2];
        if (b2 == 0) { *out = '?'; return 1; }
        uint8_t b3 = (uint8_t)s[3];
        if (b3 == 0 || (b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 ||
            (b3 & 0xC0) != 0x80) {
            *out = '?'; return 1;
        }
        if (b0 > 0xF4) { *out = '?'; return 1; }
        if (b0 == 0xF0 && b1 < 0x90) { *out = '?'; return 1; }
        if (b0 == 0xF4 && b1 > 0x8F) { *out = '?'; return 1; }
        *out = ((uint32_t)(b0 & 0x07) << 18) |
               ((uint32_t)(b1 & 0x3F) << 12) |
               ((uint32_t)(b2 & 0x3F) << 6) | (b3 & 0x3F);
        return 4;
    }
    *out = '?';
    return 1;
}

static int u8_count(const char *s) {
    int n = 0;
    const char *p = s;
    while (*p) {
        uint32_t cp;
        int k = u8_decode(p, &cp);
        if (k <= 0) k = 1;
        p += k;
        n++;
    }
    return n;
}

int fb_text_width(const char *s) {
    if (!s) return 0;
#ifndef FB_HOST_TEST
    if (ttf_available()) return ttf_text_width(s, 0);
#endif
    return u8_count(s) * FB_GLYPH_W;
}

static void draw_string_core(int x, int y, const char *s, uint32_t fg,
                             uint32_t bg, int height, int max_chars, int small)
{
    if (!s || max_chars == 0) return;
    int truncated = 0;
    if (max_chars > 0) {
        int total = u8_count(s);
        if (total > max_chars) { max_chars -= 3; truncated = 1; }
        if (max_chars < 1) { max_chars = 1; truncated = 1; }
    }

    int cx = x;
    int drawn = 0;
    const char *p = s;
    while (*p && (max_chars < 0 || drawn < max_chars)) {
        if (*p == '\n') { cx = x; y += height; p++; continue; }
        uint32_t cp;
        int n = u8_decode(p, &cp);
        if (n <= 0) { p++; continue; }
        if (small) fb_draw_cp_small_aa(cx, y, cp, fg, bg);
        else       fb_draw_cp_aa(cx, y, cp, fg, bg);
        cx += FB_GLYPH_W;
        p += n;
        drawn++;
    }

    if (truncated) {
        for (int i = 0; i < 3; i++) {
            if (small) fb_draw_cp_small_aa(cx, y, '.', fg, bg);
            else       fb_draw_cp_aa(cx, y, '.', fg, bg);
            cx += FB_GLYPH_W;
        }
    }
}

void fb_draw_string_aa(int x, int y, const char *s, uint32_t fg, uint32_t bg) {
#ifndef FB_HOST_TEST
    if (ttf_available()) { ttf_draw_string(x, y, s, fg, bg, 0, 0); return; }
#endif
    draw_string_core(x, y, s, fg, bg, FB_LINE_H, -1, 0);
}

void fb_draw_string_small_aa(int x, int y, const char *s,
                             uint32_t fg, uint32_t bg) {
#ifndef FB_HOST_TEST
    if (ttf_available()) { ttf_draw_string(x, y, s, fg, bg, 1, 0); return; }
#endif
    draw_string_core(x, y, s, fg, bg, FB_SMALL_LINE_H, -1, 1);
}

static int chars_for_width(const char *s, int max_w) {
    int total = u8_count(s);
    if (max_w <= 0) return 0;
    if ((int64_t)total * FB_GLYPH_W <= max_w) return total;
    int keep = max_w / FB_GLYPH_W;
    return keep < 4 ? 1 : keep;
}

void fb_draw_string_aa_clip(int x, int y, const char *s,
                            uint32_t fg, uint32_t bg, int max_w) {
#ifndef FB_HOST_TEST
    if (ttf_available()) { ttf_draw_string(x, y, s, fg, bg, 0, max_w); return; }
#endif
    draw_string_core(x, y, s, fg, bg, FB_LINE_H,
                     chars_for_width(s, max_w), 0);
}

void fb_draw_string_small_aa_clip(int x, int y, const char *s,
                                  uint32_t fg, uint32_t bg, int max_w) {
#ifndef FB_HOST_TEST
    if (ttf_available()) { ttf_draw_string(x, y, s, fg, bg, 1, max_w); return; }
#endif
    draw_string_core(x, y, s, fg, bg, FB_SMALL_LINE_H,
                     chars_for_width(s, max_w), 1);
}

// ============================================================
// SSAA-ядро для rounded-rect.
// sub_inside_rrect: проверка субпикселя (в 4× масштабе).
// shape: 0 = все углы, 1 = только верхние, 2 = только нижние
// ============================================================
static int sub_inside_rrect(int sx4, int sy4, int W4, int H4, int R4, int shape) {
    if (sx4 < 0 || sy4 < 0 || sx4 >= W4 || sy4 >= H4) return 0;

    int cxl = R4;
    int cxr = W4 - R4;
    int cyt = R4;
    int cyb = H4 - R4;
    int dx, dy;

    if (shape != 2 && sx4 < cxl && sy4 < cyt) {
        dx = sx4 - cxl; dy = sy4 - cyt;
        return dx*dx + dy*dy <= R4*R4;
    }
    if (shape != 2 && sx4 >= cxr && sy4 < cyt) {
        dx = sx4 - cxr; dy = sy4 - cyt;
        return dx*dx + dy*dy <= R4*R4;
    }
    if (shape != 1 && sx4 < cxl && sy4 >= cyb) {
        dx = sx4 - cxl; dy = sy4 - cyb;
        return dx*dx + dy*dy <= R4*R4;
    }
    if (shape != 1 && sx4 >= cxr && sy4 >= cyb) {
        dx = sx4 - cxr; dy = sy4 - cyb;
        return dx*dx + dy*dy <= R4*R4;
    }
    return 1;
}

// Основная функция: рисует rounded rect в ФИЗИЧЕСКИХ координатах
// с градиентом top→bot, используя 2×2 SSAA для каждого физ. пикселя.
// Если alpha < 255 — дополнительно смешивает с фоном (blend).
static void ssaa_rrect(int X, int Y, int W, int H, int R,
                       uint32_t top, uint32_t bot, int shape,
                       uint32_t alpha)
{
    if (W <= 0 || H <= 0 || alpha == 0) return;
    if (R < 0) R = 0;
    if (R > W/2) R = W/2;
    if (R > H/2) R = H/2;

    fb_mark_dirty(X / FB_SCALE, Y / FB_SCALE,
                  (W + FB_SCALE - 1) / FB_SCALE,
                  (H + FB_SCALE - 1) / FB_SCALE);

    int W4 = W * 4;
    int H4 = H * 4;
    int R4 = R * 4;
    int denom = (H > 1) ? (H - 1) : 1;

    int cxl = R4, cxr = W4 - R4;
    int top_corner_zone = R;
    int bot_corner_zone = H - R;

    int cx0 = X, cy0 = Y, cx1 = X + W, cy1 = Y + H;
    if (!clip_phys(&cx0, &cy0, &cx1, &cy1)) return;
    int py_start = cy0 - Y; if (py_start < 0) py_start = 0;
    int py_end   = cy1 - Y; if (py_end > H) py_end = H;
    int px_start = cx0 - X; if (px_start < 0) px_start = 0;
    int px_end   = cx1 - X; if (px_end > W) px_end = W;

    for (int py = py_start; py < py_end; py++) {
        int phys_y = Y + py;
        if (phys_y < 0 || (uint32_t)phys_y >= g_h_phys) continue;
        uint32_t *row = g_base + (uint32_t)phys_y * g_stride_phys;

        // Цвет для строки
        uint32_t t = (uint32_t)py * 255 / denom;
        uint32_t inv = 255 - t;
        uint32_t rr = (((top >> 16) & 0xFF) * inv + ((bot >> 16) & 0xFF) * t) / 255;
        uint32_t gg = (((top >> 8)  & 0xFF) * inv + ((bot >> 8)  & 0xFF) * t) / 255;
        uint32_t bb = (( top        & 0xFF) * inv + ( bot        & 0xFF) * t) / 255;
        uint32_t c = 0xFF000000u | (rr << 16) | (gg << 8) | bb;

        // Определяем, есть ли в этой строке угловые зоны
        int has_top_corner = (shape != 2) && (py < top_corner_zone);
        int has_bot_corner = (shape != 1) && (py >= bot_corner_zone);
        int in_corner_row = has_top_corner || has_bot_corner;

        int py4_top = py * 4 + 1;
        int py4_bot = py * 4 + 3;

        for (int px = px_start; px < px_end; px++) {
            int phys_x = X + px;
            if (phys_x < 0 || (uint32_t)phys_x >= g_w_phys) continue;

            int inside = 4;   // полное покрытие по умолчанию
            if (in_corner_row) {
                int px4_l = px * 4 + 1;
                int px4_r = px * 4 + 3;

                int in_corner = 0;
                if (has_top_corner && px4_l < cxl) in_corner = 1;
                if (has_top_corner && px4_r >= cxr) in_corner = 1;
                if (has_bot_corner && px4_l < cxl) in_corner = 1;
                if (has_bot_corner && px4_r >= cxr) in_corner = 1;

                if (in_corner) {
                    inside = 0;
                    if (sub_inside_rrect(px4_l, py4_top, W4, H4, R4, shape)) inside++;
                    if (sub_inside_rrect(px4_r, py4_top, W4, H4, R4, shape)) inside++;
                    if (sub_inside_rrect(px4_l, py4_bot, W4, H4, R4, shape)) inside++;
                    if (sub_inside_rrect(px4_r, py4_bot, W4, H4, R4, shape)) inside++;
                }
            }

            if (inside == 0) continue;

            uint32_t dst = row[phys_x];
            uint32_t final_a;
            if (inside == 4) final_a = alpha;
            else             final_a = (alpha * (uint32_t)inside) / 4;

            if (final_a >= 255)      row[phys_x] = c;
            else if (final_a == 0)   continue;
            else                     row[phys_x] = mix_u32(c, dst, final_a);
        }
    }
    g_dirty = 1;
}

// ============================================================
// Публичные AA-функции
// ============================================================

void fb_fill_round_rect_aa(int x, int y, int w, int h, int r, uint32_t color) {
    ssaa_rrect(x * FB_SCALE, y * FB_SCALE,
               w * FB_SCALE, h * FB_SCALE, r * FB_SCALE,
               color, color, 0, 255);
}

void fb_fill_round_rect_top_aa(int x, int y, int w, int h, int r, uint32_t color) {
    ssaa_rrect(x * FB_SCALE, y * FB_SCALE,
               w * FB_SCALE, h * FB_SCALE, r * FB_SCALE,
               color, color, 1, 255);
}

void fb_fill_round_rect_bot_aa(int x, int y, int w, int h, int r, uint32_t color) {
    ssaa_rrect(x * FB_SCALE, y * FB_SCALE,
               w * FB_SCALE, h * FB_SCALE, r * FB_SCALE,
               color, color, 2, 255);
}

void fb_fill_round_rect_v_grad_aa(int x, int y, int w, int h, int r,
                                  uint32_t top, uint32_t bot) {
    ssaa_rrect(x * FB_SCALE, y * FB_SCALE,
               w * FB_SCALE, h * FB_SCALE, r * FB_SCALE,
               top, bot, 0, 255);
}

void fb_fill_round_rect_top_v_grad_aa(int x, int y, int w, int h, int r,
                                      uint32_t top, uint32_t bot) {
    ssaa_rrect(x * FB_SCALE, y * FB_SCALE,
               w * FB_SCALE, h * FB_SCALE, r * FB_SCALE,
               top, bot, 1, 255);
}

void fb_blend_round_rect_aa(int x, int y, int w, int h, int r,
                            uint32_t color, uint32_t alpha) {
    ssaa_rrect(x * FB_SCALE, y * FB_SCALE,
               w * FB_SCALE, h * FB_SCALE, r * FB_SCALE,
               color, color, 0, alpha);
}

// Круг = rounded rect с R = W/2.
void fb_fill_circle_aa(int cx, int cy, int r, uint32_t color) {
    if (r <= 0) return;
    int X = (cx - r) * FB_SCALE;
    int Y = (cy - r) * FB_SCALE;
    int D = (2 * r) * FB_SCALE;
    ssaa_rrect(X, Y, D, D, D / 2, color, color, 0, 255);
}

// ============================================================
// Обычные (не-AA) заливки
// ============================================================
#if defined(__aarch64__)
// NEON constant-alpha run blend, bit-exact with mix_u32: for each of the
// R/G/B channels, out = (c*a + d*(255-a))/255, and the alpha byte is forced
// to 0xFF (mix_u32 never blends alpha). The division by 255 is done with the
// exact magic `(num * 0x8081) >> 23`, valid for num <= 130050 (max product
// 4,278,258,850 < 2^32). Two pixels (8 channels) per iteration, scalar tail.
static void fb_blend_run_neon(uint32_t *dst, int n, uint32_t color, uint32_t alpha) {
    uint32_t inv = 255 - alpha;
    uint8x8_t c8 = vdup_n_u8(0);
    c8 = vset_lane_u8(color & 0xFF, c8, 0);
    c8 = vset_lane_u8((color >> 8) & 0xFF, c8, 1);
    c8 = vset_lane_u8((color >> 16) & 0xFF, c8, 2);
    c8 = vset_lane_u8((color >> 24) & 0xFF, c8, 3);
    c8 = vset_lane_u8(color & 0xFF, c8, 4);
    c8 = vset_lane_u8((color >> 8) & 0xFF, c8, 5);
    c8 = vset_lane_u8((color >> 16) & 0xFF, c8, 6);
    c8 = vset_lane_u8((color >> 24) & 0xFF, c8, 7);
    uint16x8_t c16 = vmovl_u8(c8);
    uint32x4_t ca_lo = vmulq_u32(vmovl_u16(vget_low_u16(c16)),
                                 vmovl_u16(vget_low_u16(vdupq_n_u16((uint16_t)alpha))));
    uint32x4_t ca_hi = vmulq_u32(vmovl_u16(vget_high_u16(c16)),
                                 vmovl_u16(vget_high_u16(vdupq_n_u16((uint16_t)alpha))));
    uint32x4_t inv_lo = vmovl_u16(vget_low_u16(vdupq_n_u16((uint16_t)inv)));
    uint32x4_t inv_hi = vmovl_u16(vget_high_u16(vdupq_n_u16((uint16_t)inv)));
    uint32x4_t magic = vdupq_n_u32(0x8081u);
    int i = 0;
    for (; i + 2 <= n; i += 2) {
        uint8x8_t d8 = vld1_u8((const uint8_t *)(dst + i));
        uint16x8_t d16 = vmovl_u8(d8);
        uint32x4_t num_lo = vaddq_u32(ca_lo, vmulq_u32(vmovl_u16(vget_low_u16(d16)), inv_lo));
        uint32x4_t num_hi = vaddq_u32(ca_hi, vmulq_u32(vmovl_u16(vget_high_u16(d16)), inv_hi));
        uint32x4_t out_lo = vshrq_n_u32(vmulq_u32(num_lo, magic), 23);
        uint32x4_t out_hi = vshrq_n_u32(vmulq_u32(num_hi, magic), 23);
        uint16x8_t out16 = vcombine_u16(vmovn_u32(out_lo), vmovn_u32(out_hi));
        uint8x8_t out8 = vmovn_u16(out16);
        out8 = vset_lane_u8(0xFF, out8, 3);   // alpha byte, pixel 1
        out8 = vset_lane_u8(0xFF, out8, 7);   // alpha byte, pixel 2
        vst1_u8((uint8_t *)(dst + i), out8);
    }
    for (; i < n; i++) dst[i] = mix_u32(color, dst[i], alpha);
}
#endif

void fb_blend_rect(int x, int y, int w, int h, uint32_t color, uint32_t alpha) {
    if (!g_base || alpha == 0 || w <= 0 || h <= 0) return;
    fb_mark_dirty(x, y, w, h);
    int x0 = sat_scale(x);
    int y0 = sat_scale(y);
    int x1 = sat_scale((int64_t)x + w);
    int y1 = sat_scale((int64_t)y + h);
    if (!clip_phys(&x0, &y0, &x1, &y1)) return;

    if (alpha >= 255) {
        for (int yy = y0; yy < y1; yy++) {
            uint32_t *row = g_base + (uint32_t)yy * g_stride_phys;
            for (int xx = x0; xx < x1; xx++) row[xx] = color;
        }
    } else {
        for (int yy = y0; yy < y1; yy++) {
            uint32_t *row = g_base + (uint32_t)yy * g_stride_phys;
#if defined(__aarch64__)
            fb_blend_run_neon(row + x0, x1 - x0, color, alpha);
#else
            for (int xx = x0; xx < x1; xx++)
                row[xx] = mix_u32(color, row[xx], alpha);
#endif
        }
    }
    g_dirty = 1;
}

__attribute__((unused))
static void plot_blend(int x, int y, uint32_t color, uint32_t alpha) {
    if (alpha == 0) return;
    if (alpha >= 255) { fb_putpixel(x, y, color); return; }
    uint32_t dst = fb_getpixel(x, y);
    fb_putpixel(x, y, mix_u32(color, dst, alpha));
}

void fb_draw_line_aa(int x0, int y0, int x1, int y1,
                     uint32_t color, uint32_t alpha) {
    int lx0 = imin_i(x0, x1), ly0 = imin_i(y0, y1);
    int lx1 = imax_i(x0, x1), ly1 = imax_i(y0, y1);
    fb_mark_dirty(lx0, ly0, lx1 - lx0 + 1, ly1 - ly0 + 1);
    // Рисуем линию в физических координатах с AA.
    int X0 = x0 * FB_SCALE;
    int Y0 = y0 * FB_SCALE;
    int X1 = x1 * FB_SCALE;
    int Y1 = y1 * FB_SCALE;
    int dx = X1 - X0, dy = Y1 - Y0;
    int sx = (dx >= 0) ? 1 : -1;
    int sy = (dy >= 0) ? 1 : -1;
    dx = (dx < 0) ? -dx : dx;
    dy = (dy < 0) ? -dy : dy;

    int steps = (dx > dy) ? dx : dy;
    if (steps == 0) {
        for (int j = 0; j < FB_SCALE; j++)
            for (int i = 0; i < FB_SCALE; i++) {
                int px = X0 + i, py = Y0 + j;
                if (px < 0 || py < 0) continue;
                if ((uint32_t)px >= g_w_phys || (uint32_t)py >= g_h_phys) continue;
                if (g_clip_on &&
                    (px < g_clip_x0 * FB_SCALE || px >= g_clip_x1 * FB_SCALE ||
                     py < g_clip_y0 * FB_SCALE || py >= g_clip_y1 * FB_SCALE)) continue;
                uint32_t *r = g_base + (uint32_t)py * g_stride_phys;
                r[px] = (alpha >= 255) ? color : mix_u32(color, r[px], alpha);
            }
        return;
    }

    for (int s = 0; s <= steps; s++) {
        int px = X0 + (dx ? (s * dx / steps) * sx : 0);
        int py = Y0 + (dy ? (s * dy / steps) * sy : 0);
        for (int j = 0; j < FB_SCALE; j++) {
            for (int i = 0; i < FB_SCALE; i++) {
                int fx = px + i, fy = py + j;
                if (fx < 0 || fy < 0) continue;
                if ((uint32_t)fx >= g_w_phys || (uint32_t)fy >= g_h_phys) continue;
                if (g_clip_on &&
                    (fx < g_clip_x0 * FB_SCALE || fx >= g_clip_x1 * FB_SCALE ||
                     fy < g_clip_y0 * FB_SCALE || fy >= g_clip_y1 * FB_SCALE)) continue;
                uint32_t *r = g_base + (uint32_t)fy * g_stride_phys;
                r[fx] = (alpha >= 255) ? color : mix_u32(color, r[fx], alpha);
            }
        }
    }
    g_dirty = 1;
}

static inline uint32_t blend_argb(uint32_t src, uint32_t dst) {
    uint32_t sa = (src >> 24) & 0xFF;
    if (sa == 0)   return dst;
    if (sa == 255) return src | 0xFF000000u;
    return mix_u32(src & 0x00FFFFFF, dst, sa);
}

void fb_blit_argb(int x, int y, int w, int h, const uint32_t *pixels) {
    if (!g_base || !pixels || w <= 0 || h <= 0) return;
    fb_mark_dirty(x, y, w, h);
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)g_w_log) x1 = (int)g_w_log;
    if (y1 > (int)g_h_log) y1 = (int)g_h_log;
    if (g_clip_on) {
        if (x0 < g_clip_x0) x0 = g_clip_x0;
        if (y0 < g_clip_y0) y0 = g_clip_y0;
        if (x1 > g_clip_x1) x1 = g_clip_x1;
        if (y1 > g_clip_y1) y1 = g_clip_y1;
    }
    if (x0 >= x1 || y0 >= y1) return;
    for (int py = y0; py < y1; py++) {
        const uint32_t *src_row = pixels + (uint64_t)(py - y) * w + (x0 - x);
        int fy0 = py * FB_SCALE;
        for (int j = 0; j < FB_SCALE; j++) {
            uint32_t *dst = g_base + (uint32_t)(fy0 + j) * g_stride_phys
                            + x0 * FB_SCALE;
            for (int i = 0; i < x1 - x0; i++) {
                uint32_t src = src_row[i];
                uint32_t c;
                if (((src >> 24) & 0xFF) == 0) c = dst[0];
                else                           c = blend_argb(src, dst[0]);
                for (int k = 0; k < FB_SCALE; k++) dst[k] = c;
                dst += FB_SCALE;
            }
        }
    }
    g_dirty = 1;
}

void fb_blit_argb_scaled(int x, int y, int dw, int dh,
                         int sw, int sh, const uint32_t *pixels) {
    if (!g_base || !pixels || dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    fb_mark_dirty(x, y, dw, dh);
    int x0 = x, y0 = y, x1 = x + dw, y1 = y + dh;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)g_w_log) x1 = (int)g_w_log;
    if (y1 > (int)g_h_log) y1 = (int)g_h_log;
    if (g_clip_on) {
        if (x0 < g_clip_x0) x0 = g_clip_x0;
        if (y0 < g_clip_y0) y0 = g_clip_y0;
        if (x1 > g_clip_x1) x1 = g_clip_x1;
        if (y1 > g_clip_y1) y1 = g_clip_y1;
    }
    if (x0 >= x1 || y0 >= y1) return;
    for (int py = y0; py < y1; py++) {
        const uint32_t *src_row = pixels + (uint64_t)((py - y) * sh / dh) * sw;
        int fy0 = py * FB_SCALE;
        for (int j = 0; j < FB_SCALE; j++) {
            uint32_t *dst = g_base + (uint32_t)(fy0 + j) * g_stride_phys
                            + x0 * FB_SCALE;
            for (int i = x0; i < x1; i++) {
                uint32_t src = src_row[(i - x) * sw / dw];
                uint32_t c;
                if (((src >> 24) & 0xFF) == 0) c = dst[0];
                else                           c = blend_argb(src, dst[0]);
                for (int k = 0; k < FB_SCALE; k++) dst[k] = c;
                dst += FB_SCALE;
            }
        }
    }
    g_dirty = 1;
}

void fb_blit_rgb(int x, int y, int w, int h, const uint32_t *pixels) {
    if (!g_base || !pixels || w <= 0 || h <= 0) return;
    fb_mark_dirty(x, y, w, h);
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)g_w_log) x1 = (int)g_w_log;
    if (y1 > (int)g_h_log) y1 = (int)g_h_log;
    if (g_clip_on) {
        if (x0 < g_clip_x0) x0 = g_clip_x0;
        if (y0 < g_clip_y0) y0 = g_clip_y0;
        if (x1 > g_clip_x1) x1 = g_clip_x1;
        if (y1 > g_clip_y1) y1 = g_clip_y1;
    }
    if (x0 >= x1 || y0 >= y1) return;
    int cols = x1 - x0;
    for (int yy = y0; yy < y1; yy++) {
        const uint32_t *src_row = pixels + (uint64_t)(yy - y) * w + (x0 - x);
        int py = yy * FB_SCALE;
        for (int j = 0; j < FB_SCALE; j++) {
            uint32_t *dst_row = g_base + (uint32_t)(py + j) * g_stride_phys;
            uint32_t *dst = dst_row + (x0 * FB_SCALE);
            for (int i = 0; i < cols; i++) {
                uint32_t c = src_row[i];
                for (int k = 0; k < FB_SCALE; k++) dst[k] = c;
                dst += FB_SCALE;
            }
        }
    }
    g_dirty = 1;
}

void fb_get_pixels(int x, int y, int w, int h, uint32_t *out) {
    if (!g_base || !out || w <= 0 || h <= 0) return;
    int px = x * FB_SCALE;
    int py = y * FB_SCALE;
    int pw = w * FB_SCALE;
    int ph = h * FB_SCALE;
    if (px < 0 || py < 0 || px + pw > (int)g_w_phys || py + ph > (int)g_h_phys) return;
    for (int j = 0; j < ph; j++) {
        uint32_t *src_row = g_base + (uint32_t)(py + j) * g_stride_phys + px;
        uint32_t *dst_row = out + (uint64_t)j * pw;
        for (int i = 0; i < pw; i++) dst_row[i] = src_row[i];
    }
}
void fb_put_pixels(int x, int y, int w, int h, const uint32_t *in) {
    if (!g_base || !in || w <= 0 || h <= 0) return;
    int px = x * FB_SCALE;
    int py = y * FB_SCALE;
    int pw = w * FB_SCALE;
    int ph = h * FB_SCALE;
    if (px < 0 || py < 0 || px + pw > (int)g_w_phys || py + ph > (int)g_h_phys) return;
    for (int j = 0; j < ph; j++) {
        uint32_t *dst_row = g_base + (uint32_t)(py + j) * g_stride_phys + px;
        const uint32_t *src_row = in + (uint64_t)j * pw;
        for (int i = 0; i < pw; i++) dst_row[i] = src_row[i];
    }
    fb_mark_dirty(x, y, w, h);
}

// Clip-safe raw pixel blit: copies the w*h logical pixels (w*FB_SCALE ×
// h*FB_SCALE physical, as captured by fb_get_pixels) to (x, y), clipping to the
// screen. Unlike fb_put_pixels — which refuses to write if *any* part is out of
// bounds and would make a window vanish at the screen edge — this writes the
// in-bounds portion, so a window dragged partially off-screen stays visible.
void fb_blit_pixels(int x, int y, int w, int h, const uint32_t *in) {
    if (!g_base || !in || w <= 0 || h <= 0) return;
    int px = x * FB_SCALE;
    int py = y * FB_SCALE;
    int pw = w * FB_SCALE;
    int ph = h * FB_SCALE;
    // Source window (in physical pixels) clipped to the screen.
    int sx0 = 0, sy0 = 0;
    int sx1 = pw, sy1 = ph;
    if (px < 0) sx0 = -px;
    if (py < 0) sy0 = -py;
    if (px + pw > (int)g_w_phys) sx1 = (int)g_w_phys - px;
    if (py + ph > (int)g_h_phys) sy1 = (int)g_h_phys - py;
    if (sx0 >= sx1 || sy0 >= sy1) return;
    for (int j = sy0; j < sy1; j++) {
        uint32_t *dst_row = g_base + (uint32_t)(py + j) * g_stride_phys + px;
        const uint32_t *src_row = in + (uint64_t)j * pw;
#if defined(__aarch64__)
        fb_copy_run_neon(dst_row + sx0, src_row + sx0, sx1 - sx0);
#else
        for (int i = sx0; i < sx1; i++) dst_row[i] = src_row[i];
#endif
    }
    // Mark the in-bounds logical portion dirty.
    fb_mark_dirty(x + sx0 / FB_SCALE, y + sy0 / FB_SCALE,
                  (sx1 - sx0) / FB_SCALE, (sy1 - sy0) / FB_SCALE);
}

void fb_flush(void) {
    if (!g_ready) return;
    // Publish the full frame to the external presenter even before it takes
    // ownership: its first copy must be a complete frame, not a torn one.
    damage_record(0, 0, (int)g_w_log, (int)g_h_log);
    if (g_external_present) {
        g_dirty = 0; g_nrects = 0;
        g_dmg_x0 = 0; g_dmg_y0 = 0; g_dmg_x1 = 0; g_dmg_y1 = 0;
        return;
    }
    if (gpu_flush()) {
        g_dirty = 0; g_nrects = 0;
        g_dmg_x0 = 0; g_dmg_y0 = 0; g_dmg_x1 = 0; g_dmg_y1 = 0;
    }
}
void fb_flush_dirty(void) {
    if (!g_ready || !g_dirty || g_nrects == 0) return;

    // Publish the damage to the external presenter before it is consumed by
    // the kernel's own flush path (if any). The union survives until the
    // compositor takes it, so a slow compositor still sees every change.
    {
        int bx = 0, by = 0, bw = 0, bh = 0;
        fb_damage_bbox(&bx, &by, &bw, &bh);
        if (bw > 0 && bh > 0)
            damage_record(bx, by, bx + bw, by + bh);
    }
    if (g_external_present) {
        g_dirty = 0; g_nrects = 0;
        g_dmg_x0 = 0; g_dmg_y0 = 0; g_dmg_x1 = 0; g_dmg_y1 = 0;
        return;
    }

    // Strict damage collapse: when the bounding box covers the whole screen a
    // single full-frame flush is cheaper than many partial transfers (QEMU's
    // partial virtio-gpu transfers are not perfectly handled, and a full-frame
    // flush is one request + one cache clean). This is the common case during a
    // full-screen redraw (wallpaper/backdrop), so it keeps the ring traffic low.
    if (fb_damage_fullscreen()) {
        if (gpu_flush()) {
            g_dirty = 0; g_nrects = 0;
            g_dmg_x0 = 0; g_dmg_y0 = 0; g_dmg_x1 = 0; g_dmg_y1 = 0;
        }
        return;
    }

    // Asynchronous partial flush: post each disjoint dirty rect to the ring
    // without blocking on gpud. A rect that could not be posted (gpud still
    // busy on a previous request) stays pending and is retried next frame; the
    // framebuffer is the source of truth, so a later flush always presents the
    // latest content. This is what keeps the GUI responsive: the GUI task never
    // spins waiting for the EL0 gpu driver to finish a virtio-gpu transfer.
    int keep = 0;
    for (int i = 0; i < g_nrects; i++) {
        fb_rect_t *r = &g_rects[i];
        int px = r->x0 * FB_SCALE;
        int py = r->y0 * FB_SCALE;
        int pw = (r->x1 - r->x0) * FB_SCALE;
        int ph = (r->y1 - r->y0) * FB_SCALE;
        if (pw > 0 && ph > 0 && gpu_flush_rect(px, py, pw, ph)) {
            // Posted; gpud presents the current content of this region.
            continue;
        }
        // Could not post (gpud busy or no ring): keep for next frame.
        if (keep != i) g_rects[keep] = g_rects[i];
        keep++;
    }
    g_nrects = keep;
    if (keep == 0) {
        g_dirty = 0;
        g_dmg_x0 = 0; g_dmg_y0 = 0; g_dmg_x1 = 0; g_dmg_y1 = 0;
    }
}