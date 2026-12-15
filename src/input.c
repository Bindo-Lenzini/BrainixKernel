// BrainixKernel — input.c
//
// Kernel side of the EL0 virtio-input driver (inputd). The kernel no longer
// drives the keyboard/tablet: it probes PCI at boot to find both virtio-input
// BARs (keyboard 0x1052 #0, tablet 0x1052 #1) and their virtio region offsets,
// assigns the BARs, mints a CAP_TYPE_MMIO over each for the inputd task, fills
// a write-once inputd_ctrl_t, and hands it to inputd through
// SYS_INPUT_CTRL_GET. inputd translates raw events and posts them to an
// inputd_ring_t it allocates and registers with SYS_INPUT_RING_REGISTER; the
// kernel GUI input layer reaches it through PA_TO_KVA (all physical RAM is
// mapped in the high half, inner-shareable coherent with the user mapping).
//
// This module exposes the same keyboard/mouse API the GUI used to get from the
// in-kernel kbd.c/mouse.c drivers, but backed by the ring: inputd_poll drains
// events into kernel state (keyboard chars -> handler, absolute tablet position
// + buttons -> cached mouse state) and the kbd_*/mouse_* accessors read that
// state. The old in-kernel drivers are removed from the build.

#include <stdint.h>
#include "input.h"
#include "pci.h"
#include "mmu.h"
#include "spinlock.h"

extern void uart_puts(const char *s);
extern void uart_puthex(uint64_t v);
extern void uart_putu(uint64_t v);

static inline void dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static void cache_invalidate(void *addr, uint64_t len) {
    uint64_t a = (uint64_t)addr & ~63ull;
    uint64_t end = ((uint64_t)addr + len + 63) & ~63ull;
    while (a < end) { __asm__ volatile("dc ivac, %0" :: "r"(a)); a += 64; }
    dsb_sy();
}
static void cache_clean(void *addr, uint64_t len) {
    uint64_t a = (uint64_t)addr & ~63ull;
    uint64_t end = ((uint64_t)addr + len + 63) & ~63ull;
    while (a < end) { __asm__ volatile("dc cvac, %0" :: "r"(a)); a += 64; }
    dsb_sy();
}

// ---------------------------------------------------------------------------
// Event channel (registered by inputd). Guarded by a spinlock so the GUI input
// layer never races an inputd death/restart that changes the ring. An inputd
// instance owns the ring sbuf; on death it is detached here
// (service_on_task_exit -> inputd_ring_clear) before the task's CSpace (and the
// sbuf) is destroyed on reap.
// ---------------------------------------------------------------------------
static spinlock_t g_ring_lock = SPINLOCK_INIT;
static inputd_ring_t *g_ring;   // KVA of the registered ring, or 0

// Write-once control block for the EL0 virtio-input driver (inputd). The kernel
// probes PCI and fills this before inputd is created; inputd fetches it through
// SYS_INPUT_CTRL_GET.
inputd_ctrl_t g_input_ctrl;

// Cached input state the GUI reads (filled by inputd_poll from the ring).
static int g_mouse_x = 640;
static int g_mouse_y = 400;
static int g_mouse_left_pressed = 0;
static int g_mouse_left_down = 0;
static void (*g_kbd_handler)(char c) = 0;

// Fill one inputd_dev_ctrl_t by probing a virtio-input BAR at (b,d,f). Returns
// 1 if the common/notify/device regions were found.
static int fill_dev_ctrl(uint64_t ecam_base, int b, int d, int f,
                         uint64_t bar_addr, inputd_dev_ctrl_t *dev) {
    uint32_t bar4 = pci_cfg_read32(ecam_base, b, d, f, 0x10 + 4 * 4);
    if ((bar4 & ~0xFull) == 0) {
        pci_assign_bar64(ecam_base, b, d, f, 4, bar_addr);
        dsb_sy();
    }
    uint16_t cmd = pci_cfg_read16(ecam_base, b, d, f, 0x04);
    cmd |= 0x2 | 0x4;
    pci_cfg_write16(ecam_base, b, d, f, 0x04, cmd);

    uint64_t bar_pa = pci_bar_base(ecam_base, b, d, f, 4);
    dev->bar_pa = bar_pa;
    dev->bar_size = 0x4000;   // QEMU virtio-input-pci BAR window
    dev->common_off = 0;
    dev->notify_off = 0;
    dev->device_off = 0;
    dev->isr_off = 0;
    dev->notify_mult = 0;
    int have_common = 0, have_notify = 0, have_device = 0;

    // Parse the virtio caps to get the region offsets within the BAR.
    uint8_t cap_ptr = pci_cfg_read8(ecam_base, b, d, f, 0x34) & 0xFC;
    while (cap_ptr != 0) {
        uint8_t cap_id = pci_cfg_read8(ecam_base, b, d, f, cap_ptr);
        if (cap_id == 0x09) {
            uint8_t cfg_type = pci_cfg_read8(ecam_base, b, d, f, cap_ptr + 3);
            uint8_t bar_idx  = pci_cfg_read8(ecam_base, b, d, f, cap_ptr + 4);
            uint32_t offset  = pci_cfg_read32(ecam_base, b, d, f, cap_ptr + 8);
            if (bar_idx <= 5) {
                if (cfg_type == 1) { dev->common_off = offset; have_common = 1; }
                if (cfg_type == 2) {
                    dev->notify_off = offset;
                    dev->notify_mult = pci_cfg_read32(ecam_base, b, d, f,
                                                      cap_ptr + 16);
                    have_notify = 1;
                }
                if (cfg_type == 3) dev->isr_off = offset;
                if (cfg_type == 4) { dev->device_off = offset; have_device = 1; }
            }
        }
        cap_ptr = pci_cfg_read8(ecam_base, b, d, f, cap_ptr + 1) & 0xFC;
    }
    return have_common && have_notify && have_device;
}

int input_init(uint64_t ecam_base) {
    inputd_ctrl_t *ctrl = &g_input_ctrl;
    ctrl->magic = INPUTD_CTRL_MAGIC;
    ctrl->dev_count = 0;

    // Keyboard (virtio-input #0).
    int b, d, f;
    if (pci_find_device(ecam_base, 0x1AF4, 0x1052, &b, &d, &f)) {
        if (fill_dev_ctrl(ecam_base, b, d, f, 0x10100000ull,
                          &ctrl->dev[ctrl->dev_count])) {
            uart_puts("  [input] keyboard BAR pa=");
            uart_puthex(ctrl->dev[ctrl->dev_count].bar_pa);
            uart_puts("\n");
            ctrl->dev_count++;
        }
    } else {
        uart_puts("  [input] virtio-keyboard (0x1052) not found\n");
    }

    // Tablet/mouse (virtio-input #1).
    if (pci_find_device_nth(ecam_base, 0x1AF4, 0x1052, 1, &b, &d, &f)) {
        if (fill_dev_ctrl(ecam_base, b, d, f, 0x10200000ull,
                          &ctrl->dev[ctrl->dev_count])) {
            uart_puts("  [input] tablet BAR pa=");
            uart_puthex(ctrl->dev[ctrl->dev_count].bar_pa);
            uart_puts("\n");
            ctrl->dev_count++;
        }
    } else {
        uart_puts("  [input] virtio-tablet not found\n");
    }

    if (ctrl->dev_count == 0) return 0;
    return 1;
}

// ---- Kernel-side EL0 driver wiring ----

void inputd_ring_register(uint64_t ring_pa) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    g_ring = ring_pa ? (inputd_ring_t *)PA_TO_KVA(ring_pa) : 0;
    spinlock_unlock_irqrestore(&g_ring_lock, st);
}

void inputd_ring_clear(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    g_ring = 0;
    spinlock_unlock_irqrestore(&g_ring_lock, st);
}

int inputd_ready(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    int r = g_ring != 0;
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return r;
}

int inputd_crash_test(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    inputd_ring_t *r = g_ring;
    if (!r) { spinlock_unlock_irqrestore(&g_ring_lock, st); return 0; }
    r->ctrl.crash_req = 1;
    cache_clean(&r->ctrl, sizeof(inputd_ring_ctrl_t));
    spinlock_unlock_irqrestore(&g_ring_lock, st);
    return 1;
}

// Drain the event ring into kernel state. Called from gui_frame (once per
// frame, via kbd_poll/mouse_poll). Non-blocking: publishes whatever inputd has
// produced so far.
void inputd_poll(void) {
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_ring_lock);
    inputd_ring_t *r = g_ring;
    if (!r) {
        spinlock_unlock_irqrestore(&g_ring_lock, st);
        return;
    }
    cache_invalidate(&r->ctrl, sizeof(inputd_ring_ctrl_t));
    uint32_t head = r->ctrl.head;
    uint32_t tail = r->cons.tail;
    if (tail != head) {
        while (tail != head) {
            uint32_t slot = tail % INPUTD_RING_SLOTS;
            cache_invalidate(&r->evts[slot], sizeof(inputd_evt_t));
            inputd_evt_t *e = &r->evts[slot];
            if (e->type == INPUTD_EV_KEY) {
                if (g_kbd_handler) g_kbd_handler((char)(e->value & 0xFF));
            } else if (e->type == INPUTD_EV_MOUSE) {
                g_mouse_x = (int)e->value;
                g_mouse_y = (int)e->y;
                int down = (e->buttons & 1) != 0;
                if (down && !g_mouse_left_down) g_mouse_left_pressed = 1;
                g_mouse_left_down = down;
            }
            tail++;
        }
        r->cons.tail = tail;
        cache_clean(&r->cons, sizeof(inputd_ring_cons_t));
    }
    spinlock_unlock_irqrestore(&g_ring_lock, st);
}

// ---- Keyboard API ----

void kbd_poll(void) { inputd_poll(); }

void kbd_set_handler(void (*handler)(char c)) { g_kbd_handler = handler; }

int kbd_layout_ru(void) {
    if (!g_ring) return 0;
    cache_invalidate(&g_ring->ctrl, sizeof(inputd_ring_ctrl_t));
    return g_ring->ctrl.layout_ru != 0;
}
const char *kbd_layout_name(void) { return kbd_layout_ru() ? "RU" : "EN"; }

// ---- Mouse API ----

void mouse_poll(void) { inputd_poll(); }

int mouse_x(void) { return g_mouse_x; }
int mouse_y(void) { return g_mouse_y; }
int mouse_left_pressed(void) {
    int v = g_mouse_left_pressed;
    g_mouse_left_pressed = 0;
    return v;
}
int mouse_left_down(void) { return g_mouse_left_down; }
