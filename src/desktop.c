// BrainixKernel — desktop.c
// Две колонки иконок 48×48: пять ярлыков BKOS и рабочие инструменты.

#include <stdint.h>
#include "desktop.h"
#include "fb.h"
#include "icons.h"
#include "ttf.h"

#define FIRST_X   8
#define FIRST_Y   68
#define COL_W     120
#define ROWS      5
#define ICON_CELL 112
#define GAP_Y     4

static int g_selected = -1;

static const char *g_labels[DI_COUNT] = {
    "Root Filesystem",
    "Crypto Vault",
    "Network Shares",
    "Initrd Mount",
    "Trash",
    "Terminal",
    "Files",
    "Editor",
    "Personalize",
    "Computer",
};

static int icon_col(int idx) { return idx / ROWS; }
static int icon_row(int idx) { return idx % ROWS; }
static int icon_x(int idx) { return FIRST_X + icon_col(idx) * COL_W; }
static int icon_y(int idx) { return FIRST_Y + icon_row(idx) * (ICON_CELL + GAP_Y); }

int desktop_hit(int x, int y) {
    for (int i = 0; i < DI_COUNT; i++) {
        int ix = icon_x(i);
        int iy = icon_y(i);
        if (x >= ix && x < ix + ICON_CELL &&
            y >= iy && y < iy + ICON_CELL) return i;
    }
    return -1;
}

void desktop_select(int idx) { g_selected = idx; }
int  desktop_selected(void) { return g_selected; }
void desktop_clear_selection(void) { g_selected = -1; }

const char *desktop_label(int idx) {
    if (idx < 0 || idx >= DI_COUNT) return "";
    return g_labels[idx];
}

static int str_len(const char *s) { int n = 0; while (s[n]) n++; return n; }

// Width of a label in the small UI font. The proportional TTF is not 8 px per
// glyph, so measuring with str_len * FB_GLYPH_W underestimates and the clip
// then ellipsises labels that actually fit.
static int small_w(const char *s) {
    if (ttf_available()) return ttf_text_width(s, 1);
    return str_len(s) * FB_GLYPH_W;
}

static void draw_icon_at(int idx, int ix, int iy) {
    int sel = (idx == g_selected);

    if (sel) {
        fb_blend_round_rect_aa(ix + 4, iy + 2, ICON_CELL - 8, ICON_CELL - 4,
                               12, 0xFF4A90E2, 200);
        fb_blend_round_rect_aa(ix + 5, iy + 3, ICON_CELL - 10, ICON_CELL - 6,
                               11, 0xFF4A90E2, 70);
    }

    int icon_x_ = ix + (ICON_CELL - ICON_SIZE) / 2;
    int icon_y_ = iy + 4;

    switch (idx) {
        case DI_ROOTFS:      icon_draw_files   (icon_x_, icon_y_, sel); break;
        case DI_VAULT:       icon_draw_vault   (icon_x_, icon_y_, sel); break;
        case DI_NETWORK:     icon_draw_network (icon_x_, icon_y_, sel); break;
        case DI_INITRD:      icon_draw_initrd  (icon_x_, icon_y_, sel); break;
        case DI_TRASH:       icon_draw_recycle (icon_x_, icon_y_, sel); break;
        case DI_TERMINAL:    icon_draw_ksh     (icon_x_, icon_y_, sel); break;
        case DI_FILES:       icon_draw_files   (icon_x_, icon_y_, sel); break;
        case DI_EDITOR:      icon_draw_editor  (icon_x_, icon_y_, sel); break;
        case DI_PERSONALIZE: icon_draw_settings(icon_x_, icon_y_, sel); break;
        case DI_COMPUTER:    icon_draw_computer(icon_x_, icon_y_, sel); break;
    }

    // Подпись: одна строка, а если не влезает — две (по первому пробелу).
    const char *lbl = g_labels[idx];
    int max_lw = ICON_CELL - 2;
    int lw = small_w(lbl);
    int ly = iy + ICON_CELL - 26;

    if (lw > max_lw - 24) {
        int sp = -1;
        for (int i = 0; lbl[i]; i++) if (lbl[i] == ' ') { sp = i; break; }
        if (sp > 0) {
            char line1[24];
            int n = sp < 23 ? sp : 23;
            for (int i = 0; i < n; i++) line1[i] = lbl[i];
            line1[n] = 0;
            const char *line2 = lbl + sp + 1;
            int w1 = small_w(line1);
            int w2 = small_w(line2);
            int bw1 = w1 < max_lw ? w1 : max_lw;
            int bw2 = w2 < max_lw ? w2 : max_lw;
            int x1 = ix + (ICON_CELL - bw1) / 2;
            int x2 = ix + (ICON_CELL - bw2) / 2;
            fb_blend_round_rect_aa(x1 - 5, ly - 2, bw1 + 10, FB_SMALL_H + 4, 7,
                                   sel ? 0xFF4A90E2 : 0xFF000000,
                                   sel ? 200 : 120);
            fb_draw_string_small_aa_clip(x1, ly, line1, 0xFFFFFFFF, 0, max_lw);
            fb_blend_round_rect_aa(x2 - 5, ly + FB_SMALL_H + 1, bw2 + 10,
                                   FB_SMALL_H + 4, 7,
                                   sel ? 0xFF4A90E2 : 0xFF000000,
                                   sel ? 200 : 120);
            fb_draw_string_small_aa_clip(x2, ly + FB_SMALL_H + 3, line2,
                                         0xFFFFFFFF, 0, max_lw);
            return;
        }
    }

    int bw = lw < max_lw ? lw : max_lw;
    int lx = ix + (ICON_CELL - bw) / 2;

    fb_blend_round_rect_aa(lx - 6, ly - 3, bw + 12, FB_SMALL_H + 6, 8,
                           sel ? 0xFF4A90E2 : 0xFF000000,
                           sel ? 200 : 120);
    fb_draw_string_small_aa_clip(lx + 1, ly + 1, lbl, 0xFF000000, 0, max_lw);
    fb_draw_string_small_aa_clip(lx, ly, lbl, 0xFFFFFFFF, 0, max_lw);
}

void desktop_draw(void) {
    for (int i = 0; i < DI_COUNT; i++) {
        draw_icon_at(i, icon_x(i), icon_y(i));
    }
}
