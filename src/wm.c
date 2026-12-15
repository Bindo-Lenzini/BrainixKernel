// BrainixKernel — wm.c

#include <stdint.h>
#include "wm.h"
#include "fb.h"
#include "theme.h"
#include "cpu.h"

extern void uart_puts(const char *s);

// Ease-out window open reveal: the window "curtains" down from the title bar
// to full height over OPEN_MS, timed by CNTPCT_EL0 wall-clock (now_ms) so it
// is independent of the 60Hz GUI timer. Integer ease-out cubic only.
#define OPEN_MS 200

#define TITLEBAR_H WM_TITLEBAR_H
#define BORDER_W   2
#define RESIZE_SIZE 14
#define MIN_W      200
#define MIN_H      120
#define RADIUS     12
#define TITLE_R    8

#define CLR_BORDER      g_theme.window_border
#define CLR_BORDER_NF   g_theme.window_border_inactive
#define CLR_TITLE_TOP   g_theme.titlebar_top
#define CLR_TITLE_BOT   g_theme.titlebar_bottom
#define CLR_TITLE_NF    g_theme.titlebar_inactive
#define CLR_TITLE_FG    g_theme.titlebar_text
#define CLR_BODY        g_theme.window_body
#define CLR_HANDLE      g_theme.resize_handle


// ============================================================
// Тема интерфейса (определения здесь, чтобы не линковать theme.o)
// ============================================================
theme_t g_theme = {
    .titlebar_top          = 0xFF3B6FB8,
    .titlebar_bottom       = 0xFF1F3F6F,
    .titlebar_inactive     = 0xFF2A3F55,
    .titlebar_text         = 0xFFF0F0F0,
    .window_body           = 0xFF1A2E4A,
    .window_border         = 0xFF5AA0F0,
    .window_border_inactive= 0xFF3A5570,
    .resize_handle         = 0xFF7AB8FF,
};

extern void request_full_redraw(void);

void theme_init(void) { /* статическая инициализация выше */ }
void theme_apply(void) { request_full_redraw(); }

static wnd_t g_wnd[WM_MAX];
static int   g_count = 0;

static void str_copy_n(char *dst, const char *src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

void wm_init(void) {
    for (int i = 0; i < WM_MAX; i++) {
        g_wnd[i].type = WND_NONE;
        g_wnd[i].z = 0;
        g_wnd[i].visible = 0;
        g_wnd[i].focused = 0;
        g_wnd[i].minimized = 0;
        g_wnd[i].maximized = 0;
        g_wnd[i].saved_x = g_wnd[i].saved_y = 0;
        g_wnd[i].saved_w = g_wnd[i].saved_h = 0;
    }
    g_count = 0;
}

int wm_create(wnd_type_t type, int x, int y, int w, int h, const char *title) {
    if (g_count >= WM_MAX) return -1;
    // Clamp the requested geometry to the live screen so a window opened on a
    // display smaller than the layout assumes still has its title bar on
    // screen and stays reachable. On 1280x800 this is a no-op.
    int scr_w = (int)fb_width(), scr_h = (int)fb_height();
    if (w > scr_w) w = scr_w;
    if (h > scr_h - WM_TOPBAR_H) h = scr_h - WM_TOPBAR_H;
    if (w < MIN_W) w = MIN_W;
    if (h < MIN_H) h = MIN_H;
    if (x > scr_w - w) x = scr_w - w;
    if (y > scr_h - h) y = scr_h - h;
    if (x < 0) x = 0;
    if (y < WM_TOPBAR_H) y = WM_TOPBAR_H;
    int idx = g_count++;
    g_wnd[idx].type = type;
    g_wnd[idx].x = x; g_wnd[idx].y = y;
    g_wnd[idx].w = w; g_wnd[idx].h = h;
    g_wnd[idx].z = idx;
    g_wnd[idx].visible = 1;
    g_wnd[idx].minimized = 0;
    g_wnd[idx].maximized = 0;
    g_wnd[idx].focused = 0;
    g_wnd[idx].saved_x = x; g_wnd[idx].saved_y = y;
    g_wnd[idx].saved_w = w; g_wnd[idx].saved_h = h;
    str_copy_n(g_wnd[idx].title, title, 40);
    return idx;
}

void wm_show(int idx, int show) {
    if (idx < 0 || idx >= g_count) return;
    g_wnd[idx].visible = show;
    if (show) {
        g_wnd[idx].minimized = 0;
        // Start the ease-out open reveal. If the window was already fully open
        // (or opened long ago, e.g. at boot), the first draw clears open_ms and
        // shows it at full height immediately.
        g_wnd[idx].open_ms = now_ms();
    } else {
        g_wnd[idx].open_ms = 0;
    }
}

// Ease-out cubic reveal progress in Q16 (0..65536): fast start, soft landing.
static uint32_t ease_out_q16(uint64_t el, uint32_t dur_ms) {
    uint32_t t16 = (uint32_t)(el * 65536u / dur_ms);
    uint32_t inv16 = 65536u - t16;
    return 65536u - (uint32_t)(((uint64_t)inv16 * inv16 * inv16) >> 32);
}

int wm_animating(void) {
    for (int i = 0; i < g_count; i++) {
        if (!g_wnd[i].visible || !g_wnd[i].open_ms) continue;
        if ((now_ms() - g_wnd[i].open_ms) < OPEN_MS) return 1;
    }
    return 0;
}
void wm_set_title(int idx, const char *title) {
    if (idx < 0 || idx >= g_count) return;
    str_copy_n(g_wnd[idx].title, title, 40);
}
void wm_raise(int idx) {
    if (idx < 0 || idx >= g_count) return;
    for (int i = 0; i < g_count; i++) g_wnd[i].focused = 0;
    int my_z = g_wnd[idx].z;
    for (int i = 0; i < g_count; i++) {
        if (i == idx) continue;
        if (g_wnd[i].z > my_z) g_wnd[i].z--;
    }
    g_wnd[idx].z = g_count - 1;
    g_wnd[idx].focused = 1;
    g_wnd[idx].visible = 1;
    g_wnd[idx].minimized = 0;
}
wnd_t *wm_focused(void) {
    for (int i = 0; i < g_count; i++)
        if (g_wnd[i].focused && g_wnd[i].visible) return &g_wnd[i];
    return 0;
}
// Focus the topmost visible, non-minimized window without moving it in the
// z-order or un-minimizing anything. Used when the focused window is closed or
// minimized so keyboard focus passes to the window that remains on top.
void wm_focus_top(void) {
    int best_z = -1, best_i = -1;
    for (int i = 0; i < g_count; i++) {
        wnd_t *w = &g_wnd[i];
        if (!w->visible || w->minimized) continue;
        if (w->z > best_z) { best_z = w->z; best_i = i; }
    }
    for (int i = 0; i < g_count; i++) g_wnd[i].focused = 0;
    if (best_i >= 0) g_wnd[best_i].focused = 1;
}
wnd_t *wm_get(int idx) {
    if (idx < 0 || idx >= g_count) return 0;
    return &g_wnd[idx];
}
int wm_find_type(wnd_type_t type) {
    for (int i = 0; i < g_count; i++)
        if (g_wnd[i].type == type) return i;
    return -1;
}
int wm_find_type_visible(wnd_type_t type) {
    for (int i = 0; i < g_count; i++) {
        if (g_wnd[i].type != type) continue;
        if (g_wnd[i].visible || g_wnd[i].minimized) return i;
    }
    return -1;
}
int wm_is_minimized_any(wnd_type_t type) {
    for (int i = 0; i < g_count; i++)
        if (g_wnd[i].type == type && g_wnd[i].minimized && !g_wnd[i].visible)
            return 1;
    return 0;
}
void wm_set_size(int idx, int w, int h) {
    if (idx < 0 || idx >= g_count) return;
    wnd_t *win = &g_wnd[idx];
    if (win->maximized) return;
    int scr_w = (int)fb_width(), scr_h = (int)fb_height();
    // Keep the window's top-left corner on screen before computing the resize
    // ceiling; otherwise the ceiling goes negative for a window dragged past
    // the edge and the new size collapses to MIN_W/MIN_H at an off-screen x.
    if (win->x > scr_w - MIN_W) win->x = scr_w - MIN_W;
    if (win->x < 0) win->x = 0;
    if (win->y > scr_h - (TITLEBAR_H + 40)) win->y = scr_h - (TITLEBAR_H + 40);
    if (win->y < 0) win->y = 0;
    int max_w = scr_w - win->x;
    int max_h = scr_h - win->y - 2;
    if (w > max_w) w = max_w;
    if (h > max_h) h = max_h;
    if (w < MIN_W) w = MIN_W;
    if (h < MIN_H) h = MIN_H;
    if (h < TITLEBAR_H + 40) h = TITLEBAR_H + 40;
    win->w = w;
    win->h = h;
}
void wm_minimize(int idx) {
    if (idx < 0 || idx >= g_count) return;
    g_wnd[idx].visible = 0;
    g_wnd[idx].minimized = 1;
    g_wnd[idx].focused = 0;
}
void wm_maximize_toggle(int idx) {
    if (idx < 0 || idx >= g_count) return;
    wnd_t *w = &g_wnd[idx];
    if (!w->maximized) {
        w->saved_x = w->x; w->saved_y = w->y;
        w->saved_w = w->w; w->saved_h = w->h;
        int mh = (int)fb_height() - WM_TOPBAR_H - WM_DOCK_H - 12 - 8;
        if (mh < MIN_H) mh = MIN_H;
        w->x = 0; w->y = WM_TOPBAR_H;
        w->w = (int)fb_width();
        w->h = mh;
        w->maximized = 1;
    } else {
        // Restore the pre-maximize geometry, clamped in case the display
        // changed size while the window was maximized.
        w->x = w->saved_x; w->y = w->saved_y;
        w->w = w->saved_w; w->h = w->saved_h;
        w->maximized = 0;
        wm_set_size(idx, w->w, w->h);
    }
}

// ============================================================
// Мягкая тень окна: 6 слоёв с плавным затуханием.
// Каждый слой — кольцо в 2 px по краю окна, внутренняя часть
// (её всё равно закрашивает само окно) не трогается.
// ============================================================
static void draw_soft_shadow(int x, int y, int w, int h, int focused) {
    static const uint8_t depth[6] = { 20, 35, 55, 80, 110, 140 };
    // Unfocused окно — тень слабее (визуально «выше в воздухе» focused).
    uint32_t base = focused ? 255 : 200;

    for (int i = 0; i < 6; i++) {
        int off = 12 - i * 2;
        uint32_t f = (uint32_t)(255 - (int)((depth[i] * base) / 255));
        fb_darken_rect(x + off, y + off, w, 2, f);
        fb_darken_rect(x + off, y + off + h - 2, w, 2, f);
        fb_darken_rect(x + off, y + off + 2, 2, h - 4, f);
        fb_darken_rect(x + off + w - 2, y + off + 2, 2, h - 4, f);
    }
}

static void draw_resize_handle(wnd_t *w) {
    if (w->maximized) return;
    int hx = w->x + w->w - RESIZE_SIZE;
    int hy = w->y + w->h - RESIZE_SIZE;
    uint32_t hcol = w->focused ? CLR_HANDLE : 0xFF6A7A8A;
    for (int i = 0; i < 3; i++) {
        int off = 2 + i * 4;
        for (int j = 0; j < 4; j++)
            fb_putpixel(hx + RESIZE_SIZE - 1 - off - j,
                        hy + RESIZE_SIZE - 1 - j, hcol);
    }
}

static void draw_window_frame(wnd_t *w) {
    uint32_t bcol = w->focused ? CLR_BORDER : CLR_BORDER_NF;

    draw_soft_shadow(w->x, w->y, w->w, w->h, w->focused);

    fb_fill_round_rect_aa(w->x, w->y, w->w, w->h, RADIUS, bcol);

    int bx = w->x + BORDER_W;
    int by = w->y + BORDER_W;
    int bw = w->w - 2*BORDER_W;
    int bh = w->h - 2*BORDER_W;

    if (w->focused) {
        fb_fill_round_rect_top_v_grad_aa(bx, by, bw, TITLEBAR_H, TITLE_R,
                                         CLR_TITLE_TOP, CLR_TITLE_BOT);
        // Верхний блик
        fb_blend_rect(bx + TITLE_R, by, bw - 2*TITLE_R, 1, 0xFFFFFFFF, 50);
    } else {
        fb_fill_round_rect_top_aa(bx, by, bw, TITLEBAR_H, TITLE_R, CLR_TITLE_NF);
    }

    fb_fill_round_rect_bot_aa(bx, by + TITLEBAR_H,
                              bw, bh - TITLEBAR_H,
                              TITLE_R, CLR_BODY);

    int title_w = w->w - 24 - 3 * 16;
    if (title_w < FB_GLYPH_W) title_w = FB_GLYPH_W;
    fb_draw_string_aa_clip(w->x + 12, w->y + 6, w->title,
                           CLR_TITLE_FG, 0, title_w);

    int by_ = w->y + 10;
    int cx_close = w->x + w->w - 20;
    int cx_min   = cx_close - 16;
    int cx_max   = cx_close - 32;

    fb_fill_circle_aa(cx_close + 5, by_ + 5, 5, 0xFFFF5F57);
    fb_fill_circle_aa(cx_min   + 5, by_ + 5, 5, 0xFFFFBD2E);
    fb_fill_circle_aa(cx_max   + 5, by_ + 5, 5, 0xFF28C840);
}

static int z_order_next(int prev_z, int *out_idx) {
    int best_z = 1000;
    int best_i = -1;
    for (int i = 0; i < g_count; i++) {
        if (!g_wnd[i].visible) continue;
        if (g_wnd[i].z <= prev_z) continue;
        if (g_wnd[i].z < best_z) { best_z = g_wnd[i].z; best_i = i; }
    }
    *out_idx = best_i;
    return best_z;
}

// When a backing-store drag is active, the dragged window's content is skipped
// during wm_draw_all (it is blitted from the cache afterwards); its frame and
// soft shadow are still drawn so they follow the window. Set to -1 to restore
// normal content drawing.
static int g_skip_content_idx = -1;
void wm_set_skip_content(int idx) { g_skip_content_idx = idx; }

void wm_draw_all(wm_draw_content_fn draw_content) {
    int prev_z = -1, idx = -1;
    for (int k = 0; k < g_count; k++) {
        int z = z_order_next(prev_z, &idx);
        if (idx < 0) return;
        prev_z = z;
        wnd_t *w = &g_wnd[idx];
        if (!w->visible) continue;
        // Ease-out curtain reveal on open: draw the window clipped to an
        // animated height that grows from the title bar to the full height.
        // Once the animation finishes (or for windows opened long ago, e.g.
        // at boot), open_ms is cleared and the window draws at full height.
        int reveal_h = w->h;
        if (w->open_ms) {
            uint64_t el = now_ms() - w->open_ms;
            if (el >= OPEN_MS) w->open_ms = 0;
            else {
                uint32_t e16 = ease_out_q16(el, OPEN_MS);
                reveal_h = (int)(((uint64_t)w->h * e16) >> 16);
                if (reveal_h < 1) reveal_h = 1;
            }
        }
        int reveal = (reveal_h < w->h);
        if (reveal) fb_push_clip(w->x, w->y, w->w, reveal_h);
        draw_window_frame(w);
        int cx = w->x + 4;
        int cy = w->y + TITLEBAR_H + 4;
        int cw = w->w - 8;
        int ch = w->h - TITLEBAR_H - 8;
        if (draw_content && idx != g_skip_content_idx)
            draw_content(w->type, cx, cy, cw, ch);
        draw_resize_handle(w);
        if (reveal) fb_pop_clip();
    }
}

int wm_hit_test(int x, int y) {
    int best_z = -1, best_i = -1;
    for (int i = 0; i < g_count; i++) {
        wnd_t *w = &g_wnd[i];
        if (!w->visible || w->minimized) continue;
        if (x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h)
            if (w->z > best_z) { best_z = w->z; best_i = i; }
    }
    return best_i;
}
int wm_hit_title(int x, int y) {
    int i = wm_hit_test(x, y);
    if (i < 0) return -1;
    wnd_t *w = &g_wnd[i];
    if (y >= w->y && y < w->y + TITLEBAR_H) return i;
    return -1;
}
int wm_hit_close(int x, int y) {
    int i = wm_hit_title(x, y);
    if (i < 0) return -1;
    wnd_t *w = &g_wnd[i];
    int bx = w->x + w->w - 20, by = w->y + 10;
    if (x >= bx && x < bx + 10 && y >= by && y < by + 10) return i;
    return -1;
}
int wm_hit_minimize(int x, int y) {
    int i = wm_hit_title(x, y);
    if (i < 0) return -1;
    wnd_t *w = &g_wnd[i];
    int bx = w->x + w->w - 20 - 16, by = w->y + 10;
    if (x >= bx && x < bx + 10 && y >= by && y < by + 10) return i;
    return -1;
}
int wm_hit_maximize(int x, int y) {
    int i = wm_hit_title(x, y);
    if (i < 0) return -1;
    wnd_t *w = &g_wnd[i];
    int bx = w->x + w->w - 20 - 32, by = w->y + 10;
    if (x >= bx && x < bx + 10 && y >= by && y < by + 10) return i;
    return -1;
}
int wm_hit_resize(int x, int y) {
    int best_z = -1, best_i = -1;
    for (int i = 0; i < g_count; i++) {
        wnd_t *w = &g_wnd[i];
        if (!w->visible || w->minimized || w->maximized) continue;
        int rx = w->x + w->w - RESIZE_SIZE;
        int ry = w->y + w->h - RESIZE_SIZE;
        if (x >= rx && x < w->x + w->w && y >= ry && y < w->y + w->h)
            if (w->z > best_z) { best_z = w->z; best_i = i; }
    }
    return best_i;
}
int wm_hit_content(int x, int y) {
    int i = wm_hit_test(x, y);
    if (i < 0) return -1;
    wnd_t *w = &g_wnd[i];
    int cx = w->x + 4;
    int cy = w->y + TITLEBAR_H + 4;
    int cw = w->w - 8;
    int ch = w->h - TITLEBAR_H - 8;
    if (x >= cx && x < cx + cw && y >= cy && y < cy + ch) return i;
    return -1;
}