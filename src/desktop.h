// BrainixKernel — desktop.h
#ifndef BRAINIX_DESKTOP_H
#define BRAINIX_DESKTOP_H

// Desktop grid: the five BKOS shortcuts from the reference layout in the first
// column (Root Filesystem, Crypto Vault, Network Shares, Initrd Mount, Trash)
// and the working tools in the second column.
#define DI_ROOTFS       0
#define DI_VAULT        1
#define DI_NETWORK      2
#define DI_INITRD       3
#define DI_TRASH        4
#define DI_TERMINAL     5
#define DI_FILES        6
#define DI_EDITOR       7
#define DI_PERSONALIZE  8
#define DI_COMPUTER     9
#define DI_COUNT       10

int  desktop_hit(int x, int y);

void desktop_select(int idx);
int  desktop_selected(void);
void desktop_clear_selection(void);

const char *desktop_label(int idx);

void desktop_draw(void);

#endif
