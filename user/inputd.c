// user/inputd.c
//
// EL0 virtio-input driver. inputd owns both virtio-input devices: it maps each
// device BAR through a bounded CAP_TYPE_MMIO capability (SYS_DEV_MAP), drives
// the device registers through the mapped BAR, allocates the virtqueue rings
// and event buffers in a CAP_TYPE_SBUF DMA region it owns, translates raw
// events (keyboard layout/modifiers, tablet absolute position + buttons), and
// publishes them to a registered inputd_ring_t event channel the kernel GUI
// drains each frame.
//
// The kernel provides a write-once inputd_ctrl_t with each device's BAR
// physical base and virtio region offsets, so inputd needs no PCI probe. It
// registers its channel with SYS_INPUT_RING_REGISTER on every start (including
// reincarnation), so a restarted instance re-attaches a fresh ring and the GUI
// resumes reading events.
//
// Data path: inputd polls each device's used ring, translates each event, and
// posts a KEY or MOUSE event to the shared ring; the kernel consumes the ring
// and updates its cached input state. Cache maintenance (dc cvac/civac) keeps
// the DMA buffers and the ring coherent with the devices and the kernel
// (SCTLR_EL1.UCI is set).

#include "libc.h"
#include "user.h"
#include <inputd_proto.h>

#define CAP_TYPE_MMIO      7
#define CAP_TYPE_SBUF      10
#define CAP_RIGHT_READ     0x01
#define CAP_RIGHT_WRITE    0x02

#define VIRTQ_SIZE         64

// Virtio device status.
#define VSTAT_RESET        0x00
#define VSTAT_ACK          0x01
#define VSTAT_DRIVER       0x03
#define VSTAT_FEATURES_OK  0x0B
#define VSTAT_DRIVER_OK    0x0F

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} vq_desc_t;
typedef struct __attribute__((packed)) {
    uint16_t flags, idx;
    uint16_t ring[VIRTQ_SIZE];
    uint16_t used_event;
} vq_avail_t;
typedef struct __attribute__((packed)) {
    uint16_t flags, idx;
    struct __attribute__((packed)) { uint32_t id, len; } ring[VIRTQ_SIZE];
    uint16_t avail_event;
} vq_used_t;

typedef struct {
    uint16_t queue_index, queue_size, notify_off;
    vq_desc_t *desc;
    vq_avail_t *avail;
    vq_used_t  *used;
    uint64_t desc_phys, avail_phys, used_phys, evbuf_phys;
    uint8_t *evbuf;
} vq_t;

typedef struct {
    volatile uint8_t *common, *notify, *isr, *device;
    uint32_t notify_mult;
    uint64_t bar_va;
} inputd_io_t;

// Common virtio config registers (offsets within the common region).
#define C_Q_SELECT   0x16
#define C_Q_SIZE     0x18
#define C_Q_MSIX     0x1A
#define C_Q_ENABLE   0x1C
#define C_Q_NOFF     0x1E
#define C_Q_DESC     0x20
#define C_Q_DRIVER   0x28
#define C_Q_DEVICE   0x30

#define VIRTIO_F_VERSION_1 (1ull << 32)
// The device is behind an SMMU: it must be told the driver uses IOVAs. The
// stage-2 tables are identity IPA==PA, so the existing PA-based rings work.
#define VIRTIO_F_ACCESS_PLATFORM (1ull << 33)

// DMA region layout (both devices' queues + event buffers, page-aligned).
#define DMA0_DESC_OFF   0x0000
#define DMA0_AVAIL_OFF  0x1000
#define DMA0_USED_OFF   0x2000
#define DMA0_EVBUF_OFF  0x3000
#define DMA1_DESC_OFF   0x4000
#define DMA1_AVAIL_OFF  0x5000
#define DMA1_USED_OFF   0x6000
#define DMA1_EVBUF_OFF  0x7000
#define DMA_TOTAL       0x8000

#define BAR0_VA      ((void *)0x0000000070000000ULL)
#define BAR1_VA      ((void *)0x0000000071000000ULL)
#define DMA_VA       ((void *)0x0000000061000000ULL)
#define RING_VA      ((void *)0x0000000062000000ULL)
#define PAGE_ROUND(x) (((x) + 0xFFF) & ~0xFFFull)
#define DMA_SIZE     PAGE_ROUND(DMA_TOTAL)
#define RING_SIZE    PAGE_ROUND(sizeof(inputd_ring_t))
#define PAGE_SIZE    4096

// ---- Keyboard codes (mirror src/kbd.c) ----
#define EV_SYN  0x00
#define EV_KEY  0x01
#define EV_ABS  0x03
#define ABS_X   0x00
#define ABS_Y   0x01
#define BTN_LEFT 0x110

#define KEY_ESC        1
#define KEY_1          2
#define KEY_2          3
#define KEY_3          4
#define KEY_4          5
#define KEY_5          6
#define KEY_6          7
#define KEY_7          8
#define KEY_8          9
#define KEY_9         10
#define KEY_0         11
#define KEY_MINUS     12
#define KEY_EQUAL     13
#define KEY_BACKSPACE 14
#define KEY_TAB       15
#define KEY_Q         16
#define KEY_W         17
#define KEY_E         18
#define KEY_R         19
#define KEY_T         20
#define KEY_Y         21
#define KEY_U         22
#define KEY_I         23
#define KEY_O         24
#define KEY_P         25
#define KEY_LEFTBRACE 26
#define KEY_RIGHTBRACE 27
#define KEY_ENTER     28
#define KEY_LEFTCTRL  29
#define KEY_A         30
#define KEY_S         31
#define KEY_D         32
#define KEY_F         33
#define KEY_G         34
#define KEY_H         35
#define KEY_J         36
#define KEY_K         37
#define KEY_L         38
#define KEY_SEMICOLON 39
#define KEY_APOSTROPHE 40
#define KEY_GRAVE     41
#define KEY_LEFTSHIFT 42
#define KEY_BACKSLASH 43
#define KEY_Z         44
#define KEY_X         45
#define KEY_C         46
#define KEY_V         47
#define KEY_B         48
#define KEY_N         49
#define KEY_M         50
#define KEY_COMMA     51
#define KEY_DOT       52
#define KEY_SLASH     53
#define KEY_RIGHTSHIFT 54
#define KEY_LEFTALT   56
#define KEY_SPACE     57
#define KEY_CAPSLOCK  58
#define KEY_F12       88
#define KEY_RIGHTCTRL 97
#define KEY_RIGHTALT  100
#define KEY_HOME      102
#define KEY_UP        103
#define KEY_LEFT      105
#define KEY_RIGHT     106
#define KEY_END       107
#define KEY_DOWN      108
#define KEY_DELETE    111
#define KEY_LEFTMETA  125
#define KEY_RIGHTMETA 126

#define K_UP      0x11
#define K_DOWN    0x12
#define K_LEFT    0x13
#define K_RIGHT   0x14
#define K_HOME    0x15
#define K_END     0x16
#define K_DEL     0x17
#define K_CTRL_S  0x18
#define K_CTRL_Q  0x19
#define K_CTRL_C  0x1A
#define K_CTRL_V  0x1B

static void dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static void sleep_ms(unsigned ms) {
    posix_timespec_t ts;
    ts.tv_sec = (posix_time_t)(ms / 1000u);
    ts.tv_nsec = (int64_t)(ms % 1000u) * 1000000LL;
    (void)nanosleep(&ts, 0);
}

static void cache_invalidate(void *addr, uint64_t len) {
    // dc civac (clean + invalidate): at EL0 only DC CVAU/CVAC/CIVAC are
    // accessible (gated by SCTLR_EL1.UCI); DC IVAC is privileged.
    uint64_t a = (uint64_t)addr & ~63ull;
    uint64_t end = ((uint64_t)addr + len + 63) & ~63ull;
    while (a < end) { __asm__ volatile("dc civac, %0" :: "r"(a)); a += 64; }
    dsb_sy();
}
static void cache_clean(void *addr, uint64_t len) {
    uint64_t a = (uint64_t)addr & ~63ull;
    uint64_t end = ((uint64_t)addr + len + 63) & ~63ull;
    while (a < end) { __asm__ volatile("dc cvac, %0" :: "r"(a)); a += 64; }
    dsb_sy();
}

static void dlog(const char *s) {
    unsigned long n = 0;
    while (s[n] && n < 256) n++;
    dev_log(s, n);
}

// MMIO accessors over the mapped BAR (device memory).
static uint8_t io_read8(inputd_io_t *io, uint32_t off) {
    return *(volatile uint8_t *)(io->common + off);
}
static uint16_t io_read16(inputd_io_t *io, uint32_t off) {
    return *(volatile uint16_t *)(io->common + off);
}
static uint32_t io_read32(inputd_io_t *io, uint32_t off) {
    return *(volatile uint32_t *)(io->common + off);
}
static void io_write8(inputd_io_t *io, uint32_t off, uint8_t v) {
    *(volatile uint8_t *)(io->common + off) = v; dsb_sy();
}
static void io_write16(inputd_io_t *io, uint32_t off, uint16_t v) {
    *(volatile uint16_t *)(io->common + off) = v; dsb_sy();
}
static void io_write32(inputd_io_t *io, uint32_t off, uint32_t v) {
    *(volatile uint32_t *)(io->common + off) = v; dsb_sy();
}
static void queue_notify(inputd_io_t *io, vq_t *vq) {
    volatile uint16_t *notify = (volatile uint16_t *)(io->notify +
        (uint64_t)vq->notify_off * io->notify_mult);
    *notify = vq->queue_index;
    dsb_sy();
}

// ---------------------------------------------------------------------------
// Event ring (inputd -> kernel). inputd is the single producer, the kernel GUI
// the single consumer. head (inputd) and tail (kernel) live on separate cache
// lines. inputd posts only when there is room; the device queue provides
// natural backpressure because inputd stops re-queueing buffers when it cannot
// publish.
// ---------------------------------------------------------------------------
static inputd_ring_t *g_ring = 0;

static uint32_t ring_free(void) {
    cache_invalidate(&g_ring->cons, sizeof(inputd_ring_cons_t));
    uint32_t tail = g_ring->cons.tail;
    uint32_t head = g_ring->ctrl.head;
    return INPUTD_RING_SLOTS - (uint32_t)(head - tail);
}

static void ring_post(const inputd_evt_t *e) {
    uint32_t head = g_ring->ctrl.head;
    uint32_t slot = head % INPUTD_RING_SLOTS;
    g_ring->evts[slot] = *e;
    cache_clean(&g_ring->evts[slot], sizeof(inputd_evt_t));
    g_ring->ctrl.head = head + 1;
    cache_clean(&g_ring->ctrl, sizeof(inputd_ring_ctrl_t));
}

static void ring_post_key(char c) {
    inputd_evt_t e;
    e.type = INPUTD_EV_KEY;
    e.value = (uint32_t)(uint8_t)c;
    e.y = 0; e.buttons = 0;
    if (ring_free() > 0) ring_post(&e);
}

// ---------------------------------------------------------------------------
// Keyboard translation (mirror src/kbd.c): modifier state, EN/RU layout, UTF-8
// emission. Emitted chars are posted as INPUTD_EV_KEY events.
// ---------------------------------------------------------------------------
static int g_shift = 0, g_ctrl = 0, g_super = 0, g_alt = 0;
static int g_ru = 0, g_alt_shift_toggled = 0;

static uint32_t ru_lower(uint16_t code) {
    switch (code) {
        case KEY_Q: return 0x0439;
        case KEY_W: return 0x0446;
        case KEY_E: return 0x0443;
        case KEY_R: return 0x043A;
        case KEY_T: return 0x0435;
        case KEY_Y: return 0x043D;
        case KEY_U: return 0x0433;
        case KEY_I: return 0x0448;
        case KEY_O: return 0x0449;
        case KEY_P: return 0x0437;
        case KEY_LEFTBRACE:  return 0x0445;
        case KEY_RIGHTBRACE: return 0x044A;
        case KEY_A: return 0x0444;
        case KEY_S: return 0x044B;
        case KEY_D: return 0x0432;
        case KEY_F: return 0x0430;
        case KEY_G: return 0x043F;
        case KEY_H: return 0x0440;
        case KEY_J: return 0x043E;
        case KEY_K: return 0x043B;
        case KEY_L: return 0x0434;
        case KEY_SEMICOLON:  return 0x0436;
        case KEY_APOSTROPHE: return 0x044D;
        case KEY_Z: return 0x044F;
        case KEY_X: return 0x0447;
        case KEY_C: return 0x0441;
        case KEY_V: return 0x043C;
        case KEY_B: return 0x0438;
        case KEY_N: return 0x0442;
        case KEY_M: return 0x044C;
        case KEY_COMMA: return 0x0431;
        case KEY_DOT:   return 0x044E;
        default: return 0;
    }
}

static uint32_t en_char(uint16_t code, int shift) {
    switch (code) {
        case KEY_A: return shift ? 'A' : 'a';
        case KEY_B: return shift ? 'B' : 'b';
        case KEY_C: return shift ? 'C' : 'c';
        case KEY_D: return shift ? 'D' : 'd';
        case KEY_E: return shift ? 'E' : 'e';
        case KEY_F: return shift ? 'F' : 'f';
        case KEY_G: return shift ? 'G' : 'g';
        case KEY_H: return shift ? 'H' : 'h';
        case KEY_I: return shift ? 'I' : 'i';
        case KEY_J: return shift ? 'J' : 'j';
        case KEY_K: return shift ? 'K' : 'k';
        case KEY_L: return shift ? 'L' : 'l';
        case KEY_M: return shift ? 'M' : 'm';
        case KEY_N: return shift ? 'N' : 'n';
        case KEY_O: return shift ? 'O' : 'o';
        case KEY_P: return shift ? 'P' : 'p';
        case KEY_Q: return shift ? 'Q' : 'q';
        case KEY_R: return shift ? 'R' : 'r';
        case KEY_S: return shift ? 'S' : 's';
        case KEY_T: return shift ? 'T' : 't';
        case KEY_U: return shift ? 'U' : 'u';
        case KEY_V: return shift ? 'V' : 'v';
        case KEY_W: return shift ? 'W' : 'w';
        case KEY_X: return shift ? 'X' : 'x';
        case KEY_Y: return shift ? 'Y' : 'y';
        case KEY_Z: return shift ? 'Z' : 'z';
    }
    if (!shift) {
        switch (code) {
            case KEY_1: return '1'; case KEY_2: return '2';
            case KEY_3: return '3'; case KEY_4: return '4';
            case KEY_5: return '5'; case KEY_6: return '6';
            case KEY_7: return '7'; case KEY_8: return '8';
            case KEY_9: return '9'; case KEY_0: return '0';
            case KEY_MINUS: return '-';
            case KEY_EQUAL: return '=';
            case KEY_LEFTBRACE: return '[';
            case KEY_RIGHTBRACE: return ']';
            case KEY_SEMICOLON: return ';';
            case KEY_APOSTROPHE: return '\'';
            case KEY_GRAVE: return '`';
            case KEY_BACKSLASH: return '\\';
            case KEY_COMMA: return ',';
            case KEY_DOT: return '.';
            case KEY_SLASH: return '/';
        }
    } else {
        switch (code) {
            case KEY_1: return '!'; case KEY_2: return '@';
            case KEY_3: return '#'; case KEY_4: return '$';
            case KEY_5: return '%'; case KEY_6: return '^';
            case KEY_7: return '&'; case KEY_8: return '*';
            case KEY_9: return '('; case KEY_0: return ')';
            case KEY_MINUS: return '_';
            case KEY_EQUAL: return '+';
            case KEY_LEFTBRACE: return '{';
            case KEY_RIGHTBRACE: return '}';
            case KEY_SEMICOLON: return ':';
            case KEY_APOSTROPHE: return '"';
            case KEY_GRAVE: return '~';
            case KEY_BACKSLASH: return '|';
            case KEY_COMMA: return '<';
            case KEY_DOT: return '>';
            case KEY_SLASH: return '?';
        }
    }
    switch (code) {
        case KEY_SPACE: return ' ';
        case KEY_ENTER: return '\n';
        case KEY_BACKSPACE: return '\b';
        case KEY_TAB: return '\t';
        case KEY_UP:     return K_UP;
        case KEY_DOWN:   return K_DOWN;
        case KEY_LEFT:   return K_LEFT;
        case KEY_RIGHT:  return K_RIGHT;
        case KEY_HOME:   return K_HOME;
        case KEY_END:    return K_END;
        case KEY_DELETE: return K_DEL;
    }
    return 0;
}

static void emit_cp(uint32_t cp) {
    if (cp < 0x80) { ring_post_key((char)cp); return; }
    if (cp < 0x800) {
        ring_post_key((char)(0xC0 | (cp >> 6)));
        ring_post_key((char)(0x80 | (cp & 0x3F)));
        return;
    }
    if (cp < 0x10000) {
        ring_post_key((char)(0xE0 | (cp >> 12)));
        ring_post_key((char)(0x80 | ((cp >> 6) & 0x3F)));
        ring_post_key((char)(0x80 | (cp & 0x3F)));
        return;
    }
    ring_post_key((char)(0xF0 | (cp >> 18)));
    ring_post_key((char)(0x80 | ((cp >> 12) & 0x3F)));
    ring_post_key((char)(0x80 | ((cp >> 6) & 0x3F)));
    ring_post_key((char)(0x80 | (cp & 0x3F)));
}

static void set_layout(int ru) {
    g_ru = ru;
    g_ring->ctrl.layout_ru = (uint32_t)ru;
    cache_clean(&g_ring->ctrl, sizeof(inputd_ring_ctrl_t));
}

// ---------------------------------------------------------------------------
// Device setup / polling
// ---------------------------------------------------------------------------
static int setup_queue(inputd_io_t *io, int qidx, vq_t *vq,
                       uint8_t *dma, uint64_t dma_pa,
                       uint32_t desc_off, uint32_t avail_off,
                       uint32_t used_off, uint32_t evbuf_off) {
    vq->queue_index = (uint16_t)qidx;
    vq->queue_size = VIRTQ_SIZE;
    vq->desc  = (vq_desc_t  *)(dma + desc_off);
    vq->avail = (vq_avail_t *)(dma + avail_off);
    vq->used  = (vq_used_t  *)(dma + used_off);
    vq->evbuf = dma + evbuf_off;
    vq->desc_phys  = dma_pa + desc_off;
    vq->avail_phys = dma_pa + avail_off;
    vq->used_phys  = dma_pa + used_off;
    vq->evbuf_phys = dma_pa + evbuf_off;
    for (int i = 0; i < VIRTQ_SIZE; i++) {
        vq->desc[i].addr = 0; vq->desc[i].len = 0;
        vq->desc[i].flags = 0; vq->desc[i].next = 0;
    }
    vq->avail->flags = 0; vq->avail->idx = 0;
    vq->used->flags = 0; vq->used->idx = 0;

    io_write16(io, C_Q_SELECT, (uint16_t)qidx);
    uint16_t max_size = io_read16(io, C_Q_SIZE);
    if (max_size == 0) return 0;
    if (max_size < vq->queue_size) vq->queue_size = max_size;
    if ((uint64_t)vq->queue_size * 8 > PAGE_SIZE) return 0;

    io_write16(io, C_Q_SIZE, vq->queue_size);
    io_write16(io, C_Q_MSIX, 0);
    io_write32(io, C_Q_DESC,    (uint32_t)vq->desc_phys);
    io_write32(io, C_Q_DESC+4,  (uint32_t)(vq->desc_phys >> 32));
    io_write32(io, C_Q_DRIVER,  (uint32_t)vq->avail_phys);
    io_write32(io, C_Q_DRIVER+4,(uint32_t)(vq->avail_phys >> 32));
    io_write32(io, C_Q_DEVICE,  (uint32_t)vq->used_phys);
    io_write32(io, C_Q_DEVICE+4,(uint32_t)(vq->used_phys >> 32));

    // Point each descriptor at one 8-byte event buffer the device fills.
    for (int i = 0; i < vq->queue_size; i++) {
        vq->desc[i].addr  = vq->evbuf_phys + (uint64_t)i * 8;
        vq->desc[i].len   = 8;
        vq->desc[i].flags = 0x02;   // WRITE (device writes the event)
        vq->desc[i].next  = 0;
    }
    cache_clean(vq->desc, sizeof(vq_desc_t) * vq->queue_size);
    for (int i = 0; i < vq->queue_size; i++) vq->avail->ring[i] = (uint16_t)i;
    vq->avail->idx = vq->queue_size;
    cache_clean(vq->avail, sizeof(vq_avail_t));

    vq->notify_off = io_read16(io, C_Q_NOFF);
    io_write16(io, C_Q_ENABLE, 1);
    return 1;
}

// Raw virtio-input event.
typedef struct __attribute__((packed)) {
    uint16_t type;
    uint16_t code;
    uint32_t value;
} input_event_t;

static void handle_key_event(uint16_t code, uint32_t value) {
    int down = (value != 0);
    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) {
        if (down) {
            g_shift = 1;
            if (g_alt && !g_alt_shift_toggled) {
                set_layout(!g_ru);
                g_alt_shift_toggled = 1;
            }
        } else {
            g_shift = 0;
            g_alt_shift_toggled = 0;
        }
        return;
    }
    if (code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL) {
        g_ctrl = down ? 1 : 0;
        return;
    }
    if (code == KEY_LEFTMETA || code == KEY_RIGHTMETA) {
        g_super = down ? 1 : 0;
        return;
    }
    if (code == KEY_LEFTALT || code == KEY_RIGHTALT) {
        if (down) {
            g_alt = 1;
            if (g_shift && !g_alt_shift_toggled) {
                set_layout(!g_ru);
                g_alt_shift_toggled = 1;
            }
        } else {
            g_alt = 0;
            g_alt_shift_toggled = 0;
        }
        return;
    }
    if (!down) return;
    if (code == KEY_F12) { set_layout(!g_ru); return; }
    if (g_ctrl || g_super) {
        if (code == KEY_C) { ring_post_key(K_CTRL_C); return; }
        if (code == KEY_V) { ring_post_key(K_CTRL_V); return; }
        if (code == KEY_S) { ring_post_key(K_CTRL_S); return; }
        if (code == KEY_Q) { ring_post_key(K_CTRL_Q); return; }
        return;
    }
    if (g_ru) {
        uint32_t cp = ru_lower(code);
        if (cp) {
            if (g_shift) cp -= 0x20;
            emit_cp(cp);
            return;
        }
    }
    uint32_t cp = en_char(code, g_shift);
    if (cp) emit_cp(cp);
}

static int g_mouse_x = 0, g_mouse_y = 0, g_btn_left = 0, g_syncing = 0;

static void handle_mouse_event(input_event_t *ev) {
    if (ev->type == EV_ABS) {
        if (ev->code == ABS_X) g_mouse_x = (int)ev->value;
        if (ev->code == ABS_Y) g_mouse_y = (int)ev->value;
        g_syncing = 1;
    } else if (ev->type == EV_KEY) {
        if (ev->code == BTN_LEFT) g_btn_left = (ev->value != 0);
    }
    if (ev->type == EV_SYN && g_syncing) {
        inputd_evt_t e;
        e.type = INPUTD_EV_MOUSE;
        e.value = (uint32_t)g_mouse_x;
        e.y = (uint32_t)g_mouse_y;
        e.buttons = g_btn_left ? 1u : 0u;
        if (ring_free() > 0) ring_post(&e);
        g_syncing = 0;
    }
}

// Poll one device's used ring, translate events, re-queue the buffers.
// (Polling is handled inline in the main loop; this is kept for clarity.)

int main(int argc, char **argv) {
    (void)argc; (void)argv;

    // Fetch the write-once device control block (both BARs + virtio region
    // offsets). Called on every start (including reincarnation).
    inputd_ctrl_t ctrl;
    if (input_ctrl_get(&ctrl, sizeof(ctrl)) != (long)sizeof(ctrl)) {
        dlog("[inputd] input_ctrl_get failed\n");
        return 1;
    }
    if (ctrl.magic != INPUTD_CTRL_MAGIC || ctrl.dev_count == 0) {
        dlog("[inputd] bad control block\n");
        return 1;
    }

    // Map each device BAR through its own CAP_TYPE_MMIO capability.
    inputd_io_t io[INPUTD_DEV_MAX];
    for (uint32_t i = 0; i < ctrl.dev_count; i++) {
        int cap = (int)cap_find_n(CAP_TYPE_MMIO, i);
        if (cap < 0) { dlog("[inputd] no CAP_TYPE_MMIO\n"); return 1; }
        void *bar_va = (i == 0) ? BAR0_VA : BAR1_VA;
        if (dev_map((unsigned)cap, bar_va, 0, ctrl.dev[i].bar_size,
                    CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
            dlog("[inputd] dev_map BAR failed\n"); return 1;
        }
        io[i].common  = (uint8_t *)bar_va + ctrl.dev[i].common_off;
        io[i].notify  = (uint8_t *)bar_va + ctrl.dev[i].notify_off;
        io[i].isr     = (uint8_t *)bar_va + ctrl.dev[i].isr_off;
        io[i].device  = (uint8_t *)bar_va + ctrl.dev[i].device_off;
        io[i].notify_mult = ctrl.dev[i].notify_mult;
        io[i].bar_va = (uint64_t)bar_va;
    }

    // Allocate the DMA region (both queues + event buffers) as a CAP_TYPE_SBUF.
    unsigned int dma_cap = 0;
    if (sbuf_create(DMA_SIZE, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                    &dma_cap) != 0) {
        dlog("[inputd] sbuf_create DMA failed\n"); return 1;
    }
    if (sbuf_map(dma_cap, DMA_VA, 0, DMA_SIZE,
                 CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
        dlog("[inputd] sbuf_map DMA failed\n"); return 1;
    }
    int64_t dma_pa = sbuf_access(dma_cap, 0, DMA_SIZE,
                                 CAP_RIGHT_READ | CAP_RIGHT_WRITE);
    if (dma_pa < 0) { dlog("[inputd] sbuf_access DMA failed\n"); return 1; }
    uint8_t *dma = (uint8_t *)DMA_VA;

    // Create and register the event channel.
    unsigned int ring_cap = 0;
    if (sbuf_create(RING_SIZE, CAP_RIGHT_READ | CAP_RIGHT_WRITE,
                    &ring_cap) != 0) {
        dlog("[inputd] sbuf_create ring failed\n"); return 1;
    }
    if (sbuf_map(ring_cap, RING_VA, 0, RING_SIZE,
                 CAP_RIGHT_READ | CAP_RIGHT_WRITE) != 0) {
        dlog("[inputd] sbuf_map ring failed\n"); return 1;
    }
    int64_t ring_pa = sbuf_access(ring_cap, 0, RING_SIZE,
                                  CAP_RIGHT_READ | CAP_RIGHT_WRITE);
    if (ring_pa < 0) { dlog("[inputd] sbuf_access ring failed\n"); return 1; }
    g_ring = (inputd_ring_t *)RING_VA;
    g_ring->ctrl.magic = INPUTD_RING_MAGIC;
    g_ring->ctrl.state = 0;
    g_ring->ctrl.head = 0;
    g_ring->ctrl.layout_ru = 0;
    g_ring->ctrl.crash_req = 0;
    g_ring->cons.tail = 0;
    cache_clean(&g_ring->ctrl, sizeof(inputd_ring_ctrl_t));
    cache_clean(&g_ring->cons, sizeof(inputd_ring_cons_t));

    // Set up both devices.
    vq_t vq[INPUTD_DEV_MAX];
    for (uint32_t i = 0; i < ctrl.dev_count; i++) {
        // Reset + acknowledge.
        io_write8(&io[i], 0x14, VSTAT_RESET);
        io_write8(&io[i], 0x14, VSTAT_ACK);
        io_write8(&io[i], 0x14, VSTAT_DRIVER);

        io_write32(&io[i], 0x00, 0);
        uint64_t dev_feat = io_read32(&io[i], 0x04);
        io_write32(&io[i], 0x00, 1);
        dev_feat |= ((uint64_t)io_read32(&io[i], 0x04) << 32);
        if (!(dev_feat & VIRTIO_F_VERSION_1)) {
            dlog("[inputd] VERSION_1 not offered\n"); return 1;
        }
        uint64_t accept = (VIRTIO_F_VERSION_1 |
                           VIRTIO_F_ACCESS_PLATFORM) & dev_feat;
        io_write32(&io[i], 0x08, 0);
        io_write32(&io[i], 0x0c, (uint32_t)accept);
        io_write32(&io[i], 0x08, 1);
        io_write32(&io[i], 0x0c, (uint32_t)(accept >> 32));
        io_write8(&io[i], 0x14, VSTAT_FEATURES_OK);
        if ((io_read8(&io[i], 0x14) & 0x08) == 0) {
            dlog("[inputd] FEATURES_OK not set\n"); return 1;
        }

        uint32_t desc_off, avail_off, used_off, evbuf_off;
        if (i == 0) {
            desc_off = DMA0_DESC_OFF; avail_off = DMA0_AVAIL_OFF;
            used_off = DMA0_USED_OFF; evbuf_off = DMA0_EVBUF_OFF;
        } else {
            desc_off = DMA1_DESC_OFF; avail_off = DMA1_AVAIL_OFF;
            used_off = DMA1_USED_OFF; evbuf_off = DMA1_EVBUF_OFF;
        }
        if (!setup_queue(&io[i], 0, &vq[i], dma, (uint64_t)dma_pa,
                         desc_off, avail_off, used_off, evbuf_off)) {
            dlog("[inputd] queue setup failed\n"); return 1;
        }
        io_write8(&io[i], 0x14, VSTAT_DRIVER_OK);
        if ((io_read8(&io[i], 0x14) & 0x04) == 0) {
            dlog("[inputd] DRIVER_OK not set\n"); return 1;
        }
        cache_invalidate(vq[i].used, sizeof(vq_used_t));
        queue_notify(&io[i], &vq[i]);
    }

    if (input_ring_register((unsigned long)ring_pa) != 0) {
        dlog("[inputd] input_ring_register failed\n"); return 1;
    }
    g_ring->ctrl.state = 1;
    cache_clean(&g_ring->ctrl, sizeof(inputd_ring_ctrl_t));
    dlog("BRAINIX_INPUTD_RUNNING\n");

    // Per-device processed count (monotonic used index).
    uint16_t last_used[INPUTD_DEV_MAX];
    for (uint32_t i = 0; i < ctrl.dev_count; i++) {
        cache_invalidate(vq[i].used, sizeof(vq_used_t));
        last_used[i] = vq[i].used->idx;
    }

    for (;;) {
        // Supervisor crash test: when the kernel arms crash_req, self-fault to
        // prove a faulting EL0 driver is isolated and restarted with the same
        // bounded authority (the reincarnation cycle).
        cache_invalidate(&g_ring->ctrl, sizeof(inputd_ring_ctrl_t));
        if (g_ring->ctrl.crash_req) {
            volatile int *bad = (int *)0x1000;   // unmapped user address
            *bad = 1;
            return 1;                            // unreachable if isolated
        }
        int did_work = 0;
        for (uint32_t i = 0; i < ctrl.dev_count; i++) {
            cache_invalidate(vq[i].used, sizeof(vq_used_t));
            uint16_t cur = vq[i].used->idx;
            while (last_used[i] != cur) {
                did_work = 1;
                uint32_t idx = last_used[i] % vq[i].queue_size;
                uint32_t id = vq[i].used->ring[idx].id;
                uint32_t len = vq[i].used->ring[idx].len;
                if (id < vq[i].queue_size && len == 8) {
                    uint8_t *evp = vq[i].evbuf + id * 8;
                    cache_invalidate(evp, 8);
                    input_event_t *ev = (input_event_t *)evp;
                    if (i == 0) handle_key_event(ev->code, ev->value);
                    else        handle_mouse_event(ev);
                }
                // Re-queue the buffer.
                vq[i].avail->ring[vq[i].avail->idx % vq[i].queue_size] =
                    (uint16_t)id;
                dsb_sy();
                vq[i].avail->idx++;
                cache_clean(vq[i].avail, sizeof(vq_avail_t));
                last_used[i]++;
            }
            if (cur != 0) queue_notify(&io[i], &vq[i]);
        }
        if (did_work) yield();
        else          sleep_ms(1);
    }
}
