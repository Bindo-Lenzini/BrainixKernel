// BrainixKernel — input.h
// EL0 virtio-input driver wiring (inputd) and the kernel GUI input API.
//
// The virtio-keyboard and virtio-tablet devices are driven by the supervised
// EL0 driver inputd, which owns both BARs (bounded CAP_TYPE_MMIO), translates
// raw events (keyboard layout/modifiers, absolute tablet position + buttons)
// and posts them to a shared inputd_ring_t. This layer performs the PCI probe +
// BAR assignment and fills the write-once inputd_ctrl_t, then exposes the same
// keyboard/mouse API the GUI used to get from the in-kernel drivers — but
// backed by the ring instead of direct device access:
//
//   kbd_poll()/mouse_poll()  -> inputd_poll(): drain the ring into kernel state
//   kbd_set_handler()        -> register the GUI's key handler
//   kbd_layout_ru/name()     -> current layout (inputd owns the toggle state)
//   mouse_x/y/pressed/down() -> kernel-cached state updated by inputd_poll
//
// The old in-kernel kbd.c/mouse.c drivers are removed from the build; this
// module is the kernel's only consumer of input events.
#ifndef BRAINIX_INPUT_H
#define BRAINIX_INPUT_H

#include <stdint.h>
#include <inputd_proto.h>

// Finds both virtio-input devices (keyboard 0x1052 #0, tablet 0x1052 #1),
// assigns their BARs, and fills g_input_ctrl (write-once, fetched by inputd via
// SYS_INPUT_CTRL_GET). Returns 1 if at least the keyboard was found.
int input_init(uint64_t ecam_base);

// ---- Kernel-side EL0 driver wiring (see input.c) ----
// inputd_ring_register / inputd_ring_clear attach/detach the event channel
// inputd registered (SYS_INPUT_RING_REGISTER) / that died. inputd_ready reports
// whether a live ring is attached (inputd_poll is a no-op until then).
void inputd_ring_register(uint64_t ring_pa);
void inputd_ring_clear(void);
int  inputd_ready(void);

// Supervisor crash test: arm inputd to self-fault on its next loop iteration
// (crash_req=1 on the registered ring). Returns 1 if armed, 0 if no ring.
int  inputd_crash_test(void);

// Drain the ring: publish keyboard chars to the handler and update the cached
// mouse position/buttons. Called from gui_frame (via kbd_poll/mouse_poll).
void inputd_poll(void);

// ---- Keyboard API (matches the old kbd.h) ----
void        kbd_poll(void);          // drains the inputd ring
void        kbd_set_handler(void (*handler)(char c));
int         kbd_layout_ru(void);
const char *kbd_layout_name(void);

// ---- Mouse API (matches the old mouse.h) ----
void mouse_poll(void);              // drains the inputd ring
int  mouse_x(void);
int mouse_y(void);
int mouse_left_pressed(void);   // 1 = was pressed since the last read
int mouse_left_down(void);      // 1 = held down now

#define MOUSE_W 12
#define MOUSE_H 18

// The write-once inputd device control block (both BARs + virtio region
// offsets), filled by input_init and copied to inputd by SYS_INPUT_CTRL_GET.
extern inputd_ctrl_t g_input_ctrl;

#endif // BRAINIX_INPUT_H
