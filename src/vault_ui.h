// BrainixKernel — vault_ui.h
// BKOS Crypto Vault & Capabilities window.

#ifndef BRAINIX_VAULT_UI_H
#define BRAINIX_VAULT_UI_H

#include <stdint.h>

void vault_ui_init(void);
void vault_ui_draw_content(int cx, int cy, int cw, int ch);
// Returns 1 if the click was consumed (sidebar or target chip).
int  vault_ui_click(int x, int y, int cx, int cy, int cw, int ch);

#endif
