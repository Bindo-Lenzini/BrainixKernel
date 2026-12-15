// BrainixKernel — startmenu.c
// Меню «Пуск» с живыми кнопками: 3D-иконки, hover, подписи, стрелки.

#include <stdint.h>
#include "startmenu.h"
#include "fb.h"
#include "wm.h"
#include "cpu.h"

extern void uart_puts(const char *s);

#define MENU_W 240
#define ITEM_H 48
#define HEADER_H 32
#define MENU_H (HEADER_H + STARTMENU_ITEM_COUNT * ITEM_H + 6)

#define MENU_X 8

// Ease-out open animation: the menu slides up from behind the dock over
// ANIM_MS, driven by CNTPCT_EL0 wall-clock (now_ms), so its speed is
// independent of the 60Hz GUI timer. Ease-out cubic: fast start, soft landing.
#define ANIM_MS 180

static uint64_t g_anim_start = 0;
static int      g_anim_active = 0;

static int menu_y(void) {
    int y = (int)fb_height() - WM_DOCK_H - 12 - MENU_H - 8;
    return y < 0 ? 0 : y;
}

static int g_open  = 0;
static int g_hover = -1;

static const char *g_labels[STARTMENU_ITEM_COUNT] = {
    "Shutdown",
    "Reboot",
    "Sleep",
    "Hibernate",
};

static const char *g_sub[STARTMENU_ITEM_COUNT] = {
    "power off",
    "restart",
    "low power",
    "to disk",
};

static const uint32_t g_icon_top[STARTMENU_ITEM_COUNT] = {
    0xFFFF7A72,   // яркая верхушка
    0xFFFFD050,
    0xFF6AB0FF,
    0xFFB878D8,
};

static const uint32_t g_icon_bot[STARTMENU_ITEM_COUNT] = {
    0xFFB03030,   // тёмный низ
    0xFFB08020,
    0xFF2A6088,
    0xFF5A2A70,
};

void startmenu_toggle(void) {
    g_open = !g_open;
    g_hover = -1;
    if (g_open) { g_anim_active = 1; g_anim_start = now_ms(); }
}
void startmenu_close(void)  { g_open = 0; g_hover = -1; g_anim_active = 0; }
int  startmenu_is_open(void) { return g_open; }

int startmenu_animating(void) {
    if (!g_open || !g_anim_active) return 0;
    return (now_ms() - g_anim_start) < ANIM_MS;
}

// Slide-up offset (in pixels) for the ease-out open animation: MENU_H at the
// start, 0 once finished. Integer ease-out cubic, no floating point (the
// kernel is built -mgeneral-regs-only).
static int menu_anim_offset(void) {
    uint64_t el = now_ms() - g_anim_start;
    if (el >= ANIM_MS) { g_anim_active = 0; return 0; }
    // t16 = elapsed / ANIM_MS in Q16, inv16 = (1 - t) in Q16.
    uint32_t t16 = (uint32_t)(el * 65536u / ANIM_MS);
    uint32_t inv16 = 65536u - t16;
    // offset = MENU_H * (1 - t)^3 = MENU_H * inv16^3 / 2^32  (Q16 result).
    uint32_t off16 = (uint32_t)(((uint64_t)inv16 * inv16 * inv16) >> 32);
    return (int)(((uint64_t)MENU_H * off16) >> 16);
}

void startmenu_bounds(int *x, int *y, int *w, int *h) {
    if (x) *x = MENU_X;
    if (y) *y = menu_y();
    if (w) *w = MENU_W;
    if (h) *h = MENU_H;
}

int startmenu_hit(int x, int y) {
    if (!g_open) return -1;
    if (x < MENU_X || x >= MENU_X + MENU_W) return -1;
    int top = menu_y() + HEADER_H;
    int bot = top + STARTMENU_ITEM_COUNT * ITEM_H;
    if (y < top || y >= bot) return -1;
    int idx = (y - top) / ITEM_H;
    if (idx < 0 || idx >= STARTMENU_ITEM_COUNT) return -1;
    return idx;
}

// Кружок с 3D-эффектом: верхняя половина светлее, нижняя темнее.
static void draw_circle_3d(int cx, int cy, int r, uint32_t top, uint32_t bot) {
    fb_fill_circle_aa(cx, cy, r + 1, 0xFF101010);
    fb_fill_circle_aa(cx, cy, r, bot);
    fb_fill_circle_aa(cx, cy - 2, r - 2, top);
    fb_fill_circle_aa(cx - r / 3, cy - r / 2, 2, 0xFFFFFFFF);
}

// Стрелка ">" справа.
static void draw_arrow(int x, int y, uint32_t col) {
    for (int i = 0; i < 5; i++) {
        fb_putpixel(x + i, y - i, col);
        fb_putpixel(x + i, y + i, col);
    }
    fb_fill_rect(x, y, 5, 1, col);
}

void startmenu_draw(int mx, int my) {
    if (!g_open) return;

    int y0 = menu_y() + menu_anim_offset();

    // Тень.
    fb_blend_rect(MENU_X + 4, y0 + 4, MENU_W, MENU_H, 0x000000, 64);
    fb_blend_rect(MENU_X + 2, y0 + 2, MENU_W, MENU_H, 0x000000, 128);

    // Тело.
    fb_fill_rect(MENU_X, y0, MENU_W, MENU_H, 0xFF142844);

    // Обводка.
    fb_fill_rect(MENU_X, y0, MENU_W, 1, 0xFF4A90E2);
    fb_fill_rect(MENU_X, y0 + MENU_H - 1, MENU_W, 1, 0xFF4A90E2);
    fb_fill_rect(MENU_X, y0, 1, MENU_H, 0xFF4A90E2);
    fb_fill_rect(MENU_X + MENU_W - 1, y0, 1, MENU_H, 0xFF4A90E2);

    // Заголовок.
    fb_fill_rect(MENU_X + 1, y0 + 1, MENU_W - 2, HEADER_H, 0xFF2C4A73);
    fb_draw_string_aa(MENU_X + 12, y0 + (HEADER_H - FB_GLYPH_H) / 2,
                      "Brainix", 0xFFF0F0F0, 0xFF2C4A73);
    fb_draw_string_aa(MENU_X + 76, y0 + (HEADER_H - FB_GLYPH_H) / 2,
                      "Menu", 0xFF7AB8FF, 0xFF2C4A73);
    fb_fill_rect(MENU_X + 1, y0 + HEADER_H - 1, MENU_W - 2, 1, 0xFF4A90E2);

    // Hover.
    g_hover = startmenu_hit(mx, my);

    for (int i = 0; i < STARTMENU_ITEM_COUNT; i++) {
        int iy = y0 + HEADER_H + i * ITEM_H;

        if (i == STARTMENU_ITEM_SLEEP) {
            fb_fill_rect(MENU_X + 12, iy, MENU_W - 24, 1, 0xFF0D1F33);
        }

        int is_hov = (i == g_hover);
        uint32_t bg;
        if (is_hov) {
            bg = 0xFF3A5A80;
            fb_fill_rect(MENU_X + 1, iy, MENU_W - 2, ITEM_H, bg);
            fb_fill_rect(MENU_X + 1, iy, 3, ITEM_H, 0xFF4A90E2);
        } else {
            bg = 0xFF142844;
        }

        // 3D-иконка.
        int ic_x = MENU_X + 28;
        int ic_y = iy + ITEM_H / 2;
        draw_circle_3d(ic_x, ic_y, 9, g_icon_top[i], g_icon_bot[i]);

        // Основной текст.
        uint32_t fg = is_hov ? 0xFFFFFFFF : 0xFFD8D8D8;
        fb_draw_string_aa(MENU_X + 52, iy + 8, g_labels[i], fg, bg);

        // Мелкая подпись ниже.
        uint32_t fg2 = is_hov ? 0xFFD0E5FF : 0xFF7A8A9A;
        fb_draw_string_small_aa(MENU_X + 52, iy + 26, g_sub[i], fg2, bg);

        // Стрелка при hover.
        if (is_hov) {
            draw_arrow(MENU_X + MENU_W - 24, iy + ITEM_H / 2, 0xFF7AB8FF);
        }
    }
}

// ---- Действия ----

void system_shutdown(void) {
    uart_puts("[power] shutdown requested\n");
    register uint64_t x0 __asm__("x0") = 0x84000008;
    __asm__ volatile("hvc #0" : "+r"(x0));
    for (;;) __asm__ volatile("wfe");
}

void system_reboot(void) {
    uart_puts("[power] reboot requested\n");
    register uint64_t x0 __asm__("x0") = 0x84000009;
    __asm__ volatile("hvc #0" : "+r"(x0));
    for (;;) __asm__ volatile("wfe");
}