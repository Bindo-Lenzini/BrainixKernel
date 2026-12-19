// BrainixKernel — sysmon.h
// BKOS System Monitor window (telemetry: CPU/RAM, scheduler, zero-copy).

#ifndef BRAINIX_SYSMON_H
#define BRAINIX_SYSMON_H

#include <stdint.h>

void sysmon_init(void);
void sysmon_draw_content(int cx, int cy, int cw, int ch);
// Returns 1 if the click was consumed (tab switch).
int  sysmon_click(int x, int y, int cx, int cy, int cw, int ch);

#endif
