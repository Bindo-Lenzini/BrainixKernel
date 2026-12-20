// BrainixKernel — blk.c
//
// Kernel side of the EL0 virtio-blk driver (blkd). The kernel no longer drives
// the device: it probes PCI at boot to find the virtio-blk BAR and its virtio
// region offsets, mints a CAP_TYPE_MMIO over the BAR for the blkd task, fills a
// write-once blkd_ctrl_t, and hands it to blkd through SYS_BLK_CTRL_GET. The
// kernel block layer's blk_read_sector/blk_write_sector/blk_capacity now
// operate on the blkd request/response channel (blkd_ring_t) that blkd
// allocates and registers with SYS_BLK_RING_REGISTER; the kernel reaches it
// through PA_TO_KVA (all physical RAM is mapped in the high half,
// inner-shareable coherent with the user mapping).
//
// Device 0 is the BKFS system disk (the only one CI attaches). Device 1 (the
// optional media disk) is not driven by blkd yet and reports "not present"
// through blk_capacity_n/blk_read_sector_n.

#include <stdint.h>
#include "blk.h"
#include "pci.h"
#include "mmu.h"
#include "spinlock.h"
#include "sched.h"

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
// Request/response channel (registered by blkd). Guarded by a spinlock so the
// block layer never races a blkd death/restart that changes the ring. A blkd
// instance owns the ring sbuf; on death it is detached here (service_on_task_exit
// -> blkd_ring_clear) before the task's CSpace (and the sbuf) is destroyed on
// reap, so a kernel block op in flight never touches freed memory.
// ---------------------------------------------------------------------------
static spinlock_t g_ring_lock = SPINLOCK_INIT;
static blkd_ring_t *g_ring;             // KVA of the registered ring, or 0
static uint64_t      g_capacity;        // sectors, reported by blkd
static uint64_t      g_blk_seq;         // monotonic request generation
static uint64_t      g_blk_owner_id;    // task allowed to block on SYS_BLK_WAIT

// Write-once control block for the EL0 virtio-blk driver (blkd). The kernel
// probes PCI and fills this before blkd is created; blkd fetches it through
// SYS_BLK_CTRL_GET on every start (including reincarnation).
blkd_ctrl_t g_blkd_ctrl;

void blkd_ring_register(uint64_t ring_pa, uint64_t capacity, uint64_t owner_id) {
    spinlock_lock(&g_ring_lock);
    g_ring = ring_pa ? (blkd_ring_t *)PA_TO_KVA(ring_pa) : 0;
    g_capacity = capacity;
    g_blk_owner_id = ring_pa ? owner_id : 0;
    spinlock_unlock(&g_ring_lock);
}

void blkd_ring_clear(void) {
    spinlock_lock(&g_ring_lock);
    g_ring = 0;
    g_blk_owner_id = 0;
    spinlock_unlock(&g_ring_lock);
}

int blkd_crash_test(void) {
    spinlock_lock(&g_ring_lock);
    blkd_ring_t *r = g_ring;
    if (!r) { spinlock_unlock(&g_ring_lock); return 0; }
    r->ctrl.crash_req = 1;
    cache_clean(&r->ctrl, sizeof(blkd_ring_ctrl_t));
    spinlock_unlock(&g_ring_lock);
    return 1;
}

uint64_t blk_owner_id(void) { return __atomic_load_n(&g_blk_owner_id, __ATOMIC_ACQUIRE); }

int blk_peek_req(uint64_t *out) {
    if (!out) return -1;
    spinlock_lock(&g_ring_lock);
    blkd_ring_t *r = g_ring;
    int ok = r && r->ctrl.state == 1;
    if (ok) *out = r->ctrl.req_idx;
    spinlock_unlock(&g_ring_lock);
    return ok ? 0 : -1;
}

int blkd_ready(void) {
    spinlock_lock(&g_ring_lock);
    blkd_ring_t *r = g_ring;
    int ready = r && r->ctrl.state == 1 && r->ctrl.magic == BLKD_RING_MAGIC;
    spinlock_unlock(&g_ring_lock);
    return ready;
}

uint64_t blk_capacity(void) {
    spinlock_lock(&g_ring_lock);
    uint64_t c = g_capacity;
    spinlock_unlock(&g_ring_lock);
    return c;
}

uint64_t blk_capacity_n(int dev) {
    if (dev != 0) return 0;
    return blk_capacity();
}

// ---------------------------------------------------------------------------
// PCI probe (kernel side, used once at boot to hand the device to blkd).
// Finds the virtio-blk device, assigns BAR4 if needed, enables the device,
// parses the virtio capabilities, and fills the write-once g_blkd_ctrl that
// blkd reads through SYS_BLK_CTRL_GET. Returns 1 on success.
// ---------------------------------------------------------------------------
int blk_init(uint64_t ecam_base) {
    blkd_ctrl_t *ctrl = &g_blkd_ctrl;
    int b, d, f;
    if (!pci_find_device(ecam_base, 0x1AF4, 0x1042, &b, &d, &f)) {
        uart_puts("  [blk] virtio-blk-pci (0x1042) not found\n");
        return 0;
    }
    uart_puts("  [blk] found virtio-blk-pci bus=");
    uart_putu((uint64_t)b);
    uart_puts(" dev=");
    uart_putu((uint64_t)d);
    uart_puts(" fn=");
    uart_putu((uint64_t)f);
    uart_puts("\n");

    uint32_t bar4 = pci_cfg_read32(ecam_base, b, d, f, 0x10 + 4 * 4);
    if ((bar4 & ~0xFull) == 0) {
        pci_assign_bar64(ecam_base, b, d, f, 4, 0x10300000ull);
        dsb_sy();
    }

    // Enable memory + bus master.
    uint16_t cmd = pci_cfg_read16(ecam_base, b, d, f, 0x04);
    cmd |= 0x2 | 0x4;
    pci_cfg_write16(ecam_base, b, d, f, 0x04, cmd);

    uint64_t bar_pa = pci_bar_base(ecam_base, b, d, f, 4);
    ctrl->bar_pa = bar_pa;
    ctrl->bar_size = 0x4000;   // QEMU virtio-blk-pci BAR window
    ctrl->common_off = 0;
    ctrl->notify_off = 0;
    ctrl->device_off = 0;
    ctrl->isr_off = 0;
    ctrl->notify_mult = 0;
    // The region offsets are BAR-relative and may legitimately be 0 (QEMU puts
    // the common config at BAR offset 0), so track presence separately.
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
                if (cfg_type == 1) { ctrl->common_off = offset; have_common = 1; }
                if (cfg_type == 2) {
                    ctrl->notify_off = offset;
                    ctrl->notify_mult = pci_cfg_read32(ecam_base, b, d, f,
                                                       cap_ptr + 16);
                    have_notify = 1;
                }
                if (cfg_type == 3) ctrl->isr_off = offset;
                if (cfg_type == 4) { ctrl->device_off = offset; have_device = 1; }
            }
        }
        cap_ptr = pci_cfg_read8(ecam_base, b, d, f, cap_ptr + 1) & 0xFC;
    }

    ctrl->magic = BLKD_CTRL_MAGIC;
    uart_puts("  [blk] BAR pa=");
    uart_puthex(bar_pa);
    uart_puts(" common=");
    uart_putu(ctrl->common_off);
    uart_puts(" notify=");
    uart_putu(ctrl->notify_off);
    uart_puts("\n");
    return (have_common && have_notify && have_device);
}

// ---------------------------------------------------------------------------
// Block I/O: post a 512-byte sector request to blkd and wait for the response.
// Synchronous and serialized by g_ring_lock (the block layer already serializes
// BKFS ops with g_bkfs_lock). The kernel busy-waits with IRQs enabled, like the
// original in-kernel driver, but now the device work runs on blkd (a separate
// task, on another CPU). A bounded wait handles a transient blkd restart: if the
// ring is detached mid-request the op fails cleanly rather than hanging boot.
// ---------------------------------------------------------------------------
static int blk_do(uint32_t type, uint64_t sector, void *buf, int is_write) {
    if (!buf) return 0;

    // Wait (bounded) for the ring to be live; blkd may still be starting or a
    // restarted instance re-registering. Do not hold the lock here: blkd needs
    // it to attach the ring.
    blkd_ring_t *r = 0;
    int ready = 0;
    uint64_t spin = 0;
    while (spin++ < 20000000) {
        spinlock_lock(&g_ring_lock);
        r = g_ring;
        ready = r && r->ctrl.state == 1;
        spinlock_unlock(&g_ring_lock);
        if (ready) break;
    }
    if (!ready) return 0;

    // Hold the lock across the request so a blkd death cannot detach the ring
    // (and free its sbuf) under us. blkd_ring_clear blocks until this op ends.
    spinlock_lock(&g_ring_lock);
    r = g_ring;
    if (!r || r->ctrl.state != 1 || sector >= g_capacity) {
        spinlock_unlock(&g_ring_lock);
        return 0;
    }

    uint64_t seq = ++g_blk_seq;
    r->ctrl.type = type;
    r->ctrl.sector = (uint32_t)sector;
    if (is_write) {
        const uint8_t *src = (const uint8_t *)buf;
        uint8_t *dst = (uint8_t *)r->data;
        for (int i = 0; i < BLK_SECTOR_SIZE; i++) dst[i] = src[i];
        cache_clean(r->data, BLK_SECTOR_SIZE);
    }
    // Publish the request (control line) only after the data is clean.
    r->ctrl.req_idx = seq;
    cache_clean(&r->ctrl, sizeof(blkd_ring_ctrl_t));


    uint64_t t = 20000000;
    while (t > 0) {
        cache_invalidate(&r->ctrl, sizeof(blkd_ring_ctrl_t));
        if (r->ctrl.resp_idx == seq) break;
        t--;
    }
    if (t == 0) {
        spinlock_unlock(&g_ring_lock);
        return 0;
    }
    if (!is_write) {
        cache_invalidate(r->data, BLK_SECTOR_SIZE);
        const uint8_t *src = (const uint8_t *)r->data;
        uint8_t *dst = (uint8_t *)buf;
        for (int i = 0; i < BLK_SECTOR_SIZE; i++) dst[i] = src[i];
    }
    uint32_t status = r->ctrl.status;
    spinlock_unlock(&g_ring_lock);
    return status == 0;
}

int blk_read_sector_n(int dev, uint64_t sector, void *buf) {
    if (dev != 0) return 0;
    return blk_do(BLK_REQ_READ, sector, buf, 0);
}

int blk_write_sector_n(int dev, uint64_t sector, const void *buf) {
    if (dev != 0) return 0;
    return blk_do(BLK_REQ_WRITE, sector, (void *)buf, 1);
}

int blk_read_sector(uint64_t sector, void *buf) {
    return blk_read_sector_n(0, sector, buf);
}

int blk_write_sector(uint64_t sector, const void *buf) {
    return blk_write_sector_n(0, sector, buf);
}
