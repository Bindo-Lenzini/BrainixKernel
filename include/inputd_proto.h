// BrainixKernel — include/inputd_proto.h
//
// Shared protocol between the kernel and the EL0 virtio-input driver (inputd).
// This is the ABI the kernel GUI input layer and the user-space driver agree
// on:
//
//  - inputd_ctrl_t: a write-once device control block the kernel fills (probe)
//    and inputd fetches with SYS_INPUT_CTRL_GET on every start. It describes up
//    to two virtio-input devices (dev[0] = keyboard, dev[1] = tablet/mouse) by
//    BAR physical base + virtio region offsets, so inputd can map each BAR
//    through a bounded CAP_TYPE_MMIO capability and drive the devices without
//    re-parsing PCI itself.
//
//  - inputd_ring_t: the inputd -> kernel event channel, owned by inputd (a
//    CAP_TYPE_SBUF it creates), mapped into both sides. It is a single-producer
//    (inputd) / single-consumer (kernel) ring: inputd translates raw virtio-input
//    events (keyboard layout/modifiers, tablet absolute position + buttons) into
//    inputd_evt_t and publishes them; the kernel GUI drains them each frame.
//    The producer index (head) and consumer index (tail) live on separate
//    64-byte cache lines so they never contend; the control fields sit on the
//    first line, the consumer index on the second, and events after them.
//
// inputd registers its ring with the kernel through SYS_INPUT_RING_REGISTER, so
// a restarted instance re-registers a fresh ring and the GUI resumes reading
// events without changing the supervisor.

#ifndef BRAINIX_INPUTD_PROTO_H
#define BRAINIX_INPUTD_PROTO_H

#include <stdint.h>

#define INPUTD_CTRL_MAGIC   0x494E5054u   // "INPT"
#define INPUTD_RING_MAGIC   0x494E5052u   // "INPR"
#define INPUTD_DEV_MAX      2             // [0] = keyboard, [1] = tablet/mouse

// One virtio-input device: BAR physical base + virtio region offsets within it.
typedef struct {
    uint32_t bar_size;      // BAR window size (bytes)
    uint32_t reserved0;
    uint64_t bar_pa;        // virtio-input BAR physical base
    uint64_t common_off;    // common cfg region offset in BAR
    uint64_t notify_off;    // notify region offset in BAR
    uint64_t device_off;    // device cfg region offset in BAR
    uint64_t isr_off;       // isr status region offset in BAR
    uint32_t notify_mult;   // notify region stride multiplier
    uint32_t reserved1;
} inputd_dev_ctrl_t;

// Device control block (kernel -> inputd, write-once, fetched via
// SYS_INPUT_CTRL_GET). dev_count is 1 if only the keyboard is present, 2 if the
// tablet is present too; inputd drives dev[0..dev_count-1].
typedef struct {
    uint32_t magic;         // INPUTD_CTRL_MAGIC
    uint32_t dev_count;     // number of present devices (1 or 2)
    inputd_dev_ctrl_t dev[INPUTD_DEV_MAX];
} inputd_ctrl_t;

// Events inputd posts to the kernel GUI.
#define INPUTD_EV_KEY   1   // value = one UTF-8 byte or a K_* control code
#define INPUTD_EV_MOUSE 2   // value = absolute x, y = absolute y

typedef struct {
    uint32_t type;      // INPUTD_EV_KEY / INPUTD_EV_MOUSE
    uint32_t value;     // KEY: char byte; MOUSE: absolute x
    uint32_t y;         // MOUSE: absolute y
    uint32_t buttons;   // MOUSE: bit0 = left button
} inputd_evt_t;

#define INPUTD_RING_SLOTS 64

// Line A (64 bytes, one cache line): written by inputd (producer), read by the
// kernel (consumer). head is inputd's next write index; layout_ru is the
// current keyboard layout so the GUI status bar can display it.
typedef struct {
    volatile uint32_t magic;     // INPUTD_RING_MAGIC
    volatile uint32_t state;     // 0 = init, 1 = ready, 2 = error
    volatile uint32_t head;      // inputd producer index
    volatile uint32_t layout_ru; // 1 if RU keyboard layout active
    volatile uint32_t crash_req; // 1 = supervisor crash test: inputd self-faults
    uint8_t pad[44];             // pad to exactly one 64-byte cache line
} inputd_ring_ctrl_t;

// Line B (64 bytes, one cache line): written by the kernel (consumer), read by
// inputd (producer). On its own cache line so head/tail never contend.
typedef struct {
    volatile uint32_t tail;      // kernel consumer index
    uint8_t pad[60];
} inputd_ring_cons_t;

typedef struct {
    inputd_ring_ctrl_t ctrl;     // 64 bytes, one cache line
    inputd_ring_cons_t cons;     // 64 bytes, one cache line
    inputd_evt_t evts[INPUTD_RING_SLOTS];   // 64 * 16 = 1024 bytes
} inputd_ring_t;

#endif // BRAINIX_INPUTD_PROTO_H
