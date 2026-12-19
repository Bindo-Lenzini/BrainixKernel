// BrainixKernel — ui.c
// Shared integer-only vector widgets for the desktop windows.

#include <stdint.h>
#include "ui.h"
#include "fb.h"

int ui_text_w(const char *s) { return fb_text_width(s); }

void ui_text(int x, int y, const char *s, uint32_t fg, uint32_t bg) {
    fb_draw_string_aa(x, y, s, fg, bg);
}

void ui_text_small(int x, int y, const char *s, uint32_t fg, uint32_t bg) {
    fb_draw_string_small_aa(x, y, s, fg, bg);
}

int ui_chip(int x, int y, const char *text, uint32_t bg, uint32_t fg) {
    int w = ui_text_w(text) + 12;
    int h = FB_SMALL_H + 2;
    fb_blend_round_rect_aa(x, y, w, h, 5, bg, 235);
    ui_text_small(x + 6, y + 1, text, fg, 0);
    return w;
}

int ui_tab(int x, int y, const char *label, int active, uint32_t accent,
           uint32_t fg, uint32_t dim) {
    int w = ui_text_w(label);
    ui_text(x, y, label, active ? fg : dim, 0);
    if (active) fb_blend_round_rect_aa(x, y + FB_GLYPH_H - 1, w, 2, 1,
                                       accent, 255);
    return w;
}

void ui_progress(int x, int y, int w, int h, uint32_t pct,
                 uint32_t fill, uint32_t track) {
    if (w <= 0 || h <= 0) return;
    if (pct > 100) pct = 100;
    fb_fill_round_rect_aa(x, y, w, h, h / 2, track);
    int fw = (int)(((uint64_t)w * pct) / 100);
    if (fw > 0) fb_fill_round_rect_aa(x, y, fw < h ? h : fw, h, h / 2, fill);
}

// Bhaskara approximation, same as about.c: sin(deg) * 1000 for 0..360.
static int isin(int deg) {
    deg %= 360;
    if (deg < 0) deg += 360;
    int sign = 1;
    if (deg > 180) { deg -= 180; sign = -1; }
    int num = 4 * deg * (180 - deg);
    int den = 40500 - deg * (180 - deg);
    if (den == 0) return sign * 1000;
    return sign * (num * 1000 / den);
}
static int icos(int deg) { return isin(deg + 90); }

void ui_donut(int cx, int cy, int r_out, int r_in, uint32_t pct,
              uint32_t fill, uint32_t track, uint32_t bg) {
    if (pct > 100) pct = 100;
    if (r_out <= r_in) return;
    for (int y = -r_out; y <= r_out; y++) {
        for (int x = -r_out; x <= r_out; x++) {
            int d2 = x * x + y * y;
            if (d2 > r_out * r_out) continue;
            if (d2 < r_in * r_in) {
                if (bg) fb_putpixel(cx + x, cy + y, bg);
                continue;
            }
            fb_putpixel(cx + x, cy + y, track);
        }
    }
    int deg_end = (int)(pct * 360u / 100u);
    for (int deg = 0; deg < deg_end; deg++) {
        int dx = isin(deg);
        int dy = -icos(deg);
        for (int r = r_in; r <= r_out; r++) {
            int px = cx + dx * r / 1000;
            int py = cy + dy * r / 1000;
            fb_putpixel(px, py, fill);
        }
    }
}

void ui_sparkline(int x, int y, int w, int h, const uint8_t *values, int count,
                  uint32_t color, uint32_t grid) {
    if (w <= 0 || h <= 0) return;
    if (grid) {
        for (int i = 1; i < 4; i++)
            fb_blend_rect(x, y + h * i / 4, w, 1, grid, 90);
    }
    if (!values || count <= 0) return;
    int n = count;
    if (n > w) n = w;                       // sample stride below
    int prev_x = x, prev_y = y + h - 1;
    for (int i = 0; i < n; i++) {
        int idx = (count - n) + i;
        int v = values[idx];
        if (v > 100) v = 100;
        int px = x + (w > 1 ? i * (w - 1) / (n > 1 ? n - 1 : 1) : 0);
        int py = y + h - 1 - v * (h - 1) / 100;
        // Faint area under the curve keeps a flat/near-100% line visible.
        fb_blend_rect(px, py + 1, 1, y + h - py - 1, color, 28);
        if (i) fb_draw_line_aa(prev_x, prev_y, px, py, color, 230);
        prev_x = px;
        prev_y = py;
    }
}

void ui_fmt_u64(uint64_t v, char *out, int max) {
    char tmp[24]; int t = 0;
    if (v == 0) tmp[t++] = '0';
    while (v) { tmp[t++] = (char)('0' + (v % 10)); v /= 10; }
    int i = 0;
    while (t > 0 && i < max - 1) out[i++] = tmp[--t];
    out[i] = 0;
}

void ui_fmt_bytes(uint64_t bytes, char *out, int max) {
    static const char *units[] = { "B", "KB", "MB", "GB" };
    uint64_t v = bytes;
    int u = 0;
    while (v >= 1024 && u < 3) { v /= 1024; u++; }
    char num[24];
    if (u == 0) {
        ui_fmt_u64(v, num, sizeof(num));
    } else {
        uint64_t tenth = (bytes * 10 / (u == 1 ? 1024 : u == 2
                        ? 1024 * 1024 : 1024ULL * 1024 * 1024)) % 10;
        ui_fmt_u64(v, num, sizeof(num));
        int L = 0; while (num[L]) L++;
        if (L + 3 < (int)sizeof(num)) {
            num[L++] = '.';
            num[L++] = (char)('0' + tenth);
            num[L] = 0;
        }
    }
    int i = 0;
    for (int j = 0; num[j] && i < max - 4; j++) out[i++] = num[j];
    out[i++] = ' ';
    out[i++] = units[u][0];
    if (units[u][1]) out[i++] = units[u][1];
    out[i] = 0;
}

void ui_fmt_pct(uint32_t pct, char *out, int max) {
    char num[8];
    ui_fmt_u64(pct > 100 ? 100 : pct, num, sizeof(num));
    int i = 0;
    for (int j = 0; num[j] && i < max - 2; j++) out[i++] = num[j];
    out[i++] = '%';
    out[i] = 0;
}
