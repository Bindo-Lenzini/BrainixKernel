// BrainixKernel — ui.h
//
// Small vector widgets shared by the System Monitor and the Crypto Vault
// window: tabs, chips, progress bars, donuts, sparklines and number/byte
// formatting. Everything is integer-only (the kernel is built
// -mgeneral-regs-only) and drawn through the fb primitives, so it obeys the
// current clip and damage tracking.

#ifndef BRAINIX_UI_H
#define BRAINIX_UI_H

#include <stdint.h>

int  ui_text_w(const char *s);
void ui_text(int x, int y, const char *s, uint32_t fg, uint32_t bg);
void ui_text_small(int x, int y, const char *s, uint32_t fg, uint32_t bg);

// Chip: a rounded pill with small text. Returns its width.
int  ui_chip(int x, int y, const char *text, uint32_t bg, uint32_t fg);

// Tab header: label with an accent underline when active. Returns its width.
int  ui_tab(int x, int y, const char *label, int active, uint32_t accent,
            uint32_t fg, uint32_t dim);

void ui_progress(int x, int y, int w, int h, uint32_t pct,
                 uint32_t fill, uint32_t track);
// pct 0..100, clockwise from 12 o'clock.
void ui_donut(int cx, int cy, int r_out, int r_in, uint32_t pct,
              uint32_t fill, uint32_t track, uint32_t bg);
// Line chart of 0..100 values.
void ui_sparkline(int x, int y, int w, int h, const uint8_t *values, int count,
                  uint32_t color, uint32_t grid);

void ui_fmt_u64(uint64_t v, char *out, int max);
// "18.4 MB" style; binary units.
void ui_fmt_bytes(uint64_t bytes, char *out, int max);
// "52%" style.
void ui_fmt_pct(uint32_t pct, char *out, int max);

#endif // BRAINIX_UI_H
