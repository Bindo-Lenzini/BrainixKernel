#ifndef BRAINIX_THEME_H
#define BRAINIX_THEME_H
#include <stdint.h>

typedef struct {
    uint32_t titlebar_top;
    uint32_t titlebar_bottom;
    uint32_t titlebar_inactive;
    uint32_t titlebar_text;
    uint32_t window_body;
    uint32_t window_border;
    uint32_t window_border_inactive;
    uint32_t resize_handle;
} theme_t;

extern theme_t g_theme;
void theme_init(void);
void theme_apply(void);

#endif
