// BrainixKernel — wm.h
#ifndef BRAINIX_WM_H
#define BRAINIX_WM_H

#include <stdint.h>

#define WM_TITLEBAR_H      32
#define WM_FRAME_PAD       4
#define WM_CONTENT_BOTTOM  8
#define WM_TOPBAR_H        52
#define WM_DOCK_H          64

#define WM_MAX 8

typedef enum {
    WND_NONE = 0,
    WND_KSH,
    WND_EDITOR,
    WND_FILES,
    WND_PERSONALIZE,
    WND_ABOUT,
    WND_VNC,
    WND_SYSMON,
    WND_VAULT,
} wnd_type_t;

typedef struct {
    wnd_type_t  type;
    int         x, y, w, h;
    int         z;
    int         visible;
    int         minimized;
    int         focused;
    int         maximized;
    int         saved_x, saved_y, saved_w, saved_h;
    // CNTPCT wall-clock (ms, now_ms) when the window's open animation started.
    // 0 = not animating (window already fully open). Used for the ease-out
    // curtain reveal; cleared once the animation finishes.
    uint64_t    open_ms;
    char        title[40];
} wnd_t;

void wm_init(void);
int  wm_create(wnd_type_t type, int x, int y, int w, int h, const char *title);
void wm_show(int idx, int show);
void wm_raise(int idx);
wnd_t *wm_focused(void);
void wm_focus_top(void);
wnd_t *wm_get(int idx);
int  wm_find_type(wnd_type_t type);
int  wm_find_type_visible(wnd_type_t type);

int  wm_hit_test(int x, int y);
int  wm_hit_title(int x, int y);
int  wm_hit_close(int x, int y);
int  wm_hit_maximize(int x, int y);
int  wm_hit_minimize(int x, int y);
int  wm_hit_resize(int x, int y);
int  wm_hit_content(int x, int y);

// Non-zero while any visible window's ease-out open reveal (curtain) is still
// running. The GUI redraws each frame while set, so the animation is visible
// without input.
int  wm_animating(void);

void wm_set_size(int idx, int w, int h);
void wm_minimize(int idx);
void wm_maximize_toggle(int idx);
int  wm_is_minimized_any(wnd_type_t type);

typedef void (*wm_draw_content_fn)(wnd_type_t type, int cx, int cy, int cw, int ch);
void wm_draw_all(wm_draw_content_fn draw_content);
void wm_set_skip_content(int idx);   // -1 draws all content

void wm_set_title(int idx, const char *title);

#endif