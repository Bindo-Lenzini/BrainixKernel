#include "version.h"
#include "protosw.h"
#include "vnc.h"

// BrainixKernel — kernel.c
// B3: ELF-загрузка user-программ.

#include <stdint.h>
#include "physmem.h"
#include "heap.h"
#include "dtb.h"
#include "task.h"
#include "sched.h"
#include "syscall.h"
#include "gpu.h"
#include "fb.h"
#include "input.h"
#include "win.h"
#include "initrd.h"
#include "ksh.h"
#include "blk.h"
#include "bkfs.h"
#include "editor.h"
#include "wm.h"
#include "theme.h"
#include "icons.h"
#include "files.h"
#include "startmenu.h"
#include "ttf.h"
#include "rtc.h"
#include "wallpaper.h"
#include "desktop.h"
#include "personalize.h"
#include "about.h"
#include "sysmon.h"
#include "vault_ui.h"
#include "sysinfo.h"
#include "ui.h"
#include "backdrop.h"
#include "virtio_net.h"
#include "net.h"
#include "arp.h"
#include "dhcp.h"
#include "sha256.h"
#include "icmp.h"
#include "mmu.h"
#include "elf.h"
#include "uaccess.h"
#include "ipc.h"
#include "smp.h"
#include "pac.h"
#include "cpu.h"
#include "spinlock.h"
#include "service.h"
#include "random.h"
#include "cryptovault.h"
#include "sbuf.h"
#include "ipc_ring.h"
#include "dev.h"
#include "smmu.h"

static inline void dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void isb(void)    { __asm__ volatile("isb"    ::: "memory"); }

#define UART0_BASE   (0x09000000ULL + KERNEL_VA_OFFSET)
#define UART0_DR     ((volatile uint32_t *)(UART0_BASE + 0x00))
#define UART0_FR     ((volatile uint32_t *)(UART0_BASE + 0x18))
#define UART0_IMSC   ((volatile uint32_t *)(UART0_BASE + 0x38))
#define UART0_ICR    ((volatile uint32_t *)(UART0_BASE + 0x44))

#define UART_FR_TXFF (1u << 5)
#define UART_FR_RXFE (1u << 4)
#define UART_RXIM    (1u << 4)
#define UART_RTIM    (1u << 6)
#define UART_RXIC    (1u << 4)
#define UART_RTIC    (1u << 6)
#define UART_IRQ     33

static spinlock_t uart_tx_lock = SPINLOCK_INIT;

static void uart_putc_unlocked(char c) {
    while (*UART0_FR & UART_FR_TXFF) {}
    *UART0_DR = (uint32_t)c;
}

static void uart_puts_unlocked(const char *s) {
    while (*s) uart_putc_unlocked(*s++);
}

void uart_putc(char c) {
    spinlock_irq_state_t irq_state =
        spinlock_lock_irqsave(&uart_tx_lock);
    uart_putc_unlocked(c);
    spinlock_unlock_irqrestore(&uart_tx_lock, irq_state);
}

void uart_puts(const char *s) {
    spinlock_irq_state_t irq_state =
        spinlock_lock_irqsave(&uart_tx_lock);
    uart_puts_unlocked(s);
    spinlock_unlock_irqrestore(&uart_tx_lock, irq_state);
}

// Write `len` bytes of a driver log message as one atomic UART transaction (a
// single lock hold), so a device-driver dev_log line can never interleave with
// a concurrent kernel uart_puts and corrupt the exact marker strings the smoke
// test searches for.
void uart_write(const char *s, uint64_t len) {
    spinlock_irq_state_t irq_state =
        spinlock_lock_irqsave(&uart_tx_lock);
    for (uint64_t i = 0; i < len; i++) uart_putc_unlocked(s[i]);
    spinlock_unlock_irqrestore(&uart_tx_lock, irq_state);
}

void uart_puthex(uint64_t v) {
    static const char hex[] = "0123456789ABCDEF";
    spinlock_irq_state_t irq_state =
        spinlock_lock_irqsave(&uart_tx_lock);
    uart_puts_unlocked("0x");
    for (int i = 60; i >= 0; i -= 4)
        uart_putc_unlocked(hex[(v >> (uint64_t)i) & 0xF]);
    spinlock_unlock_irqrestore(&uart_tx_lock, irq_state);
}

void uart_putu(uint64_t v) {
    char buf[24]; int i = 23; buf[i--] = '\0';
    if (v == 0) buf[i--] = '0';
    while (v) { buf[i--] = (char)('0' + (v % 10)); v /= 10; }
    spinlock_irq_state_t irq_state =
        spinlock_lock_irqsave(&uart_tx_lock);
    uart_puts_unlocked(&buf[i + 1]);
    spinlock_unlock_irqrestore(&uart_tx_lock, irq_state);
}

#define RX_BUF_SIZE 256
static uint8_t rx_buf[RX_BUF_SIZE];
static uint32_t rx_head = 0;
static uint32_t rx_tail = 0;
static spinlock_t uart_rx_lock = SPINLOCK_INIT;

// The UART interrupt produces bytes; the console task may consume on any CPU.
static void rx_push_unlocked(uint8_t b) {
    uint32_t next = (rx_head + 1) % RX_BUF_SIZE;
    if (next != rx_tail) {
        rx_buf[rx_head] = b;
        rx_head = next;
    }
}

int uart_rx_pop(uint8_t *out) {
    if (!out) return 0;
    spinlock_irq_state_t irq_state =
        spinlock_lock_irqsave(&uart_rx_lock);
    if (rx_head == rx_tail) {
        spinlock_unlock_irqrestore(&uart_rx_lock, irq_state);
        return 0;
    }
    *out = rx_buf[rx_tail];
    rx_tail = (rx_tail + 1) % RX_BUF_SIZE;
    spinlock_unlock_irqrestore(&uart_rx_lock, irq_state);
    return 1;
}

// Returns non-zero if at least one RX byte was drained into the software ring.
// The whole drain is serialized under uart_rx_lock: the UART receive interrupt
// (CPU0) and the timer safety-net drain (any CPU) can run concurrently on
// different cores, and an unserialized FR-check/DR-read sequence could read an
// empty FIFO and push a garbage byte into the software ring.
static int uart_drain_rx(void) {
    int drained = 0;
    spinlock_irq_state_t irq_state = spinlock_lock_irqsave(&uart_rx_lock);
    while (!(*UART0_FR & UART_FR_RXFE)) {
        uint8_t b = (uint8_t)(*UART0_DR & 0xFF);
        rx_push_unlocked(b);
        drained = 1;
    }
    spinlock_unlock_irqrestore(&uart_rx_lock, irq_state);
    return drained;
}
static void uart_init_rx(void) { *UART0_IMSC = UART_RXIM | UART_RTIM; dsb_sy(); }
void panic(const char *msg) {
    uart_puts("\n[panic] "); uart_puts(msg); uart_puts("\n");
    for (;;) __asm__ volatile("wfe");
}

static int uaccess_range_selftest(void) {
    uint8_t byte = 0x5A;
    const void *kernel_va = (const void *)(uintptr_t)KERNEL_VA_OFFSET;
    void *kernel_dst = (void *)(uintptr_t)KERNEL_VA_OFFSET;
    const void *overflowing_user_range =
        (const void *)(uintptr_t)(USER_VA_LIMIT - 1);

    return copy_from_user(&byte, kernel_va, 1) == -1 &&
           copy_to_user(kernel_dst, &byte, 1) == -1 &&
           copy_from_user(&byte, overflowing_user_range, 2) == -1 &&
           byte == 0x5A;
}

#define GICD_BASE   (0x08000000ULL + KERNEL_VA_OFFSET)
#define GICC_BASE   (0x08010000ULL + KERNEL_VA_OFFSET)
#define GICD_CTLR          ((volatile uint32_t *)(GICD_BASE + 0x000))
#define GICD_ISENABLER(n)  ((volatile uint32_t *)(GICD_BASE + 0x100 + 4*(n)))
#define GICD_ITARGETSR(irq) ((volatile uint8_t *)(GICD_BASE + 0x800 + (irq)))
#define GICC_CTLR          ((volatile uint32_t *)(GICC_BASE + 0x000))
#define GICC_PMR           ((volatile uint32_t *)(GICC_BASE + 0x004))
#define GICC_IAR           ((volatile uint32_t *)(GICC_BASE + 0x00C))
#define GICC_EOIR          ((volatile uint32_t *)(GICC_BASE + 0x010))
#define GIC_ENABLE   1u
#define GIC_PMR_ALL  0xFFu
#define GIC_IAR_SPURIOUS_MIN 1020u
#define TIMER_IRQ          30

static void gic_init(void) {
    *GICD_CTLR = 0; dsb_sy();
    *GICD_ITARGETSR(UART_IRQ) = 1u;
    *GICD_ISENABLER(0) = (1u << 30);
    *GICD_ISENABLER(1) = (1u << (UART_IRQ - 32));
    dsb_sy();
    *GICD_CTLR = GIC_ENABLE; dsb_sy();
    *GICC_PMR = GIC_PMR_ALL; dsb_sy();
    *GICC_CTLR = GIC_ENABLE; dsb_sy();
}

static void gic_secondary_init(void) {
    *GICD_ISENABLER(0) = (1u << TIMER_IRQ);
    dsb_sy();
    *GICC_PMR = GIC_PMR_ALL; dsb_sy();
    *GICC_CTLR = GIC_ENABLE; dsb_sy();
}

#define TIMER_HZ_DEFAULT   24000000ull
static uint64_t timer_hz = TIMER_HZ_DEFAULT;
static void timer_set(uint64_t ticks_from_now) {
    uint64_t now;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
    __asm__ volatile("msr cntp_cval_el0, %0" :: "r"(now + ticks_from_now));
    uint64_t ctl = 1;
    __asm__ volatile("msr cntp_ctl_el0, %x0" :: "r"(ctl));
    isb();
}
static void timer_init(void) {
    uint64_t freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq != 0) timer_hz = freq;
    timer_set(timer_hz / 60);
}

void kernel_secondary_cpu_init(void) {
    gic_secondary_init();
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (frequency == 0) frequency = TIMER_HZ_DEFAULT;
    uint64_t interval = frequency / 60;
    timer_set(interval ? interval : 1);
}


// ============================================================
// Состояние
// ============================================================

static win_t      g_term;
static editor_t   g_edit;
static files_t    g_files;
static pers_t     g_pers;

static int        g_win_ksh_id    = -1;
static int        g_win_edit_id   = -1;
static int        g_win_files_id  = -1;
static int        g_win_pers_id   = -1;
static int        g_win_about_id  = -1;
static int        g_win_sysmon_id = -1;
static int        g_win_vault_id  = -1;

static int        g_mouse_x = 640;
static int        g_mouse_y = 400;
static uint32_t   g_saved_bg[MOUSE_W * FB_SCALE * MOUSE_H * FB_SCALE];
static int        g_cursor_drawn = 0;
// Hardware-cursor gate. Off by default: the software cursor (drawn into the
// framebuffer, always last) is the known-good path and VNC/headless CI are
// unaffected. `hwcursor on` (ksh) moves the cursor to the virtio-gpu cursor
// plane driven through the shared ring.
static int        g_hw_cursor = 0;
static int        g_ui_ready = 0;

static int        g_drag_active = 0;
static int        g_drag_win_id = -1;
static int        g_drag_off_x = 0;
static int        g_drag_off_y = 0;
// Backing store for a smooth window drag: the window's rendered appearance
// (frame + content, at physical framebuffer resolution) is captured once when
// the drag starts, then blitted to each new position so a drag never
// re-renders the window content glyph-by-glyph. The vacated strip is redrawn
// from the scene (desktop + windows underneath) instead.
static uint32_t  *g_drag_buf = NULL;
static uint64_t   g_drag_buf_bytes = 0;   // allocated bytes (PAGE_SIZE multiple)
static int        g_drag_buf_w = 0;       // logical capture size
static int        g_drag_buf_h = 0;

// Free the drag backing store (keeps RAM free when not dragging). Safe to call
// when no store is allocated.
static void cursor_hide(void);
static void cursor_show(void);
static void drag_release_store(void) {
    if (g_drag_buf) {
        uint64_t npages = g_drag_buf_bytes / PAGE_SIZE;
        for (uint64_t i = 0; i < npages; i++)
            phys_free_page((void *)((uint64_t)g_drag_buf + i * PAGE_SIZE));
        g_drag_buf = NULL;
    }
    g_drag_buf_bytes = 0;
    g_drag_buf_w = 0;
    g_drag_buf_h = 0;
}

// Capture the window's rendered appearance into the backing store. Falls back
// to a NULL store (the caller then uses the full-union redraw path) when the
// window is not fully on-screen or too large to back.
static void drag_capture_store(wnd_t *w) {
    if (!w || !w->visible || w->w <= 0 || w->h <= 0) return;
    if (w->x < 0 || w->y < 0 ||
        w->x + w->w > (int)fb_width() || w->y + w->h > (int)fb_height())
        return;   // not fully on-screen: no backing store this drag
    uint64_t nbytes = (uint64_t)w->w * w->h * FB_SCALE * FB_SCALE * 4;
    uint64_t npages = (nbytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (npages == 0) return;
    if (g_drag_buf && g_drag_buf_bytes < nbytes) drag_release_store();
    if (!g_drag_buf) {
        if (npages > 4096) return;   // >16 MB: too big to back, fall back
        g_drag_buf = (uint32_t *)phys_alloc_pages(npages);
        if (!g_drag_buf) return;
        g_drag_buf_bytes = npages * PAGE_SIZE;
    }
    g_drag_buf_w = w->w;
    g_drag_buf_h = w->h;
    cursor_hide();
    fb_get_pixels(w->x, w->y, w->w, w->h, g_drag_buf);
    cursor_show();
}

// While a backing-store drag is in progress, redraw_damage() suspends cursor
// toggling (the drag loop hides the cursor once and re-shows it after the
// backing-store blit) and wm_draw_all() skips the dragged window's content
// (draw_content) so the expensive glyph re-render never happens per mouse-move
// — the cached appearance is blitted instead.
static int g_suspend_cursor = 0;

// Redraw the scene over the union of the window's old and new rectangles
// (expanded by a shadow margin), WITHOUT the dragged window's content and
// WITHOUT touching the cursor. The dragged window's frame + soft shadow are
// still drawn (they are cheap fills) at the new position, so the shadow follows
// the window; the content is re-applied by the backing-store blit that the
// caller performs afterwards.
static void redraw_damage(int x0, int y0, int x1, int y1);
static void drag_scene_redraw(int ox, int oy, int ow, int oh, int nx, int ny) {
    int x0 = ox < nx ? ox : nx;
    int y0 = oy < ny ? oy : ny;
    int x1 = (ox + ow) > (nx + ow) ? (ox + ow) : (nx + ow);
    int y1 = (oy + oh) > (ny + oh) ? (oy + oh) : (ny + oh);
    redraw_damage(x0 - 14, y0 - 14, x1 + 14, y1 + 14);
}


static int        g_resize_active = 0;
static int        g_resize_win_id = -1;
static int        g_resize_start_mx = 0;
static int        g_resize_start_my = 0;
static int        g_resize_start_w  = 0;
static int        g_resize_start_h  = 0;

static volatile int  g_edit_request = 0;
static char          g_edit_request_name[64];
static volatile int  g_pers_request = 0;

static uint32_t g_last_click_tick = 0;
static int      g_last_click_icon = -1;
static volatile int g_full_redraw_request = 0;

void request_full_redraw(void) { g_full_redraw_request = 1; }
int ksh_request_edit(const char *name) {
    if (!bkfs_is_ready()) return 0;
    int i = 0;
    while (name[i] && i < 63) { g_edit_request_name[i] = name[i]; i++; }
    g_edit_request_name[i] = 0;
    g_edit_request = 1;
    return 1;
}
int ksh_request_personalize(void) { g_pers_request = 1; return 1; }

// ---- Dock ----
#define DOCK_H        64
#define DOCK_W        390
#define ICON_CELL     48
#define ICON_PAD      16
#define ICON_GAP      14

static int dock_x(void) { return ((int)fb_width() - DOCK_W) / 2; }
static int dock_y(void) { return (int)fb_height() - DOCK_H - 12; }
static int dock_cell_x(int i) {
    return dock_x() + ICON_PAD + (ICON_CELL + ICON_GAP) * i;
}

static const uint8_t cursor_pattern[MOUSE_H][MOUSE_W] = {
    {1,1,0,0,0,0,0,0,0,0,0,0},
    {1,1,1,0,0,0,0,0,0,0,0,0},
    {1,1,1,1,0,0,0,0,0,0,0,0},
    {1,1,1,1,1,0,0,0,0,0,0,0},
    {1,1,1,1,1,1,0,0,0,0,0,0},
    {1,1,1,1,1,1,1,0,0,0,0,0},
    {1,1,1,1,1,1,1,1,0,0,0,0},
    {1,1,1,1,1,1,1,1,1,0,0,0},
    {1,1,1,1,1,1,1,1,1,1,0,0},
    {1,1,1,1,1,1,1,1,1,1,1,0},
    {1,1,1,1,1,1,1,1,1,1,1,1},
    {1,1,1,1,1,1,0,0,0,0,0,0},
    {1,1,1,0,1,1,1,0,0,0,0,0},
    {1,1,0,0,0,1,1,1,0,0,0,0},
    {1,0,0,0,0,0,1,1,1,0,0,0},
    {0,0,0,0,0,0,0,1,1,1,0,0},
    {0,0,0,0,0,0,0,0,1,1,1,0},
    {0,0,0,0,0,0,0,0,0,1,0,0},
};

// Hardware-cursor bitmap (ARGB, physical resolution), attached by gpud as the
// virtio-gpu cursor resource backing. Sized to hold the scaled arrow.
#define HW_CURSOR_W 32
#define HW_CURSOR_H 40
static uint32_t g_hw_cursor_bmp[HW_CURSOR_W * HW_CURSOR_H];

static void hw_cursor_build(void) {
    for (int j = 0; j < HW_CURSOR_H; j++)
        for (int i = 0; i < HW_CURSOR_W; i++)
            g_hw_cursor_bmp[(size_t)j * HW_CURSOR_W + i] = 0;   // transparent
    for (int j = 0; j < MOUSE_H; j++) {
        for (int i = 0; i < MOUSE_W; i++) {
            if (!cursor_pattern[j][i]) continue;
            uint32_t col = 0xFFFFFFFF;
            if (i == 0 || j == 0 || i == MOUSE_W - 1 ||
                cursor_pattern[j][i - 1] == 0 || cursor_pattern[j][i + 1] == 0)
                col = 0xFF000000;                     // black outline
            for (int dy = 0; dy < FB_SCALE; dy++)
                for (int dx = 0; dx < FB_SCALE; dx++) {
                    int px = i * FB_SCALE + dx;
                    int py = j * FB_SCALE + dy;
                    g_hw_cursor_bmp[(size_t)py * HW_CURSOR_W + px] = col;
                }
        }
    }
}

static void cursor_hide(void) {
    if (g_hw_cursor) return;          // hw cursor is a separate plane; nothing in fb
    if (!g_cursor_drawn) return;
    fb_put_pixels(g_mouse_x, g_mouse_y, MOUSE_W, MOUSE_H, g_saved_bg);
    g_cursor_drawn = 0;
}
static void cursor_show(void) {
    if (g_hw_cursor) {
        // Move the hardware cursor plane to the current position. If the ring
        // is busy (a frame flush in flight) the update is dropped and retried
        // on the next frame — the cursor simply lags a frame.
        gpu_cursor_move(g_mouse_x * FB_SCALE, g_mouse_y * FB_SCALE);
        return;
    }
    if (g_cursor_drawn) return;
    fb_get_pixels(g_mouse_x, g_mouse_y, MOUSE_W, MOUSE_H, g_saved_bg);
    for (int j = 0; j < MOUSE_H; j++) {
        for (int i = 0; i < MOUSE_W; i++) {
            if (!cursor_pattern[j][i]) continue;
            uint32_t col = 0xFFFFFFFF;
            if (i == 0 || j == 0 || i == MOUSE_W - 1 ||
                cursor_pattern[j][i-1] == 0 || cursor_pattern[j][i+1] == 0)
                col = 0xFF000000;
            fb_putpixel(g_mouse_x + i, g_mouse_y + j, col);
        }
    }
    g_cursor_drawn = 1;
}


static void draw_content(wnd_type_t type, int cx, int cy, int cw, int ch) {
    if (cw <= 0 || ch <= 0) return;
    fb_push_clip(cx, cy, cw, ch);
    if (type == WND_KSH)              win_draw_content(&g_term, cx, cy, cw, ch);
    else if (type == WND_EDITOR)      editor_draw_content(&g_edit, cx, cy, cw, ch);
    else if (type == WND_FILES)       files_draw_content(&g_files, cx, cy, cw, ch);
    else if (type == WND_PERSONALIZE) pers_draw_content(&g_pers, cx, cy, cw, ch);
    else if (type == WND_ABOUT)       about_draw_content(cx, cy, cw, ch);
    else if (type == WND_SYSMON)      sysmon_draw_content(cx, cy, cw, ch);
    else if (type == WND_VAULT)       vault_ui_draw_content(cx, cy, cw, ch);
    fb_pop_clip();
}

static void draw_desktop(void);
static int dock_hit(int x, int y);
static void topbar_refresh(void);
static void full_redraw(void) {
    fb_reset_clip();
    cursor_hide();
    draw_desktop();
    wm_draw_all(draw_content);
    startmenu_draw(g_mouse_x, g_mouse_y);
    cursor_show();
}

static void redraw_damage(int x0, int y0, int x1, int y1) {
    if (x1 <= x0 || y1 <= y0) return;
    if (!g_suspend_cursor) cursor_hide();
    fb_set_clip(x0, y0, x1 - x0, y1 - y0);
    draw_desktop();
    wm_draw_all(draw_content);
    startmenu_draw(g_mouse_x, g_mouse_y);
    fb_reset_clip();
    if (!g_suspend_cursor) cursor_show();
}

static void redraw_focused_content(void) {
    wnd_t *w = wm_focused();
    if (!w || !w->visible) return;
    int cx = w->x + WM_FRAME_PAD;
    int cy = w->y + WM_TITLEBAR_H + WM_FRAME_PAD;
    int cw = w->w - 2 * WM_FRAME_PAD;
    int ch = w->h - WM_TITLEBAR_H - WM_CONTENT_BOTTOM;
    if (cw <= 0 || ch <= 0) return;
    cursor_hide();
    draw_content(w->type, cx, cy, cw, ch);
    cursor_show();
}

static void ui_handle_mouse(void) {
    int rx = mouse_x();
    int ry = mouse_y();
    int scr_w = (int)fb_width(), scr_h = (int)fb_height();
    int nx = (int)((int64_t)rx * scr_w / 32767);
    int ny = (int)((int64_t)ry * scr_h / 32767);
    if (nx < 0) nx = 0; if (nx > scr_w - MOUSE_W) nx = scr_w - MOUSE_W;
    if (ny < 0) ny = 0; if (ny > scr_h - MOUSE_H) ny = scr_h - MOUSE_H;
    if (nx == g_mouse_x && ny == g_mouse_y) return;

    if (g_resize_active && g_resize_win_id >= 0) {
        int dx = nx - g_resize_start_mx;
        int dy = ny - g_resize_start_my;
        wnd_t *w = wm_get(g_resize_win_id);
        if (w) {
            int ox = w->x, oy = w->y, ow = w->w, oh = w->h;
            int new_w = g_resize_start_w + dx;
            int new_h = g_resize_start_h + dy;
            if (new_w != w->w || new_h != w->h) {
                wm_set_size(g_resize_win_id, new_w, new_h);
                int x0 = ox < w->x ? ox : w->x;
                int y0 = oy < w->y ? oy : w->y;
                int x1 = (ox + ow) > (w->x + w->w) ? (ox + ow) : (w->x + w->w);
                int y1 = (oy + oh) > (w->y + w->h) ? (oy + oh) : (w->y + w->h);
                cursor_hide();
                g_mouse_x = nx; g_mouse_y = ny;
                redraw_damage(x0 - 16, y0 - 16, x1 + 16, y1 + 16);
                fb_flush_dirty();
                return;
            }
        }
        cursor_hide();
        g_mouse_x = nx; g_mouse_y = ny;
        cursor_show();
        fb_flush_dirty();
        return;
    }

    if (g_drag_active && g_drag_win_id >= 0) {
        wnd_t *w = wm_get(g_drag_win_id);
        if (w) {
            int ox = w->x, oy = w->y, ow = w->w, oh = w->h;
            int new_x = nx - g_drag_off_x;
            int new_y = ny - g_drag_off_y;
            int max_x = (int)fb_width()  - w->w;
            int max_y = (int)fb_height() - w->h;
            if (max_x < 0) max_x = 0;   // window wider than the screen
            if (max_y < 0) max_y = 0;   // window taller than the screen
            if (new_x < 0) new_x = 0;
            if (new_y < 0) new_y = 0;
            if (new_x > max_x) new_x = max_x;
            if (new_y > max_y) new_y = max_y;
            if (new_x != w->x || new_y != w->y) {
                w->x = new_x; w->y = new_y;
                g_mouse_x = nx; g_mouse_y = ny;
                if (g_drag_buf && g_drag_buf_w == ow && g_drag_buf_h == oh) {
                    // Backing-store drag. The expensive part of the old path was
                    // re-rendering the window content (terminal glyphs) on every
                    // mouse-move. Instead: redraw the scene over the old/new
                    // union WITHOUT the dragged window's content (its frame and
                    // shadow are cheap fills and still follow the window), then
                    // blit the cached appearance on top and re-draw the cursor.
                    cursor_hide();
                    g_suspend_cursor = 1;
                    wm_set_skip_content(g_drag_win_id);
                    drag_scene_redraw(ox, oy, ow, oh, new_x, new_y);
                    wm_set_skip_content(-1);
                    g_suspend_cursor = 0;
                    fb_blit_pixels(new_x, new_y, ow, oh, g_drag_buf);
                    cursor_show();
                } else {
                    // No store (window off-screen / too big / alloc failed):
                    // full-union redraw as before.
                    cursor_hide();
                    int x0 = ox < new_x ? ox : new_x;
                    int y0 = oy < new_y ? oy : new_y;
                    int x1 = (ox + ow) > (new_x + w->w) ? (ox + ow) : (new_x + w->w);
                    int y1 = (oy + oh) > (new_y + w->h) ? (oy + oh) : (new_y + w->h);
                    redraw_damage(x0 - 16, y0 - 16, x1 + 16, y1 + 16);
                }
                fb_flush_dirty();
                return;
            }
        }
        cursor_hide();
        g_mouse_x = nx; g_mouse_y = ny;
        cursor_show();
        fb_flush_dirty();
        return;
    }

    int hover_now = dock_hit(nx, ny);
    int hover_prev = dock_hit(g_mouse_x, g_mouse_y);
    cursor_hide();
    g_mouse_x = nx; g_mouse_y = ny;
    if (startmenu_is_open()) {
        int mx, my, mw, mh;
        startmenu_bounds(&mx, &my, &mw, &mh);
        redraw_damage(mx - 4, my - 4, mx + mw + 4, my + mh + 4);
    } else if (hover_now != hover_prev) {
        redraw_damage(dock_x() - 10, dock_y() - 10,
                      dock_x() + DOCK_W + 10, dock_y() + DOCK_H + 12);
    } else {
        cursor_show();
    }
}

// Local string compare (kernel.c has no str_eq; win.c's is static).
static int kstr_eq(const char *a, const char *b) {
    if (!a || !b) return a == b;
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == *b;
}

// Select the active TrueType font family at runtime. JetBrains Mono (mono) is
// the default; Inter and Cantarell are proportional UI fonts. Changing the
// family does not repaint open windows — the next redraw picks it up.
void kwin_cmd_font(win_t *w, const char *arg) {
    if (arg[0] == 0 || kstr_eq(arg, "list")) {
        win_puts(w, "font families (current marked *):");
        for (int i = 0; i < ttf_family_count(); i++) {
            win_puts(w, "  ");
            if (i == ttf_family_current()) win_puts(w, "* ");
            else                           win_puts(w, "  ");
            win_puts(w, ttf_family_name(i));
            if (ttf_family_mono(i)) win_puts(w, " (mono)");
            win_puts(w, "\n");
        }
        return;
    }
    for (int i = 0; i < ttf_family_count(); i++) {
        if (kstr_eq(arg, ttf_family_name(i))) {
            if (ttf_set_family(i))
                win_puts(w, "font: ");
            else
                win_puts(w, "font unavailable: ");
            win_puts(w, ttf_family_name(i));
            return;
        }
    }
    win_puts(w, "unknown font (use 'font list')");
}

void kwin_cmd_help(win_t *w) {
    win_puts(w, "ksh (KernelShell) commands:");
    win_puts(w, "  help / ver / tasks / mem / sysinfo");
    win_puts(w, "  disk / ls / cat <file> / motd");
    win_puts(w, "  mkfs / lsw / touch / write / rm");
    win_puts(w, "  edit <file> - open in editor");
    win_puts(w, "  wallpaper [preset|image]");
    win_puts(w, "  images - photos - personalize");
    win_puts(w, "  hwcursor [on|off] - virtio-gpu cursor plane");
    win_puts(w, "  font [name|list] - TrueType family");
}

// Toggle the hardware cursor (virtio-gpu cursor plane) at runtime. Off by
// default: the software cursor drawn into the framebuffer is the known-good
// path (VNC and headless CI are unaffected). The hardware cursor is a separate
// plane, so the framebuffer no longer carries the cursor while it is on.
void kwin_cmd_hwcursor(win_t *w, const char *arg) {
    int want = -1;
    const char *a = arg ? arg : "";
    int on  = (a[0] == 'o' && a[1] == 'n' && a[2] == 0);
    int off = (a[0] == 'o' && a[1] == 'f' && a[2] == 'f' && a[3] == 0);
    if (on) want = 1;
    else if (off) want = 0;
    if (want < 0) {
        win_puts(w, "usage: hwcursor on|off (current: ");
        win_puts(w, g_hw_cursor ? "on" : "off");
        win_puts(w, ")");
        return;
    }
    if (want == g_hw_cursor) {
        win_puts(w, g_hw_cursor ? "hardware cursor already on" :
                                "hardware cursor already off");
        return;
    }
    if (want) {
        cursor_hide();                       // clear the software cursor
        g_hw_cursor = 1;
        gpu_cursor_move(g_mouse_x * FB_SCALE, g_mouse_y * FB_SCALE);
        win_puts(w, "hardware cursor: on (virtio-gpu cursor plane)");
    } else {
        g_hw_cursor = 0;
        gpu_cursor_hide();                   // park the cursor plane off-screen
        cursor_show();                       // software cursor returns
        win_puts(w, "hardware cursor: off (software cursor)");
    }
}
void kwin_cmd_ver(win_t *w) {
    win_puts(w, "BrainixKernel kernel v" BRAINIX_VERSION);
    win_puts(w, "ELF loader + per-process AS");
}
void kwin_cmd_tasks(win_t *w) {
    win_puts(w, "kernel: A, B | user: U1, U2, U-fault, U-ELF");
    win_puts(w, "scheduler: round-robin, 60 Hz");
}
void kwin_cmd_mem(win_t *w) {
    char buf[64];
    uint64_t free_p = physmem_free_pages();
    uint64_t total  = physmem_total_pages();
    int i = 0;
    const char *pre = "free pages: ";
    for (int j = 0; pre[j]; j++) buf[i++] = pre[j];
    char tmp[24]; int t = 0;
    if (free_p == 0) tmp[t++] = '0';
    while (free_p) { tmp[t++] = (char)('0' + (free_p % 10)); free_p /= 10; }
    while (t > 0) buf[i++] = tmp[--t];
    buf[i] = 0; win_puts(w, buf);

    i = 0; pre = "total pages: ";
    for (int j = 0; pre[j]; j++) buf[i++] = pre[j];
    t = 0;
    if (total == 0) tmp[t++] = '0';
    while (total) { tmp[t++] = (char)('0' + (total % 10)); total /= 10; }
    while (t > 0) buf[i++] = tmp[--t];
    buf[i] = 0; win_puts(w, buf);
}

extern char user_cat_start[];
extern char user_cat_end[];
extern char user_echo_start[];
extern char user_echo_end[];

int ksh_launch_program(const char *cmdline) {
    if (!cmdline || !cmdline[0]) return 0;

    #define MAX_ARGS 16
    const char *argv_ptrs[MAX_ARGS];
    char argv_bufs[MAX_ARGS][64];
    int argc = 0;

    const char *p = cmdline;
    while (*p && argc < MAX_ARGS) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;

        int n = 0;
        while (*p && *p != ' ' && *p != '\t' && n < 63) {
            argv_bufs[argc][n++] = *p++;
        }
        argv_bufs[argc][n] = 0;
        argv_ptrs[argc] = argv_bufs[argc];
        argc++;
    }

    if (argc == 0) return 0;

    const char *name = argv_bufs[0];
    const initrd_file_t *f = initrd_find(name);
    if (!f) return 0;

    const char *args[MAX_ARGS];
    for (int i = 0; i < argc; i++) args[i] = argv_ptrs[i];

    task_t *t = task_create_from_elf_ex(name, f->data, f->size, argc, args);
    if (!t) return 0;
    t->to_window = 1;
    sched_add(t);
    return 1;
}

void win_ksh_pump(win_t *w) {
    char line[WIN_LINE_MAX];
    int any = 0;
    while (ksh_out_pop_line(line, WIN_LINE_MAX)) {
        win_puts(w, line); any = 1;
    }
    if (any) full_redraw();
}

static void open_files_window(void) {
    if (g_win_files_id < 0) {
        files_init(&g_files);
        g_win_files_id = wm_create(WND_FILES, 500, 180, 560, 420, "Files - BKFS");
    } else {
        files_refresh(&g_files);
        wm_show(g_win_files_id, 1);
    }
    wm_raise(g_win_files_id);
}
static void open_editor(const char *name) {
    if (!editor_open(&g_edit, name)) {
        win_puts(&g_term, "permission denied or read error");
        return;
    }
    if (g_win_edit_id < 0)
        g_win_edit_id = wm_create(WND_EDITOR, 700, 90, 520, 620, "Editor");
    wm_show(g_win_edit_id, 1);
    wm_raise(g_win_edit_id);
    char t[40]; int i = 0;
    const char *pre = "Editor - ";
    for (int j = 0; pre[j] && i < 30; j++) t[i++] = pre[j];
    for (int j = 0; name[j] && i < 39; j++) t[i++] = name[j];
    t[i] = 0;
    wm_set_title(g_win_edit_id, t);
}
static void open_personalize_window(void) {
    pers_close(&g_pers); pers_init(&g_pers);
    if (g_win_pers_id < 0)
        g_win_pers_id = wm_create(WND_PERSONALIZE, 400, 100, 760, 580, "Personalization");
    wm_show(g_win_pers_id, 1);
    wm_raise(g_win_pers_id);
}
static void open_sysmon_window(void) {
    if (g_win_sysmon_id < 0) {
        sysmon_init();
        g_win_sysmon_id = wm_create(WND_SYSMON, 560, 70, 700, 460,
                                    "BKOS System Monitor");
    }
    wm_show(g_win_sysmon_id, 1);
    wm_raise(g_win_sysmon_id);
}

static void open_vault_window(void) {
    if (g_win_vault_id < 0) {
        vault_ui_init();
        g_win_vault_id = wm_create(WND_VAULT, 340, 90, 720, 520,
                                   "Crypto Vault & Capabilities");
    }
    wm_show(g_win_vault_id, 1);
    wm_raise(g_win_vault_id);
}

static void open_about_window(void) {
    if (g_win_about_id < 0)
        g_win_about_id = wm_create(WND_ABOUT, 340, 60, 600, 680, "About This System");
    wm_show(g_win_about_id, 1);
    wm_raise(g_win_about_id);
}

static void open_ksh_with_sysinfo(void) {
    if (g_win_ksh_id < 0) return;
    const char *cmd = "sysinfo";
    for (int i = 0; cmd[i]; i++) win_key(&g_term, cmd[i]);
    win_key(&g_term, '\n');
    wm_show(g_win_ksh_id, 1);
    wm_raise(g_win_ksh_id);
}

static int dock_hit(int x, int y) {
    int dy = dock_y();
    if (y < dy || y >= dy + DOCK_H) return -1;
    for (int i = 0; i < 6; i++) {
        int cx = dock_cell_x(i);
        if (x >= cx && x < cx + ICON_CELL) return i;
    }
    return -1;
}
static void handle_dock_click(int cell) {
    switch (cell) {
        case 0: startmenu_toggle(); break;
        case 1: if (g_win_ksh_id >= 0) { wm_show(g_win_ksh_id, 1); wm_raise(g_win_ksh_id); } break;
        case 2: open_files_window(); break;
        case 3: open_editor("untitled.txt"); break;
        case 4: open_sysmon_window(); break;
        case 5: open_vault_window(); break;
    }
}
static void handle_startmenu_click(int item) {
    startmenu_close();
    switch (item) {
        case STARTMENU_ITEM_SHUTDOWN: system_shutdown(); break;
        case STARTMENU_ITEM_REBOOT:   system_reboot();   break;
        case STARTMENU_ITEM_SLEEP:    uart_puts("[power] sleep\n"); break;
        case STARTMENU_ITEM_HIBER:    uart_puts("[power] hibernate\n"); break;
    }
}
static void desktop_double_click(int idx) {
    switch (idx) {
        case DI_ROOTFS:      open_files_window(); break;
        case DI_VAULT:       open_vault_window(); break;
        case DI_NETWORK:
            win_puts(&g_term, "[Network Shares] no shares mounted");
            win_puts(&g_term, "  netd provides DHCP/DNS/TCP; 9P/SMB/NFS are not");
            win_puts(&g_term, "  implemented, so there is nothing to mount yet.");
            if (g_win_ksh_id >= 0) { wm_show(g_win_ksh_id, 1); wm_raise(g_win_ksh_id); }
            break;
        case DI_INITRD:
            win_puts(&g_term, "[Initrd Mount] read-only, packed into the kernel image");
            {
                char line[48];
                int i = 0;
                const char *pre = "  files in initrd: ";
                for (int j = 0; pre[j]; j++) line[i++] = pre[j];
                char num[16]; int t = 0; uint32_t n = (uint32_t)initrd_count();
                if (!n) num[t++] = '0';
                while (n) { num[t++] = (char)('0' + n % 10); n /= 10; }
                while (t > 0) line[i++] = num[--t];
                line[i] = 0;
                win_puts(&g_term, line);
            }
            if (g_win_ksh_id >= 0) { wm_show(g_win_ksh_id, 1); wm_raise(g_win_ksh_id); }
            break;
        case DI_TRASH:
            win_puts(&g_term, "[Trash] empty");
            if (g_win_ksh_id >= 0) { wm_show(g_win_ksh_id, 1); wm_raise(g_win_ksh_id); }
            break;
        case DI_TERMINAL:
            if (g_win_ksh_id >= 0) { wm_show(g_win_ksh_id, 1); wm_raise(g_win_ksh_id); }
            break;
        case DI_FILES:       open_files_window(); break;
        case DI_EDITOR:      open_editor("untitled.txt"); break;
        case DI_PERSONALIZE: open_personalize_window(); break;
        case DI_COMPUTER:    open_about_window(); break;
    }
}

static uint32_t tick_count = 0;
static volatile int g_ui_pending = 0;

static void gui_frame(void) {
    kbd_poll();
    mouse_poll();
    vnc_poll();
    sysinfo_poll();
    topbar_refresh();

    if (mouse_left_pressed()) {
        int cx = g_mouse_x, cy = g_mouse_y;
        int sm_item = startmenu_hit(cx, cy);
        if (cy < WM_TOPBAR_H) {
            // The top bar is chrome: only the Activities button is interactive.
            if (cx >= 104 && cx < 190) {
                startmenu_toggle();
                full_redraw(); cursor_show();
            }
        } else if (sm_item >= 0) {
            handle_startmenu_click(sm_item);
            full_redraw(); cursor_show();
        } else {
            if (startmenu_is_open()) startmenu_close();
            int close_id  = wm_hit_close(cx, cy);
            int max_id    = wm_hit_maximize(cx, cy);
            int min_id    = wm_hit_minimize(cx, cy);
            int resize_id = wm_hit_resize(cx, cy);
            int dock_cell = dock_hit(cx, cy);

            if (close_id >= 0) {
                wnd_t *w = wm_get(close_id);
                if (w) {
                    if (w->type == WND_EDITOR) { editor_close(&g_edit); wm_show(close_id, 0); }
                    else if (w->type == WND_FILES) wm_show(close_id, 0);
                    else if (w->type == WND_PERSONALIZE) { pers_close(&g_pers); wm_show(close_id, 0); }
                    else wm_show(close_id, 0);
                }
                // Closing the focused window must not leave the GUI with no
                // keyboard focus: pass it to the topmost window that remains.
                wm_focus_top();
                full_redraw(); cursor_show();
            } else if (max_id >= 0) {
                wm_raise(max_id); wm_maximize_toggle(max_id);
                full_redraw(); cursor_show();
            } else if (min_id >= 0) {
                wm_minimize(min_id);
                wm_focus_top();
                full_redraw(); cursor_show();
            } else if (resize_id >= 0) {
                wm_raise(resize_id);
                wnd_t *w = wm_get(resize_id);
                if (w) {
                    g_resize_active = 1;
                    g_resize_win_id = resize_id;
                    g_resize_start_mx = cx; g_resize_start_my = cy;
                    g_resize_start_w  = w->w; g_resize_start_h = w->h;
                }
                full_redraw(); cursor_show();
            } else {
                int title_id   = wm_hit_title(cx, cy);
                int content_id = wm_hit_content(cx, cy);
                int body_id    = wm_hit_test(cx, cy);
                int di         = desktop_hit(cx, cy);

                if (title_id >= 0) {
                    wm_raise(title_id);
                    wnd_t *w = wm_get(title_id);
                    if (w && !w->maximized) {
                        g_drag_active = 1;
                        g_drag_win_id = title_id;
                        g_drag_off_x = cx - w->x;
                        g_drag_off_y = cy - w->y;
                    }
                    full_redraw(); cursor_show();
                    if (w && g_drag_active) drag_capture_store(w);
                } else if (content_id >= 0) {
                    wnd_t *w = wm_get(content_id);
                    wm_raise(content_id);

                    if (w->type == WND_ABOUT) {
                        int ccx = w->x + WM_FRAME_PAD;
                        int ccy = w->y + WM_TITLEBAR_H + WM_FRAME_PAD;
                        int ccw = w->w - 2 * WM_FRAME_PAD;
                        int cch = w->h - WM_TITLEBAR_H - WM_CONTENT_BOTTOM;
                        if (about_hit_report(cx, cy, ccx, ccy, ccw, cch)) {
                            open_ksh_with_sysinfo();
                        }
                    } else {
                        int ccx = w->x + WM_FRAME_PAD;
                        int ccy = w->y + WM_TITLEBAR_H + WM_FRAME_PAD;
                        int ccw = w->w - 2 * WM_FRAME_PAD;
                        int cch = w->h - WM_TITLEBAR_H - WM_CONTENT_BOTTOM;
                        if (w->type == WND_PERSONALIZE)
                            pers_click(&g_pers, cx, cy, ccx, ccy, ccw, cch);
                        else if (w->type == WND_EDITOR)
                            editor_click(&g_edit, cx, cy, ccx, ccy, ccw, cch);
                        else if (w->type == WND_FILES)
                            files_click(&g_files, cx, cy, ccx, ccy, ccw, cch);
                        else if (w->type == WND_SYSMON)
                            sysmon_click(cx, cy, ccx, ccy, ccw, cch);
                        else if (w->type == WND_VAULT)
                            vault_ui_click(cx, cy, ccx, ccy, ccw, cch);
                    }
                    full_redraw(); cursor_show();
                } else if (body_id >= 0) {
                    wm_raise(body_id); full_redraw(); cursor_show();
                } else if (dock_cell >= 0) {
                    // The dock is drawn *below* windows (in draw_desktop), so a
                    // window that overlaps it must win the click. Only when no
                    // window covers the point is the dock clickable.
                    handle_dock_click(dock_cell);
                    full_redraw(); cursor_show();
                } else if (di >= 0) {
                    int prev_icon = g_last_click_icon;
                    uint32_t prev_tick = g_last_click_tick;
                    desktop_select(di);
                    if (prev_icon == di && (tick_count - prev_tick) < 25) {
                        desktop_double_click(di);
                        g_last_click_icon = -1;
                    } else {
                        g_last_click_icon = di;
                        g_last_click_tick = tick_count;
                    }
                    full_redraw(); cursor_show();
                } else {
                    if (desktop_selected() >= 0) {
                        desktop_clear_selection();
                        full_redraw(); cursor_show();
                    }
                }
            }
        }
    }

    if (!mouse_left_down()) {
        int was_moving = g_drag_active || g_resize_active;
        if (g_drag_active) drag_release_store();
        g_drag_active = 0; g_drag_win_id = -1;
        g_resize_active = 0; g_resize_win_id = -1;
        // Defensive reset: a drag should never leave these set, but if it did
        // (e.g. a move was interrupted), clear them so the next redraw is normal.
        g_suspend_cursor = 0;
        wm_set_skip_content(-1);
        if (was_moving) full_redraw();
    }
    ui_handle_mouse();

    if (g_edit_request) {
        g_edit_request = 0;
        open_editor(g_edit_request_name);
        full_redraw(); cursor_show();
    }
    if (g_pers_request) {
        g_pers_request = 0;
        open_personalize_window();
        full_redraw(); cursor_show();
    }
    win_ksh_pump(&g_term);
    // Live chrome: the clock, CPU/RAM badge and the telemetry windows refresh
    // once a second even without input (the GUI is otherwise event-driven).
    {
        static uint64_t last_sec;
        uint64_t sec = now_ms() / 1000;
        if (sec != last_sec) {
            last_sec = sec;
            redraw_damage(0, 0, (int)fb_width(), WM_TOPBAR_H);
            int live[2] = { g_win_sysmon_id, g_win_vault_id };
            for (int k = 0; k < 2; k++) {
                wnd_t *lw = wm_get(live[k]);
                if (!lw || !lw->visible) continue;
                int cx = lw->x + WM_FRAME_PAD;
                int cy = lw->y + WM_TITLEBAR_H + WM_FRAME_PAD;
                int cw = lw->w - 2 * WM_FRAME_PAD;
                int ch = lw->h - WM_TITLEBAR_H - WM_CONTENT_BOTTOM;
                if (cw <= 0 || ch <= 0) continue;
                cursor_hide();
                draw_content(lw->type, cx, cy, cw, ch);
                cursor_show();
            }
        }
    }
    if (g_full_redraw_request) {
        g_full_redraw_request = 0;
        full_redraw(); cursor_show();
    }
    if ((tick_count % 30) == 0) {
        wnd_t *f = wm_focused();
        int blink = 0;
        if (f && f->visible) {
            if (f->type == WND_KSH) {
                g_term.cursor_visible = !g_term.cursor_visible; blink = 1;
            } else if (f->type == WND_EDITOR) {
                g_edit.cursor_visible = !g_edit.cursor_visible; blink = 1;
            } else if (f->type == WND_PERSONALIZE) {
                g_pers.cursor_visible = !g_pers.cursor_visible; blink = 1;
            }
        }
        if (blink) redraw_focused_content();
    }
    // Ease-out start-menu slide and window open reveal: redraw every frame (the
    // GUI is 60Hz) until the CNTPCT-timed animations finish, so they are
    // visible without input.
    if (startmenu_animating() || wm_animating()) full_redraw();
    fb_flush_dirty();
}

// ---------------------------------------------------------------------------
// EL0 driver framework: route a device IRQ to a registered user-space driver
// task. For the UART pilot, the registered task observes UART interrupts
// (dev_irq_count) in addition to the kernel's own RX drain; the driver still
// owns the UART MMIO through a bounded CAP_TYPE_MMIO capability. Registration
// is gated by the syscall on the driver holding that capability.
// ---------------------------------------------------------------------------
// The handler pointer is guarded by a spinlock so an interrupt delivered on one
// CPU can never observe a driver task that another CPU is destroying (the task
// memory is freed only after dev_irq_unregister_uart clears the pointer).
static task_t *g_uart_driver_task;
static spinlock_t g_uart_driver_lock = SPINLOCK_INIT;

// Write-once control block for the EL0 virtio-net driver (netd). The kernel
// probes PCI and fills this before netd is created; netd fetches it through
// SYS_NET_CTRL_GET on every start (including reincarnation). Extern so the
// syscall layer can copy it to the driver.
netd_ctrl_t g_netd_ctrl;

void dev_irq_register_uart(task_t *t) {
    if (!t) return;
    __atomic_store_n(&t->dev_irq_count, 0, __ATOMIC_RELAXED);
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_uart_driver_lock);
    g_uart_driver_task = t;
    spinlock_unlock_irqrestore(&g_uart_driver_lock, st);
}

void dev_irq_unregister_uart(task_t *t) {
    if (!t) return;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_uart_driver_lock);
    if (g_uart_driver_task == t) g_uart_driver_task = 0;
    spinlock_unlock_irqrestore(&g_uart_driver_lock, st);
}

void dev_irq_note_uart(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_uart_driver_lock);
    task_t *t = g_uart_driver_task;
    if (t) __atomic_add_fetch(&t->dev_irq_count, 1, __ATOMIC_RELAXED);
    spinlock_unlock_irqrestore(&g_uart_driver_lock, st);
}

uint64_t irq_handler(uint64_t sp) {
    uint32_t iar = *GICC_IAR;
    uint32_t irq = iar & 0x3FF;
    if (irq >= GIC_IAR_SPURIOUS_MIN) return sp;
    uint32_t cpu = cpu_id();
    task_t *current = sched_current();
    int in_syscall = current && current->in_syscall;
    int do_switch = 0;

    // SGIs are per-CPU IPIs: currently reschedule requests from other cores.
    if (irq < 16) {
        if (irq == SMP_SGI_RESCHEDULE) {
            if (!in_syscall) {
                do_switch = 1;
            } else {
                // A reschedule request that lands while this CPU is inside a
                // user syscall cannot switch immediately (frame nesting).
                // Remember it; the syscall exit path honors it instead of
                // dropping it.
                cpu_local_t *c = cpu_local();
                if (c) c->resched_pending = 1;
#ifdef SMP_TRACE
                uart_puts("[tr:ipi] resched IPI deferred (in_syscall) cpu=");
                uart_putu((uint64_t)cpu);
                uart_puts("\n");
#endif
            }
        }
    }

    if (irq == UART_IRQ) {
        uart_drain_rx();
        *UART0_ICR = UART_RXIC | UART_RTIC;
        dsb_sy();
        // Deliver the interrupt to a registered EL0 driver task (if any): bump
        // its IRQ counter so the driver observes the interrupt it is authorized
        // to handle through its MMIO capability.
        dev_irq_note_uart();
        // A received byte may have made a blocked task (console-in) runnable.
        // Reschedule the current CPU now instead of letting it sleep on WFI
        // until the next timer tick; the woken task must be able to consume
        // the byte that caused the interrupt.
        if (sched_wake_blocked() && !in_syscall) do_switch = 1;
    }

    if (irq == TIMER_IRQ) {
        timer_set(timer_hz / 60);
        // The UART receive interrupt is level-sensitive: if the FIFO is
        // drained before the GIC samples the IRQ line, the UART IRQ (which is
        // the task wake-up) can be missed entirely. That window is not tied to
        // CPU0: a byte can land while CPU0 is busy or has IRQs masked, so the
        // drain+wake safety net runs on EVERY CPU (serialized by uart_rx_lock).
        // This guarantees a received byte is never slept through even if CPU0
        // cannot service the UART interrupt promptly.
        if (uart_drain_rx()) {
            if (sched_wake_blocked() && !in_syscall) do_switch = 1;
        }
        // Wake only nanosleep sleepers whose monotonic deadline elapsed. This
        // runs on every tick, so a sleeping task is never permanently blocked
        // even though the timer does not otherwise bump the wake generation.
        if (sched_wake_sleepers(now_ns()) && !in_syscall) do_switch = 1;
        if (cpu == 0) tick_count++;
        if (cpu == 0) net_poll();
        // Restart any supervised service that died (e.g. uartd, netd) even if
        // no CPU is idle. service_poll is a cheap no-op when nothing is pending;
        // gating on !in_syscall mirrors the switch decision below, so we never
        // take the service/task/CSpace locks while the interrupted task holds a
        // kernel lock (it was in user mode, so it holds none).
        if (cpu == 0 && !in_syscall && (tick_count & 3u) == 0) smmu_poll();
        if (cpu == 0 && !in_syscall) service_poll();
        // vnc_poll();

        {
            // Tick-based CPU utilization: classify the interrupted task as
            // busy or idle. The idle task is identified by name because an AP
            // can run another slot's idle task object.
            cpu_local_t *cl = cpu_local();
            if (cl) {
                if (current && !task_is_idle_task(current))
                    cl->busy_ticks++;
                else
                    cl->idle_ticks++;
            }
        }
        if (cpu == 0 && g_ui_ready) g_ui_pending = 1;
        // Переключаем задачу только если мы НЕ в syscall.
        // Иначе frame-вложенность сломается (см. exception.c).
        if (!in_syscall) {
            do_switch = 1;
        }
    }
    *GICC_EOIR = iar;
    dsb_sy();
    // Deliver pending signals to a task returning to EL0. Doing this here (not
    // only on syscall exit) means a compute-bound task still observes SIGKILL
    // and other signals on the next timer tick.
    if (!in_syscall && current && current == sched_current()) {
        int switched = 0;
        sp = signal_deliver_frame(sp, &switched);
        if (switched) return sp;
    }
    if (do_switch) return sched_yield_from_frame(sp);
    return sp;
}


static void yield_kernel(void) {
    __asm__ volatile("svc #0");
}

static void gui_task(void) {
    for (;;) {
        if (!g_ui_pending) { yield_kernel(); continue; }
        g_ui_pending = 0;
        gui_frame();
        yield_kernel();
    }
}

// Network bring-up, deferred to a kernel task because it needs the EL0 netd
// driver to be running: netd probes the virtio-net device and registers the
// frame channel (SYS_NET_RING_REGISTER) before the kernel stack can send/receive
// anything. This task waits for vnet_ready(), then initializes the protocol
// layers (MAC from the device, DHCP, ARP). net_poll is driven by the CPU0 timer
// regardless; once the ring is registered it just starts seeing frames.
static void netboot_task(void) {
    uart_puts("  [netboot] waiting for netd...\n");
    // Bounded wait (netd is supervised; if it never comes up the budget is
    // finite, and the kernel stack simply stays down rather than hanging boot).
    for (int i = 0; i < 200000 && !vnet_ready(); i++) yield_kernel();
    if (!vnet_ready()) {
        uart_puts("  [netboot] netd did not come up; networking stays down\n");
        sched_mark_current_dead(0);
        for (;;) __asm__ volatile("wfi");
    }
    uart_puts("  [netboot] netd ready, bringing up network\n");
    net_init();
    if (!dhcp_acquire()) {
        uart_puts("  [net] DHCP failed, using fallback hardcoded config\n");
    }
    arp_init();
    uart_puts("  [netboot] network up\n");

    // Boot-time network sanity (MAC, ARP, ping) now that netd is live, then
    // enable the timer-driven RX poll on CPU0.
    net_print_mac("  [net] my MAC = ", net_get_mac().b);
    net_print_ip ("  [net] my IP  = ", net_get_ip());
    net_print_ip ("  [net] gateway = ", net_get_gateway());

    uart_puts("  [net] resolving gateway MAC via ARP...\n");
    mac_t resolved_mac;
    int arp_ok = arp_resolve(net_get_gateway(), &resolved_mac);
    if (arp_ok) {
        uart_puts("  [net] ARP: OK, MAC = ");
        net_print_mac("", resolved_mac.b);
    } else {
        uart_puts("  [net] ARP: FAILED, falling back to hardcoded MAC\n");
        mac_t gw_mac = {{0x52, 0x55, 0x0A, 0x00, 0x02, 0x02}};
        resolved_mac = gw_mac;
        net_print_mac("  [net] gw MAC (fallback) = ", resolved_mac.b);
    }

    uart_puts("  [net] ping 10.0.2.2 ...\n");
    for (int i = 0; i < 3; i++) {
        int r = icmp_ping(net_get_gateway(), resolved_mac, (uint16_t)(i + 1));
        uart_puts("  [net] ping #");
        uart_putu((uint64_t)(i + 1));
        uart_puts(r ? " OK\n" : " TIMEOUT\n");
    }
    net_enable_polling();

    // Bring-up is done. Exit instead of spinning: net_poll runs from the timer
    // on CPU0, so this task must not keep a vCPU runnable.
    sched_mark_current_dead(0);
    for (;;) __asm__ volatile("wfi");
}

// BKFS mount, deferred to a kernel task because it needs the EL0 blkd driver to
// be running: blkd probes the virtio-blk device and registers the
// request/response channel (SYS_BLK_RING_REGISTER) before the block layer can
// do any sector I/O. This task waits for blkd_ready(), then runs the former
// boot-time bkfs_init/format. The disk is required (BKFS backs the user VFS),
// so if blkd never comes up the disk simply stays offline and the security test
// (which opens a BKFS file) fails — a real failure, not a silent one.
static void blkboot_task(void) {
    uart_puts("  [blkboot] waiting for blkd...\n");
    // Bounded wait (blkd is supervised; if it never comes up the budget is
    // finite and the disk stays offline rather than hanging boot).
    for (int i = 0; i < 200000 && !blkd_ready(); i++) yield_kernel();
    if (!blkd_ready()) {
        uart_puts("  [blkboot] blkd did not come up; disk stays offline\n");
        sched_mark_current_dead(0);
        for (;;) __asm__ volatile("wfi");
    }
    uart_puts("  [blkboot] blkd ready, mounting BKFS\n");
    uart_puts("  [blk] capacity = ");
    uart_putu(blk_capacity());
    uart_puts(" sectors\n");

    uart_puts("[step 23] bkfs_init\n");
    int bkfs_status = bkfs_init();
    if (bkfs_status > 0) {
        uart_puts("  [bkfs] mounted\n");
        uart_puts("BRAINIX_BKFS_READY\n");
    } else if (bkfs_status == 0) {
        uart_puts("  [bkfs] not formatted, formatting...\n");
        int bf_r = bkfs_format();
        if (bf_r == BKFS_OK) {
            uart_puts("  [bkfs] formatted\n");
            uart_puts("BRAINIX_BKFS_READY\n");
        } else {
            uart_puts("  [bkfs] format failed\n");
        }
    } else {
        uart_puts("  [bkfs] incompatible or migration failed; not formatting\n");
    }
    uart_puts("  [blkboot] disk ready\n");
    sched_mark_current_dead(0);
    for (;;) __asm__ volatile("wfi");
}

extern char user_fault_start[];
extern char user_fault_end[];

static void draw_dock_cell(int x, int y, int selected, int hover, int which) {
    if (selected) {
        fb_blend_round_rect_aa(x - 2, y - 2, ICON_CELL + 4, ICON_CELL + 4,
                               10, 0xFF4A90E2, 190);
    } else if (hover) {
        fb_blend_round_rect_aa(x - 2, y - 2, ICON_CELL + 4, ICON_CELL + 4,
                               10, 0xFF4A90E2, 100);
    }
    switch (which) {
        case 0: icon_draw_brainix(x, y, selected); break;
        case 1: icon_draw_ksh(x, y, selected);     break;
        case 2: icon_draw_files(x, y, selected);   break;
        case 3: icon_draw_editor(x, y, selected);  break;
        case 4: icon_draw_monitor(x, y, selected); break;
        case 5: icon_draw_vault(x, y, selected);   break;
    }
}

// Cached telemetry for the top bar (one collect per second, never per frame).
static brainix_sysinfo_t g_bar_info;
static uint64_t           g_bar_ms;
static void topbar_refresh(void) {
#ifndef CPU_HOST_TEST
    uint64_t now = now_ms();
    if (g_bar_ms && now - g_bar_ms < 1000) return;
    g_bar_ms = now ? now : 1;
#endif
    sysinfo_collect(&g_bar_info, 0);
}

static void draw_person(int x, int y, uint32_t col) {
    fb_fill_circle_aa(x + 6, y + 5, 4, col);
    fb_fill_round_rect_aa(x, y + 11, 12, 6, 3, col);
}

static void draw_sound(int x, int y, uint32_t col) {
    fb_fill_round_rect_aa(x + 1, y + 5, 4, 8, 1, col);
    fb_fill_rect(x + 5, y + 7, 3, 4, col);
    fb_draw_line_aa(x + 11, y + 4, x + 13, y + 9, col, 220);
    fb_draw_line_aa(x + 13, y + 9, x + 11, y + 14, col, 220);
    fb_draw_line_aa(x + 14, y + 2, x + 17, y + 9, col, 170);
    fb_draw_line_aa(x + 17, y + 9, x + 14, y + 16, col, 170);
}

static void draw_wifi(int x, int y, uint32_t col) {
    fb_fill_circle_aa(x + 8, y + 15, 2, col);
    fb_draw_line_aa(x + 5, y + 12, x + 8, y + 9, col, 230);
    fb_draw_line_aa(x + 8, y + 9, x + 11, y + 12, col, 230);
    fb_draw_line_aa(x + 2, y + 8, x + 8, y + 3, col, 190);
    fb_draw_line_aa(x + 8, y + 3, x + 14, y + 8, col, 190);
}

static void draw_top_bar(void) {
    int w = (int)fb_width();
    backdrop_draw_frosted_rect(0, 0, w, WM_TOPBAR_H, 0xFF101C2C, 185);
    fb_blend_rect(0, 0, w, 1, 0xFFFFFFFF, 55);

    // Brand
    fb_fill_round_rect_v_grad_aa(12, 12, 28, 28, 8, 0xFF5AA0F0, 0xFF245AA8);
    fb_draw_string_aa(20, 17, "B", 0xFFFFFFFF, 0);
    fb_draw_string_aa(46, 17, "BKOS", 0xFFF0F0F0, 0);

    // Activities (opens the power menu; also the desktop launcher affordance)
    fb_blend_round_rect_aa(104, 13, 86, 26, 7, 0xFFFFFFFF, 26);
    fb_draw_string_aa(114, 18, "Activities", 0xFFE6EDF5, 0);

    // Clock, centred like the reference layout
    {
        char clock[40];
        rtc_format_bar_utc3(clock, sizeof(clock));
        int cw = fb_text_width(clock);
        fb_draw_string_aa((w - cw) / 2, 17, clock, 0xFFF0F0F0, 0);
    }

    // Right side: user, input/output, vault state, CPU/RAM.
    int bx = w - 14;
    const char *user = "denchikaki";
    int uw = fb_text_width(user);
    fb_draw_string_aa(bx - uw, 17, user, 0xFFE6EDF5, 0);
    int px = bx - uw - 22;
    draw_person(px, 13, 0xFFE6EDF5);
    draw_sound(px - 24, 13, 0xFFE6EDF5);
    draw_wifi(px - 48, 12, 0xFFE6EDF5);

    int vw = 160;
    int vx = px - 60 - vw;
    fb_fill_round_rect_aa(vx, 11, vw, 30, 8, 0xFF12281F);
    fb_blend_round_rect_aa(vx, 11, vw, 30, 8, 0xFF2ECC71, 70);
    fb_fill_circle_aa(vx + 13, 26, 5, 0xFF2ECC71);
    fb_draw_string_small_aa(vx + 24, 19, "Crypto Vault Active",
                            0xFF7CE8A8, 0);

    int cw2 = 152;
    int cx2 = vx - 8 - cw2;
    fb_blend_round_rect_aa(cx2, 11, cw2, 30, 8, 0xFFFFFFFF, 24);
    {
        char num[24], line[48];
        int i = 0;
        ui_fmt_u64(g_bar_info.cpu_count, num, sizeof(num));
        for (int j = 0; num[j]; j++) line[i++] = num[j];
        const char *cores = " Cores  ";
        for (int j = 0; cores[j]; j++) line[i++] = cores[j];
        char pct[8];
        ui_fmt_pct(g_bar_info.cpu_busy_pct, pct, sizeof(pct));
        for (int j = 0; pct[j]; j++) line[i++] = pct[j];
        line[i] = 0;
        fb_draw_string_small_aa(cx2 + 8, 9, line, 0xFFE6EDF5, 0);

        char used[24], total[24];
        ui_fmt_bytes(g_bar_info.ram_used_bytes, used, sizeof(used));
        ui_fmt_bytes(g_bar_info.ram_total_bytes, total, sizeof(total));
        i = 0;
        for (int j = 0; used[j] && i < 20; j++) line[i++] = used[j];
        const char *sep = " / ";
        for (int j = 0; sep[j]; j++) line[i++] = sep[j];
        for (int j = 0; total[j] && i < 44; j++) line[i++] = total[j];
        line[i] = 0;
        fb_draw_string_small_aa(cx2 + 8, 23, line, 0xFF9FB2C6, 0);
    }

    fb_blend_rect(0, WM_TOPBAR_H - 1, w, 1, 0x00000000, 80);
}

static void draw_dock(void) {
    int dx = dock_x(), dy = dock_y();
    fb_darken_rect(dx - 6, dy - 2, DOCK_W + 12, DOCK_H + 10, 200);
    fb_darken_rect(dx - 3, dy - 1, DOCK_W + 6, DOCK_H + 6, 170);
    backdrop_draw_frosted(dx, dy, DOCK_W, DOCK_H, 16,
                          0xFF0A1828, 190);
    fb_blend_round_rect_aa(dx + 4, dy + 1, DOCK_W - 8, 1, 1,
                           0xFFFFFFFF, 90);

    int hover = dock_hit(g_mouse_x, g_mouse_y);
    wnd_t *foc = wm_focused();
    int ksh_sel    = (foc && foc->type == WND_KSH) ? 1 : 0;
    int files_sel  = (foc && foc->type == WND_FILES) ? 1 : 0;
    int edit_sel   = (foc && foc->type == WND_EDITOR && editor_is_open(&g_edit)) ? 1 : 0;
    int sysmon_sel = (foc && foc->type == WND_SYSMON) ? 1 : 0;
    int vault_sel  = (foc && foc->type == WND_VAULT) ? 1 : 0;

    int ksh_min    = wm_is_minimized_any(WND_KSH);
    int files_min  = wm_is_minimized_any(WND_FILES);
    int edit_min   = wm_is_minimized_any(WND_EDITOR);
    int sysmon_min = wm_is_minimized_any(WND_SYSMON);
    int vault_min  = wm_is_minimized_any(WND_VAULT);

    int y_offset[6] = { 0, 0, 0, 0, 0, 0 };
    if (hover >= 0 && hover < 6) y_offset[hover] = -6;
    int base_y = dy + 8;

    draw_dock_cell(dock_cell_x(0), base_y + y_offset[0], startmenu_is_open(), hover == 0, 0);
    draw_dock_cell(dock_cell_x(1), base_y + y_offset[1], ksh_sel,    hover == 1, 1);
    draw_dock_cell(dock_cell_x(2), base_y + y_offset[2], files_sel,  hover == 2, 2);
    draw_dock_cell(dock_cell_x(3), base_y + y_offset[3], edit_sel,   hover == 3, 3);
    draw_dock_cell(dock_cell_x(4), base_y + y_offset[4], sysmon_sel, hover == 4, 4);
    draw_dock_cell(dock_cell_x(5), base_y + y_offset[5], vault_sel,  hover == 5, 5);

    int dot_y = dy + DOCK_H - 5;
    if (ksh_min)    fb_fill_circle_aa(dock_cell_x(1) + ICON_CELL / 2, dot_y, 3, 0xFFFFBD2E);
    if (files_min)  fb_fill_circle_aa(dock_cell_x(2) + ICON_CELL / 2, dot_y, 3, 0xFFFFBD2E);
    if (edit_min)   fb_fill_circle_aa(dock_cell_x(3) + ICON_CELL / 2, dot_y, 3, 0xFFFFBD2E);
    if (sysmon_min) fb_fill_circle_aa(dock_cell_x(4) + ICON_CELL / 2, dot_y, 3, 0xFFFFBD2E);
    if (vault_min)  fb_fill_circle_aa(dock_cell_x(5) + ICON_CELL / 2, dot_y, 3, 0xFFFFBD2E);
}

static void draw_desktop(void) {
    wallpaper_draw();
    // Only sample the blur source when the wallpaper was just repainted over
    // the whole screen. During a damage redraw the clip is active and the rest
    // of the framebuffer still holds the previous frame (windows included), so
    // capturing here would smear window content into the frosted panels.
    if (!fb_clip_active()) backdrop_capture();
    desktop_draw();
    draw_top_bar();
    draw_dock();
}

static void on_key(char c) {
    wnd_t *f = wm_focused();
    if (!f) return;
    if (f->type == WND_KSH) {
        win_key(&g_term, c);
    } else if (f->type == WND_EDITOR) {
        editor_key(&g_edit, c);
        if (!editor_is_open(&g_edit) && g_win_edit_id >= 0) {
            wm_show(g_win_edit_id, 0);
            wm_focus_top();
        }
    } else if (f->type == WND_FILES) {
        files_key(&g_files, c);
    } else if (f->type == WND_PERSONALIZE) {
        pers_key(&g_pers, c);
    }
    full_redraw();
    cursor_show();
}

void kernel_main(uint64_t dtb) {
    // Enable FP/SIMD (NEON) access before any kernel code runs an FP
    // instruction. Only fb.c uses NEON (SIMD pixel primitives); userland is
    // compiled -mgeneral-regs-only and never touches FP.
    cpu_enable_fp();
    uart_puts("\033[?2004l");
    uart_puts("BrainixKernel booted successfully!\n");
    uart_puts("Welcome to your own OS.\n");

    uart_puts("[step 7] DTB at "); uart_puthex(dtb); uart_puts("\n");
    dtb_set(PA_TO_KVA(dtb));
    // Board identity from the device tree. These two lines are the first
    // thing to check when bringing the kernel up on new hardware: the port
    // guide (docs/PORTING.md) keys its assumptions off the root model and
    // compatible strings.
    {
        char board_model[64];
        char board_compat[64];
        if (dtb_get_model(board_model, sizeof(board_model))) {
            uart_puts("  DTB model: ");
            uart_puts(board_model);
            uart_puts("\n");
        }
        if (dtb_get_compatible(board_compat, sizeof(board_compat))) {
            uart_puts("  DTB root compatible: ");
            uart_puts(board_compat);
            uart_puts("\n");
        }
    }
    uint64_t cpu_hw_ids[DTB_MAX_CPUS];
    int cpu_hw_count = dtb_get_cpu_ids(cpu_hw_ids, DTB_MAX_CPUS);
    cpu_init(cpu_hw_ids, cpu_hw_count);
    uart_puts("[step 1] logical CPUs: ");
    uart_putu((uint64_t)cpu_count());
    uart_puts(", boot CPU=0\n");
    uart_puts("  CPU hardening: PAC=");
    uart_puts(pac_enabled() ? "on" : "off");
    uart_puts(" (FEAT_PAuth=");
    uart_puts(pac_supported() ? "yes" : "no");
    uart_puts(") MTE=");
    uart_putu((uint64_t)mte_supported());
    uart_puts("\n");
    // MAIR_EL1 memory attributes (mmu.h): index 0 = Normal WB cacheable
    // (RAM + framebuffer VMO), index 1 = Device-nGnRnE (MMIO), index 2 =
    // Normal non-cacheable (reserved). This is the attribute table backing
    // every stage-1 mapping; the zero-copy framebuffer VMO is index 0 and is
    // DMA-coherent (cache-clean before present).
    uart_puts("[step 3] MAIR_EL1=");
    uart_puthex(MAIR_VALUE);
    uart_puts("  [0]=Normal-WB [1]=Device-nGnRnE [2]=Normal-NC\n");
    uart_puts("[step 2] init GICv2 distributor\n");
    gic_init();
    ram_bank_t banks[DTB_MAX_RAM_BANKS];
    int nb = dtb_get_ram_banks(banks, DTB_MAX_RAM_BANKS);
    uart_puts("  RAM banks: "); uart_putu((uint64_t)nb); uart_puts("\n");

    uart_puts("[step 4] init physmem\n");
    physmem_init();
    uart_puts("  total pages: "); uart_putu(physmem_total_pages());
    uart_puts("\n  free pages:  "); uart_putu(physmem_free_pages()); uart_puts("\n");

    uart_puts("[step 5] init heap\n"); heap_init();

    uart_puts("[step 5] init boot entropy / Crypto Vault\n");
    random_init();
    crypto_vault_init(random_u64);

    uart_puts("[step 5] init shared zero-copy buffers\n");
    sbuf_init();
    uart_puts("[step 5] init zero-copy IPC rings\n");
    ipc_ring_init();

    uart_puts("[step 5] init per-CPU idle tasks\n");
    if (!sched_init_idle_tasks()) panic("idle task init failed");

    uart_puts("[step 18] init initrd\n");
    int nfiles = initrd_init();
    uart_puts("  files in initrd: "); uart_putu((uint64_t)nfiles); uart_puts("\n");

    uart_puts("[step 21] init ksh\n"); ksh_init();

    uart_puts("[step 2] init timer\n");
    timer_init();
    sysinfo_init();

    uart_puts("[step 11] UART RX interrupt enabled\n"); uart_init_rx();

    pci_ecam_t ecam;
    if (!dtb_get_pci_ecam(&ecam)) panic("no ECAM");

    // ARM SMMUv3: build a stream table with every stream in BYPASS, then let
    // each supervised driver's first DMA buffer switch its own stream to a
    // private stage-2 table. The kernel's boot-time virtio probing happens
    // before the drivers start, so it is unaffected by the (still bypassing)
    // streams.
    uart_puts("[step 22] smmu_init (stage-2 DMA isolation)\n");
    if (smmu_init(ecam.ecam_base))
        uart_puts("  [smmu] stage-2 DMA isolation active\n");
    else
        uart_puts("  [smmu] not active (DMA capability gate only)\n");

    uart_puts("[step 22] blk_init (EL0 blkd probe)\n");
    // blk_init only probes PCI and fills the write-once blkd_ctrl_t; the device
    // is driven by the EL0 blkd driver (created after the scheduler starts), so
    // the capacity is not known yet. BKFS is mounted by the deferred blkboot
    // task once blkd reports ready (step 23 below moved into that task).
    if (!blk_init(ecam.ecam_base)) uart_puts("  [blk] not found\n");

    uart_puts("[step 41] vnet probe (EL0 netd)\n");
    if (!vnet_pci_probe(ecam.ecam_base)) {
        uart_puts("  [net] not found\n");
    } else {
        uart_puts("  [net] device handed to netd\n");
    }

    // Protocol state only; the device-facing network bring-up (net_init with the
    // MAC, DHCP, ARP) runs in the netboot kernel task once the EL0 netd driver
    // has registered its frame channel and reported ready.
    domaininit();

    uart_puts("BRAINIX_UACCESS_SELFTEST_START\n");
    if (!uaccess_range_selftest()) {
        uart_puts("BRAINIX_UACCESS_SELFTEST_FAIL\n");
        panic("uaccess range selftest FAILED");
    }
    uart_puts("BRAINIX_UACCESS_SELFTEST_OK\n");

    uart_puts("BRAINIX_SELFTEST_START: SHA-256/HMAC\n");
    if (!sha256_selftest()) {
        uart_puts("BRAINIX_SELFTEST_FAIL: SHA-256/HMAC\n");
        panic("sha256 selftest FAILED");
    }
    uart_puts("BRAINIX_SELFTEST_OK: SHA-256/HMAC\n");

    // BKFS is now mounted by the deferred blkboot kernel task (see below): it
    // waits for the EL0 blkd driver to report ready, then runs the former
    // boot-time bkfs_init/format. The disk cannot be touched before blkd (a
    // task) is running, so this must happen after sched_start.

    uart_puts("[step 15] gpu_init\n");
    if (!gpu_init(ecam.ecam_base)) panic("gpu init failed");

    uart_puts("[step 40] framebuffer 2560x1600 (2x retina)\n");
    uint32_t *fb = gpu_create_framebuffer(2560, 1600);
    if (!fb) panic("fb alloc failed");
    fb_init(fb, 2560, 1600, 2560);

    // Hardware-cursor bitmap (gated, off by default): build the ARGB arrow and
    // register it so gpud can attach it as the virtio-gpu cursor resource
    // backing. The software cursor remains the default.
    hw_cursor_build();
    gpu_cursor_setup(g_hw_cursor_bmp, HW_CURSOR_W, HW_CURSOR_H, 0, 0);
    uart_puts("  [gpu] hardware-cursor bitmap registered (gated, off)\n");

    // Atomic KMS display object graph (Roadmap 2.0): build the KMS objects for
    // the virtio-gpu display and expose them to gpud through the control
    // block's kms_ctrl_t. The present path stays the existing flush machinery
    // (gpu_flush_rect now routes through the KMS atomic commit with a safe
    // fallback); gpud's own atomic backend is wired in a later step.
    uart_puts("  [kms] atomic display init\n");
    if (!gpu_kms_init()) uart_puts("  [kms] WARNING: display init failed (software path)\n");

    uart_puts("[step 39] ttf_init (TrueType families)\n");
    ttf_init();
    if (ttf_available()) {
        uart_puts("  [ttf] families:");
        for (int fi = 0; fi < ttf_family_count(); fi++) {
            uart_puts(" ");
            uart_puts(ttf_family_name(fi));
            if (ttf_family_mono(fi)) uart_puts("(mono)");
            if (fi == ttf_family_current()) uart_puts("*");
        }
        uart_puts("\n");
    } else {
        uart_puts("  [ttf] FAILED - bitmap font fallback\n");
    }

    uart_puts("[step 38] backdrop_init (Liquid Glass)\n");
    backdrop_init();

    uart_puts("[step 15] input_init\n");
    if (!input_init(ecam.ecam_base)) uart_puts("  [input] not found\n");
    else {
        uart_puts("  [input] probe OK; EL0 driver inputd owns the devices\n");
        kbd_set_handler(on_key);
    }

    uart_puts("[step 25] wm_init\n"); wm_init();
    theme_init();
    sysmon_init();
    vault_ui_init();

    {
    }

    uart_puts("[step 43] create ksh window\n");
    win_init(&g_term);
    win_puts(&g_term, "BrainixKernel kernel v" BRAINIX_VERSION);
    win_puts(&g_term, "ELF loader + per-process AS");
    win_puts(&g_term, "");
    win_puts(&g_term, "Try 'sysinfo'.");

    g_win_ksh_id = wm_create(WND_KSH, 380, 80, 620, 620, "ksh - KernelShell");
    wm_raise(g_win_ksh_id);

    editor_close(&g_edit);
    g_win_edit_id = -1;
    g_win_files_id = -1;
    g_win_pers_id = -1;
    g_win_about_id = -1;
    files_init(&g_files);
    pers_close(&g_pers);

    uart_puts("[step 43] draw desktop\n");
    full_redraw();
    fb_flush();
    cursor_show();
    fb_flush();

    g_ui_ready = 1;

    uart_puts("[step 25] create tasks\n");
    // Stage 4: initialize the service reincarnation supervisor before any
    // service is created, so it can manage (and restart) them.
    service_init();
    task_t *ui = task_create("gui", gui_task);
    if (!ui) panic("task_create failed");

    // User-space shell: sh.elf. Запускаем как U-shell (stdin/stdout через UART).
    const initrd_file_t *elf_file = initrd_find("sh.elf");
    const initrd_file_t *console_file = initrd_find("console.elf");
    const initrd_file_t *vfs_file = initrd_find("vfsd.elf");
    task_t *console_input_task = 0;
    task_t *console_output_task = 0;
    task_t *vfs_service_task = 0;
    task_t *uartd_task = 0;
    task_t *netd_task = 0;
    task_t *blkd_task = 0;
    task_t *captest_task = 0;
    task_t *inputd_task = 0;
    task_t *gpud_task = 0;
    task_t *compositord_task = 0;
    task_t *ue = 0;
    if (console_file && elf_file && vfs_file) {
        const char *input_args[] = {"console", "input"};
        const char *output_args[] = {"console", "output"};
        console_input_task = task_create_from_elf_ex(
            "console-in", console_file->data, console_file->size,
            2, input_args);
        console_output_task = task_create_from_elf_ex(
            "console-out", console_file->data, console_file->size,
            2, output_args);
        if (!console_input_task || !console_output_task)
            panic("failed to create console service tasks");

        int console_ipc = ipc_alloc();
        if (console_ipc < 0) panic("failed to allocate console IPC channel");
        if (task_install_ipc_endpoint(console_input_task, console_ipc, 0,
                                      IPC_RIGHT_SEND) < 0 ||
            task_install_ipc_endpoint(console_output_task, console_ipc, 0,
                                      IPC_RIGHT_RECEIVE) < 0)
            panic("failed to install console server endpoints");
        console_input_task->console_server = 1;
        console_output_task->console_server = 1;

        // Stage 4: register the console services with the supervisor. The
        // bounded authority is the IPC endpoint each holds (send/receive); no
        // CSpace capabilities are minted for these services yet. Registration is
        // non-fatal: if it fails, the service simply runs un-supervised.
        {
            svc_authority_t in_auth, out_auth;
            in_auth.cap_count = 0;
            in_auth.ipc_count = 1;
            in_auth.ipc[0].ipc_idx = console_ipc;
            in_auth.ipc[0].endpoint = 0;
            in_auth.ipc[0].rights = IPC_RIGHT_SEND;
            in_auth.ipc[0].fd = -1;
            out_auth.cap_count = 0;
            out_auth.ipc_count = 1;
            out_auth.ipc[0].ipc_idx = console_ipc;
            out_auth.ipc[0].endpoint = 0;
            out_auth.ipc[0].rights = IPC_RIGHT_RECEIVE;
            out_auth.ipc[0].fd = -1;
            if (service_register("console-in", console_file->data,
                                 console_file->size, 2, input_args,
                                 &in_auth, 3) >= 0)
                service_track_started("console-in", console_input_task->id);
            if (service_register("console-out", console_file->data,
                                 console_file->size, 2, output_args,
                                 &out_auth, 3) >= 0)
                service_track_started("console-out", console_output_task->id);
        }

        vfs_service_task = task_create_from_elf(
            "vfsd", vfs_file->data, vfs_file->size);
        if (!vfs_service_task)
            panic("failed to create VFS service task");
        vfs_service_task->vfs_backend = 1;
        int vfs_ipc = ipc_alloc();
        if (vfs_ipc < 0) panic("failed to allocate VFS IPC channel");
        if (task_install_ipc_endpoint(vfs_service_task, vfs_ipc, 0,
                                      IPC_RIGHT_RECEIVE) != 3)
            panic("failed to install VFS service endpoint");

        // Stage 4: register the VFS service with the supervisor (bounded
        // authority = its receive endpoint). Non-fatal on failure.
        {
            svc_authority_t vfs_auth;
            vfs_auth.cap_count = 0;
            vfs_auth.ipc_count = 1;
            vfs_auth.ipc[0].ipc_idx = vfs_ipc;
            vfs_auth.ipc[0].endpoint = 0;
            vfs_auth.ipc[0].rights = IPC_RIGHT_RECEIVE;
            vfs_auth.ipc[0].fd = -1;
            if (service_register("vfsd", vfs_file->data, vfs_file->size,
                                 0, 0, &vfs_auth, 3) >= 0)
                service_track_started("vfsd", vfs_service_task->id);
        }

        // Stage 4 (EL0 driver pilot): uartd, a user-space PL011 driver. It is a
        // managed service with bounded authority = a single CAP_TYPE_MMIO
        // capability over the UART window (base 0x09000000, 4 KiB), so it may
        // map and touch the UART registers (SYS_DEV_MAP) and observe its IRQ
        // (SYS_DEV_IRQ_REGISTER), and nothing else. A crash in uartd is isolated
        // by the supervisor and restarted with exactly this authority; the
        // kernel keeps draining the UART regardless, so the console is unaffected.
        {
            const initrd_file_t *uartd_file = initrd_find("uartd.elf");
            if (uartd_file) {
                uartd_task = task_create_from_elf(
                    "uartd", uartd_file->data, uartd_file->size);
                if (!uartd_task) {
                    uart_puts("  [uartd] task_create_from_elf failed\n");
                } else {
                    svc_authority_t uartd_auth;
                    uartd_auth.cap_count = 1;
                    uartd_auth.caps[0].type = CAP_TYPE_MMIO;
                    uartd_auth.caps[0].object_ptr = 0x09000000ULL; // PL011 UART
                    uartd_auth.caps[0].range_len = 0x1000;         // 4 KiB window
                    uartd_auth.caps[0].rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE;
                    // No IPC bindings: the driver logs directly to the UART via
                    // SYS_DEV_LOG (gated on the MMIO capability), so it needs no
                    // console channel. This also keeps reincarnation simple — the
                    // supervisor only re-mints the MMIO cap.
                    uartd_auth.ipc_count = 0;
                    uartd_auth.smmu_bind = 0;   // UART is not a PCI stream
                    // Mint the bounded authority into the *first* instance
                    // directly (the supervisor mints exactly this template on
                    // every restart, so first start and reincarnation grant the
                    // same authority — never more).
                    if (cap_mint_template(uartd_task->cspace,
                                          uartd_auth.caps,
                                          uartd_auth.cap_count) != 0) {
                        uart_puts("  [uartd] cap_mint_template failed\n");
                        task_destroy(uartd_task);
                        uartd_task = 0;
                    } else {
                        int uartd_svc = service_register(
                            "uartd", uartd_file->data, uartd_file->size,
                            0, 0, &uartd_auth, 3);
                        if (uartd_svc >= 0) {
                            service_track_started("uartd", uartd_task->id);
                            uart_puts("  [uartd] EL0 driver registered (MMIO cap)\n");
                        } else {
                            uart_puts("  [uartd] service_register failed\n");
                        }
                    }
                }
            } else {
                uart_puts("  [uartd] uartd.elf missing from initrd\n");
            }
        }

        // EL0 virtio-net driver (netd): the kernel hands the device to netd by
        // minting a bounded CAP_TYPE_MMIO over the virtio-net BAR (the BAR the
        // kernel probed and assigned in vnet_pci_probe). netd fetches the
        // write-once control block (BAR PA + virtio region offsets) with
        // SYS_NET_CTRL_GET, drives the device entirely from EL0 (queue setup,
        // RX/TX DMA via its own CAP_TYPE_SBUF), and exchanges frames with the
        // kernel net stack over a shared ring it registers with
        // SYS_NET_RING_REGISTER. Supervised like uartd: a crash in netd clears
        // the ring (service_on_task_exit -> vnet_ring_clear) and the supervisor
        // restarts it with exactly the same MMIO authority.
        {
            const initrd_file_t *netd_file = initrd_find("netd.elf");
            if (netd_file) {
                task_t *netd_task_local = task_create_from_elf(
                    "netd", netd_file->data, netd_file->size);
                if (!netd_task_local) {
                    uart_puts("  [netd] task_create_from_elf failed\n");
                } else if (g_netd_ctrl.magic != NETD_CTRL_MAGIC) {
                    uart_puts("  [netd] control block not initialized\n");
                    task_destroy(netd_task_local);
                } else {
                    netd_task = netd_task_local;
                    svc_authority_t netd_auth;
                    netd_auth.cap_count = 1;
                    netd_auth.caps[0].type = CAP_TYPE_MMIO;
                    netd_auth.caps[0].object_ptr = g_netd_ctrl.bar_pa;
                    netd_auth.caps[0].range_len = g_netd_ctrl.bar_size;
                    netd_auth.caps[0].rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE;
                    netd_auth.ipc_count = 0;
                    netd_auth.smmu_bind = 1;
                    // Mint the bounded MMIO authority over the BAR. netd fetches
                    // the write-once control block (BAR PA + virtio region
                    // offsets) with SYS_NET_CTRL_GET on every start, so a
                    // restarted instance re-learns the device geometry without a
                    // persistent kernel-mapped page.
                    if (cap_mint_template(netd_task->cspace,
                                          netd_auth.caps,
                                          netd_auth.cap_count) != 0) {
                        uart_puts("  [netd] cap_mint_template failed\n");
                        task_destroy(netd_task);
                        netd_task = 0;
                    } else {
                        (void)smmu_bind_task_caps(netd_task, netd_auth.caps,
                                                  netd_auth.cap_count);
                        int netd_svc = service_register(
                            "netd", netd_file->data, netd_file->size,
                            0, 0, &netd_auth, 3);
                        if (netd_svc >= 0) {
                            service_track_started("netd", netd_task->id);
                            uart_puts("  [netd] EL0 driver registered (MMIO cap)\n");
                        } else {
                            uart_puts("  [netd] service_register failed\n");
                        }
                    }
                }
            } else {
                uart_puts("  [netd] netd.elf missing from initrd\n");
            }
        }

        // EL0 virtio-blk driver (blkd): the kernel hands the device to blkd by
        // minting a bounded CAP_TYPE_MMIO over the virtio-blk BAR (the BAR the
        // kernel probed and assigned in blk_init). blkd fetches the write-once
        // control block (BAR PA + virtio region offsets) with SYS_BLK_CTRL_GET,
        // drives the device entirely from EL0 (queue setup, request DMA via its
        // own CAP_TYPE_SBUF), and services sector requests the kernel block
        // layer posts to a shared ring it registers with SYS_BLK_RING_REGISTER.
        // Supervised like netd: a crash in blkd clears the ring
        // (service_on_task_exit -> blkd_ring_clear) and the supervisor restarts
        // it with exactly the same MMIO authority.
        {
            const initrd_file_t *blkd_file = initrd_find("blkd.elf");
            if (blkd_file) {
                task_t *blkd_task_local = task_create_from_elf(
                    "blkd", blkd_file->data, blkd_file->size);
                if (!blkd_task_local) {
                    uart_puts("  [blkd] task_create_from_elf failed\n");
                } else if (g_blkd_ctrl.magic != BLKD_CTRL_MAGIC) {
                    uart_puts("  [blkd] control block not initialized\n");
                    task_destroy(blkd_task_local);
                } else {
                    blkd_task = blkd_task_local;
                    svc_authority_t blkd_auth;
                    blkd_auth.cap_count = 1;
                    blkd_auth.caps[0].type = CAP_TYPE_MMIO;
                    blkd_auth.caps[0].object_ptr = g_blkd_ctrl.bar_pa;
                    blkd_auth.caps[0].range_len = g_blkd_ctrl.bar_size;
                    blkd_auth.caps[0].rights = CAP_RIGHT_READ | CAP_RIGHT_WRITE;
                    blkd_auth.ipc_count = 0;
                    blkd_auth.smmu_bind = 1;
                    // Mint the bounded MMIO authority over the BAR. blkd fetches
                    // the write-once control block (BAR PA + virtio region
                    // offsets) with SYS_BLK_CTRL_GET on every start, so a
                    // restarted instance re-learns the device geometry without a
                    // persistent kernel-mapped page.
                    if (cap_mint_template(blkd_task->cspace,
                                          blkd_auth.caps,
                                          blkd_auth.cap_count) != 0) {
                        uart_puts("  [blkd] cap_mint_template failed\n");
                        task_destroy(blkd_task);
                        blkd_task = 0;
                    } else {
                        (void)smmu_bind_task_caps(blkd_task, blkd_auth.caps,
                                                  blkd_auth.cap_count);
                        int blkd_svc = service_register(
                            "blkd", blkd_file->data, blkd_file->size,
                            0, 0, &blkd_auth, 3);
                        if (blkd_svc >= 0) {
                            service_track_started("blkd", blkd_task->id);
                            uart_puts("  [blkd] EL0 driver registered (MMIO cap)\n");
                        } else {
                            uart_puts("  [blkd] service_register failed\n");
                        }
                    }
                }
            } else {
                uart_puts("  [blkd] blkd.elf missing from initrd\n");
            }
        }

        // EL0 virtio-input driver (inputd). The kernel probed both virtio-input
        // devices (keyboard + tablet) in input_init and filled the write-once
        // inputd_ctrl_t with each BAR's physical base + virtio region offsets.
        // inputd maps each BAR through its own bounded CAP_TYPE_MMIO capability
        // (two caps — one per device), translates raw events (keyboard layout/
        // modifiers, tablet absolute position + buttons), and posts them to a
        // registered inputd_ring_t event channel the GUI drains each frame. It
        // is supervised like the other EL0 drivers: a crash reincarnates it
        // with the same bounded authority.
        {
            const initrd_file_t *inputd_file = initrd_find("inputd.elf");
            if (inputd_file) {
                task_t *it = task_create_from_elf(
                    "inputd", inputd_file->data, inputd_file->size);
                if (!it) {
                    uart_puts("  [inputd] task_create_from_elf failed\n");
                } else if (g_input_ctrl.magic != INPUTD_CTRL_MAGIC ||
                           g_input_ctrl.dev_count == 0) {
                    uart_puts("  [inputd] control block not initialized\n");
                    task_destroy(it);
                } else {
                    inputd_task = it;
                    svc_authority_t inputd_auth;
                    inputd_auth.cap_count = g_input_ctrl.dev_count;
                    for (uint32_t i = 0; i < g_input_ctrl.dev_count; i++) {
                        inputd_auth.caps[i].type = CAP_TYPE_MMIO;
                        inputd_auth.caps[i].object_ptr =
                            g_input_ctrl.dev[i].bar_pa;
                        inputd_auth.caps[i].range_len =
                            g_input_ctrl.dev[i].bar_size;
                        inputd_auth.caps[i].rights =
                            CAP_RIGHT_READ | CAP_RIGHT_WRITE;
                    }
                    inputd_auth.ipc_count = 0;
                    inputd_auth.smmu_bind = 1;
                    if (cap_mint_template(inputd_task->cspace,
                                          inputd_auth.caps,
                                          inputd_auth.cap_count) != 0) {
                        uart_puts("  [inputd] cap_mint_template failed\n");
                        task_destroy(inputd_task);
                        inputd_task = 0;
                    } else {
                        (void)smmu_bind_task_caps(inputd_task, inputd_auth.caps,
                                                  inputd_auth.cap_count);
                        int inputd_svc = service_register(
                            "inputd", inputd_file->data, inputd_file->size,
                            0, 0, &inputd_auth, 3);
                        if (inputd_svc >= 0) {
                            service_track_started("inputd", inputd_task->id);
                            uart_puts("  [inputd] EL0 driver registered "
                                      "(2 MMIO caps)\n");
                        } else {
                            uart_puts("  [inputd] service_register failed\n");
                        }
                    }
                }
            } else {
                uart_puts("  [inputd] inputd.elf missing from initrd\n");
            }
        }

        // EL0 virtio-gpu driver (gpud). The kernel probed the virtio-gpu BAR in
        // gpu_init and allocated the framebuffer in gpu_create_framebuffer,
        // filling the write-once gpud_ctrl_t with the BAR physical base + virtio
        // region offsets and the kernel-owned framebuffer PA/geometry. gpud maps
        // the BAR through a bounded CAP_TYPE_MMIO capability, resolves the
        // framebuffer through its bounded CAP_TYPE_DMA_BUF swapchain capability,
        // attaches it as the scanout backing, and services flush requests the
        // GUI posts to a registered gpud_ring_t. It is supervised like the other
        // EL0 drivers: a crash reincarnates it, and because the framebuffer
        // stays kernel-owned only the flush ring swaps.
        {
            const initrd_file_t *gpud_file = initrd_find("gpud.elf");
            if (gpud_file) {
                task_t *gt = task_create_from_elf(
                    "gpud", gpud_file->data, gpud_file->size);
                if (!gt) {
                    uart_puts("  [gpud] task_create_from_elf failed\n");
                } else if (g_gpud_ctrl.magic != GPUD_CTRL_MAGIC ||
                           !g_gpud_ctrl.fb_pa) {
                    uart_puts("  [gpud] control block not initialized\n");
                    task_destroy(gt);
                } else {
                    gpud_task = gt;
                    svc_authority_t gpud_auth;
                    gpud_auth.cap_count = 2;
                    gpud_auth.caps[0].type = CAP_TYPE_MMIO;
                    gpud_auth.caps[0].object_ptr = g_gpud_ctrl.bar_pa;
                    gpud_auth.caps[0].range_len = g_gpud_ctrl.bar_size;
                    gpud_auth.caps[0].rights =
                        CAP_RIGHT_READ | CAP_RIGHT_WRITE;
                    // Capability-mediated zero-copy swapchain: the framebuffer
                    // is exposed as a bounded CAP_TYPE_DMA_BUF so gpud derives
                    // its physical address (SYS_CAP_PA) from the capability
                    // instead of trusting a raw address in the control block.
                    gpud_auth.caps[1].type = CAP_TYPE_DMA_BUF;
                    gpud_auth.caps[1].object_ptr = g_gpud_ctrl.fb_pa;
                    gpud_auth.caps[1].range_len =
                        (uint64_t)g_gpud_ctrl.fb_pages * 4096;
                    gpud_auth.caps[1].rights =
                        CAP_RIGHT_READ | CAP_RIGHT_WRITE;
                    gpud_auth.ipc_count = 0;
                    gpud_auth.smmu_bind = 1;
                    if (cap_mint_template(gpud_task->cspace,
                                          gpud_auth.caps,
                                          gpud_auth.cap_count) != 0) {
                        uart_puts("  [gpud] cap_mint_template failed\n");
                        task_destroy(gpud_task);
                        gpud_task = 0;
                    } else {
                        (void)smmu_bind_task_caps(gpud_task, gpud_auth.caps,
                                                  gpud_auth.cap_count);
                        int gpud_svc = service_register(
                            "gpud", gpud_file->data, gpud_file->size,
                            0, 0, &gpud_auth, 3);
                        if (gpud_svc >= 0) {
                            service_track_started("gpud", gpud_task->id);
                            uart_puts("  [gpud] EL0 driver registered "
                                      "(MMIO + swapchain DMA_BUF caps)\n");
                        } else {
                            uart_puts("  [gpud] service_register failed\n");
                        }
                    }
                }
            } else {
                uart_puts("  [gpud] gpud.elf missing from initrd\n");
            }
        }

        // EL0 compositor daemon (Roadmap 2.0 priority 3). The process that owns
        // the display: it composites a frame into a WSI dma-buf image and
        // presents it through the atomic KMS backend (SYS_GPU_PRESENT ->
        // GPUD_REQ_KMS -> gpud scans the buffer out). It needs the GPU BAR
        // CAP_TYPE_MMIO (the present syscall is gated on it); it does not map
        // the BAR itself (gpud drives the device). The compositor owns the
        // display, replacing the legacy in-kernel GUI scanout.
        {
            const initrd_file_t *cd_file = initrd_find("compositord.elf");
            if (cd_file) {
                task_t *ct = task_create_from_elf(
                    "compositord", cd_file->data, cd_file->size);
                if (!ct) {
                    uart_puts("  [compositord] task_create_from_elf failed\n");
                } else if (g_gpud_ctrl.magic != GPUD_CTRL_MAGIC ||
                           !g_gpud_ctrl.fb_pa) {
                    uart_puts("  [compositord] control block not initialized\n");
                    task_destroy(ct);
                } else {
                    compositord_task = ct;
                    svc_authority_t cd_auth;
                    cd_auth.cap_count = 1;
                    cd_auth.caps[0].type = CAP_TYPE_MMIO;
                    cd_auth.caps[0].object_ptr = g_gpud_ctrl.bar_pa;
                    cd_auth.caps[0].range_len = g_gpud_ctrl.bar_size;
                    cd_auth.caps[0].rights =
                        CAP_RIGHT_READ | CAP_RIGHT_WRITE;
                    cd_auth.ipc_count = 0;
                    cd_auth.smmu_bind = 0;   // presents through gpud, owns no stream
                    if (cap_mint_template(ct->cspace,
                                          cd_auth.caps,
                                          cd_auth.cap_count) != 0) {
                        uart_puts("  [compositord] cap_mint_template failed\n");
                        task_destroy(ct);
                        compositord_task = 0;
                    } else {
                        int cd_svc = service_register(
                            "compositord", cd_file->data, cd_file->size,
                            0, 0, &cd_auth, 3);
                        if (cd_svc >= 0) {
                            service_track_started("compositord", ct->id);
                            uart_puts("  [compositord] EL0 compositor "
                                      "registered (atomic KMS present)\n");
                        } else {
                            uart_puts("  [compositord] service_register failed\n");
                        }
                    }
                }
            } else {
                uart_puts("  [compositord] compositord.elf missing from initrd\n");
            }
        }

        // Runtime CSpace/revocation validation gate (captest). The kernel mints
        // a benign CAP_TYPE_SERVICE capability (full rights) into captest's
        // CSpace; captest then derives an attenuated child, proves derivation
        // cannot escalate, revokes a subtree (cascade) and verifies the
        // generation-tagged handles go stale — all through the user syscall
        // interface. This is the user-visible half of the CSpace validation
        // gates; the host cap tests cover the model in depth.
        {
            const initrd_file_t *captest_file = initrd_find("captest.elf");
            if (captest_file) {
                task_t *ct = task_create_from_elf(
                    "captest", captest_file->data, captest_file->size);
                if (!ct) {
                    uart_puts("  [captest] task_create_from_elf failed\n");
                } else {
                    svc_authority_t ct_auth;
                    ct_auth.cap_count = 1;
                    ct_auth.caps[0].type = CAP_TYPE_SERVICE;
                    ct_auth.caps[0].object_ptr = 0x1;   // opaque object id
                    ct_auth.caps[0].range_len = 0;
                    ct_auth.caps[0].rights =
                        CAP_RIGHT_READ | CAP_RIGHT_WRITE | CAP_RIGHT_EXEC |
                        CAP_RIGHT_DERIVE | CAP_RIGHT_REVOKE | CAP_RIGHT_DELEGATE;
                    ct_auth.ipc_count = 0;
                    ct_auth.smmu_bind = 0;
                    if (cap_mint_template(ct->cspace, ct_auth.caps,
                                          ct_auth.cap_count) != 0) {
                        uart_puts("  [captest] cap_mint_template failed\n");
                        task_destroy(ct);
                    } else if (task_install_ipc_endpoint(
                                   ct, console_ipc, 1,
                                   IPC_RIGHT_SEND) < 0) {
                        // captest prints its marker with puts (fd 1), which the
                        // kernel routes to the console service; give it the
                        // console send right like the shell has.
                        uart_puts("  [captest] console endpoint failed\n");
                        task_destroy(ct);
                    } else {
                        captest_task = ct;
                        uart_puts("  [captest] minted SERVICE cap\n");
                    }
                }
            } else {
                uart_puts("  [captest] captest.elf missing from initrd\n");
            }
        }

        uart_puts("  [elf] sh.elf size=");
        uart_putu(elf_file->size);
        uart_puts(" entry-loading...\n");
        ue = task_create_from_elf("U-shell", elf_file->data, elf_file->size);
        if (!ue) {
            uart_puts("  [elf] task_create_from_elf failed: ");
            uart_puts(elf_last_error());
            uart_puts("\n");
        } else {
            uart_puts("  [elf] U-shell created\n");
            if (!ue->cred || ue->cred->euid != DEFAULT_UID ||
                ue->cred->cap_effective != 0 || ue->cred->cap_permitted != 0) {
                panic("user task has unexpected privileges");
            }
            uart_puts("BRAINIX_CREDENTIAL_SELFTEST_OK\n");
            int shell_fd = task_install_ipc_endpoint(
                ue, console_ipc, 1,
                IPC_RIGHT_SEND | IPC_RIGHT_RECEIVE);
            if (shell_fd < 0) panic("failed to install shell IPC endpoint");
            int vfs_fd = task_install_ipc_endpoint(
                ue, vfs_ipc, 1, IPC_RIGHT_SEND | IPC_RIGHT_DELEGATE);
            if (vfs_fd != 4)
                panic("failed to install VFS client endpoint");
            syscall_console_configure(console_ipc);
        }
    } else {
        panic("console.elf, sh.elf, or vfsd.elf missing from initrd");
    }

    sched_add(ui);
    sched_add(vfs_service_task);
    sched_add(console_input_task);
    sched_add(console_output_task);
    if (uartd_task) sched_add(uartd_task);
    if (netd_task) sched_add(netd_task);
    if (blkd_task) sched_add(blkd_task);
    if (captest_task) sched_add(captest_task);
    if (inputd_task) sched_add(inputd_task);
    if (gpud_task) sched_add(gpud_task);
    // The EL0 compositor is parked: it owns the scanout only once its WSI
    // copy path is coherent with the kernel framebuffer on every platform.
    // The kernel remains the single scanout owner (one presenter, damage
    // tracking, per-rect cache clean). See docs/AUDIT-2026-12-19.md AUD-011.
    (void)compositord_task;
    sched_add(task_create("netboot", netboot_task));
    sched_add(task_create("blkboot", blkboot_task));
    sched_add(ue);
    if (ue && !sched_set_reaper(ue)) panic("failed to register init reaper");
//     sched_add(uf);

    uart_puts("  free pages after tasks: ");
    uart_putu(physmem_free_pages()); uart_puts("\n");

    uart_puts("[step 11] starting scheduler\n");
    uart_puts("  >> ICMP ping test active <<\n");
    uart_puts("BRAINIX_BOOT_OK: kernel initialization complete\n");

    // All global boot state (physmem, heap, initrd, drivers, run queue and
    // idle tasks) is ready. Release the APs directly into the scheduler.
    int online_cpus = smp_start_secondary_cpus();
    uart_puts("BRAINIX_SMP_BOOT_OK: online=");
    uart_putu((uint64_t)online_cpus);
    uart_puts(" sched=1\n");
    smp_release_secondaries();

    uart_puts("[vnc] Connecting to 10.0.2.2:5901...\n");
    // vnc_connect((const uint8_t[]){10,0,2,2}, 5901);
    sched_start();
    panic("sched_start returned");
}