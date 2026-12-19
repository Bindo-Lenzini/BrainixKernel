// BrainixKernel — sysinfo.c
//
// Telemetry collection for the desktop. Everything here is read-only: it
// samples the scheduler, the physical allocator, the zero-copy pools, the
// Crypto Vault counters and (for the capability window) one task's CSpace.
//
// Safety notes:
//  - The process table is taken from sched_snapshot(), which copies the fields
//    under the scheduler lock, so no task pointer is dereferenced afterwards.
//  - A task's mapped-page count is a sampled page-table walk
//    (mmu_user_mapped_pages), bounded to the kernel direct-mapped RAM window
//    so a teardown race cannot fault the kernel.
//  - CSpace reads for another task run inside sched_with_task(), i.e. under the
//    scheduler lock. No CSpace path takes the scheduler lock, so the order
//    scheduler -> CSpace is acyclic.

#include <stdint.h>
#include "sysinfo.h"
#include "sched.h"
#include "task.h"
#include "cpu.h"
#include "mmu.h"
#include "physmem.h"
#include "sbuf.h"
#include "ipc_ring.h"
#include "cryptovault.h"
#include "pac.h"
#include "smmu.h"

#ifndef CPU_HOST_TEST
static uint64_t g_boot_ms;
#endif
// Tick-based CPU utilization: deltas of the per-CPU busy/idle counters
// maintained by the 60 Hz timer IRQ. This is a true average, not an
// instantaneous sample (which over-reported wakeups as 100% busy).
static spinlock_t g_util_lock = SPINLOCK_INIT;
static uint64_t g_prev_busy[CPU_MAX_CPUS];
static uint64_t g_prev_idle[CPU_MAX_CPUS];
static int      g_prev_valid;
static uint32_t g_util_pct;
static uint64_t g_last_hist_ms;

#define BUSY_HISTORY 96
static uint8_t  g_history[BUSY_HISTORY];
static uint32_t g_history_count;

// Scheduler snapshots are 4 KiB (64 entries). Keeping them per-CPU instead of
// on the stack matters: the kernel stacks are 8 KiB, and a syscall/GUI frame
// that already uses several KiB must not be pushed over the edge by telemetry.
// (A stack overflow there silently corrupts the neighbouring physical page.)
static sched_snapshot_t g_snap[CPU_MAX_CPUS][SCHED_SNAPSHOT_MAX];

static sched_snapshot_t *snap_buffer(void) {
    uint32_t id = cpu_id();
    if (id >= CPU_MAX_CPUS) id = 0;
    return g_snap[id];
}

static void mem_zero(void *p, uint64_t n) {
    uint8_t *b = (uint8_t *)p;
    for (uint64_t i = 0; i < n; i++) b[i] = 0;
}

static void str_copy_n(char *dst, const char *src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static int str_eq(const char *a, const char *b) {
    while (*a && *b) { if (*a++ != *b++) return 0; }
    return *a == 0 && *b == 0;
}

static int u64_dec(uint64_t v, char *out, int max) {
    char tmp[24]; int t = 0;
    if (v == 0) tmp[t++] = '0';
    while (v) { tmp[t++] = (char)('0' + (v % 10)); v /= 10; }
    int i = 0;
    while (t > 0 && i < max - 1) out[i++] = tmp[--t];
    out[i] = 0;
    return i;
}

static int u64_hex(uint64_t v, char *out, int max) {
    static const char hex[] = "0123456789abcdef";
    char tmp[16]; int t = 0;
    if (v == 0) tmp[t++] = '0';
    while (v) { tmp[t++] = hex[v & 0xF]; v >>= 4; }
    int i = 0;
    if (i < max - 1) out[i++] = '0';
    if (i < max - 1) out[i++] = 'x';
    while (t > 0 && i < max - 1) out[i++] = tmp[--t];
    out[i] = 0;
    return i;
}

static int append(char *buf, int bi, const char *s) {
    for (int j = 0; s[j]; j++) buf[bi++] = s[j];
    return bi;
}

void sysinfo_init(void) {
#ifndef CPU_HOST_TEST
    g_boot_ms = now_ms();
#endif
    g_prev_valid = 0;
    g_util_pct = 0;
    g_last_hist_ms = 0;
    g_history_count = 0;
    for (int i = 0; i < CPU_MAX_CPUS; i++) {
        g_prev_busy[i] = 0;
        g_prev_idle[i] = 0;
    }
}

static void history_push(uint32_t pct) {
#ifndef CPU_HOST_TEST
    uint64_t now = now_ms();
    if (g_last_hist_ms && now - g_last_hist_ms < 500) return;
    g_last_hist_ms = now ? now : 1;
#endif
    if (g_history_count < BUSY_HISTORY) {
        g_history[g_history_count++] = (uint8_t)pct;
    } else {
        for (uint32_t i = 1; i < BUSY_HISTORY; i++)
            g_history[i - 1] = g_history[i];
        g_history[BUSY_HISTORY - 1] = (uint8_t)pct;
    }
}

static uint32_t util_update(void) {
    uint32_t cpus = cpu_count();
    if (cpus > CPU_MAX_CPUS) cpus = CPU_MAX_CPUS;
    uint64_t busy = 0, idle = 0;
    int valid = 1;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_util_lock);
    for (uint32_t i = 0; i < cpus; i++) {
        cpu_local_t *c = cpu_by_id(i);
        if (!c || c->state != CPU_STATE_ONLINE) continue;
        uint64_t b = c->busy_ticks;
        uint64_t d = c->idle_ticks;
        if (!g_prev_valid) {
            valid = 0;
        } else {
            busy += b - g_prev_busy[i];
            idle += d - g_prev_idle[i];
        }
        g_prev_busy[i] = b;
        g_prev_idle[i] = d;
    }
    if (!g_prev_valid) g_prev_valid = 1;
    if (valid && busy + idle > 0)
        g_util_pct = (uint32_t)(busy * 100u / (busy + idle));
    uint32_t pct = g_util_pct;
    spinlock_unlock_irqrestore(&g_util_lock, st);
    if (valid) history_push(pct);
    return pct;
}

void sysinfo_poll(void) {
    // Utilization is computed from the timer counters in sysinfo_collect();
    // this hook is kept for the GUI loop's call site.
}

uint32_t sysinfo_history_len(void) { return g_history_count; }

uint32_t sysinfo_history(uint32_t i) {
    if (i >= g_history_count) return 0;
    return g_history[i];
}

const char *sysinfo_state_name(uint32_t state) {
    switch (state) {
        case BRAINIX_PROC_READY:   return "Ready";
        case BRAINIX_PROC_RUNNING: return "Running";
        case BRAINIX_PROC_BLOCKED: return "Blocked";
        case BRAINIX_PROC_DEAD:    return "Dead";
        case BRAINIX_PROC_REAPED:  return "Reaped";
        case BRAINIX_PROC_EXITING: return "Exiting";
        default:                   return "?";
    }
}

const char *sysinfo_cap_type_name(uint32_t type) {
    switch (type) {
        case CAP_TYPE_NONE:       return "NONE";
        case CAP_TYPE_VMEM:       return "VMEM";
        case CAP_TYPE_PMEM:       return "PMEM";
        case CAP_TYPE_IRQ:        return "IRQ";
        case CAP_TYPE_IPC_END:    return "IPC_END";
        case CAP_TYPE_VFS_NODE:   return "VFS_NODE";
        case CAP_TYPE_SERVICE:    return "SERVICE";
        case CAP_TYPE_MMIO:       return "MMIO";
        case CAP_TYPE_DMA_BUF:    return "DMA_BUF";
        case CAP_TYPE_CRYPTO_KEY: return "CRYPTO_KEY";
        case CAP_TYPE_SBUF:       return "SBUF";
        case CAP_TYPE_IPC_RING:   return "IPC_RING";
        default:                  return "UNKNOWN";
    }
}

const char *sysinfo_cap_target(const brainix_capinfo_t *cap, char *buf, int max) {
    if (!cap || !buf || max <= 0) return "";
    int bi = 0;
    char num[24];
    switch (cap->type) {
        case CAP_TYPE_CRYPTO_KEY:
            bi = append(buf, bi, "vault slot ");
            u64_dec(cap->object, num, sizeof(num));
            bi = append(buf, bi, num);
            break;
        case CAP_TYPE_SERVICE:
            bi = append(buf, bi, "task ");
            u64_dec(cap->object, num, sizeof(num));
            bi = append(buf, bi, num);
            break;
        case CAP_TYPE_VFS_NODE:
            bi = append(buf, bi, "inode ");
            u64_dec(cap->object, num, sizeof(num));
            bi = append(buf, bi, num);
            break;
        case CAP_TYPE_IPC_END:
            bi = append(buf, bi, "channel ");
            u64_dec(cap->object, num, sizeof(num));
            bi = append(buf, bi, num);
            break;
        case CAP_TYPE_IRQ:
            bi = append(buf, bi, "IRQ ");
            u64_dec(cap->object, num, sizeof(num));
            bi = append(buf, bi, num);
            break;
        case CAP_TYPE_MMIO:
            bi = append(buf, bi, "BAR ");
            u64_hex(cap->object, num, sizeof(num));
            bi = append(buf, bi, num);
            break;
        case CAP_TYPE_SBUF:
        case CAP_TYPE_DMA_BUF:
        case CAP_TYPE_IPC_RING:
        case CAP_TYPE_VMEM:
        case CAP_TYPE_PMEM:
            bi = append(buf, bi, "pa ");
            u64_hex(cap->object, num, sizeof(num));
            bi = append(buf, bi, num);
            if (cap->range_len) {
                bi = append(buf, bi, " +");
                u64_dec(cap->range_len / 1024, num, sizeof(num));
                bi = append(buf, bi, num);
                bi = append(buf, bi, " KiB");
            }
            break;
        default:
            buf[0] = 0;
            return buf;
    }
    if (bi >= max) bi = max - 1;
    buf[bi] = 0;
    return buf;
}

void sysinfo_collect(brainix_sysinfo_t *out, cspace_t *cs) {
    if (!out) return;
    mem_zero(out, sizeof(*out));
    out->version = BRAINIX_SYSINFO_VERSION;
    out->cpu_count = cpu_count();

    sched_snapshot_t *snap = snap_buffer();
    int n = sched_snapshot(snap, SCHED_SNAPSHOT_MAX);
    uint32_t leaders = 0;
    for (int i = 0; i < n; i++) {
        if (!(snap[i].flags & SCHED_SNAP_THREAD) && snap[i].tgid == snap[i].id)
            leaders++;
    }
    out->task_count = leaders;
    out->thread_count = (uint32_t)n;

#ifndef CPU_HOST_TEST
    uint64_t now = now_ms();
    out->uptime_ms = now > g_boot_ms ? now - g_boot_ms : 0;
#endif

    uint64_t total_pages = physmem_total_pages();
    uint64_t free_pages = physmem_free_pages();
    out->ram_total_bytes = total_pages * PAGE_SIZE;
    out->ram_free_bytes = free_pages * PAGE_SIZE;
    out->ram_used_bytes = (total_pages - free_pages) * PAGE_SIZE;

    uint32_t sbuf_live = 0, ring_live = 0;
    uint64_t sbuf_bytes = 0, ring_bytes = 0;
    sbuf_stats(&sbuf_live, &sbuf_bytes);
    ipc_ring_stats(&ring_live, &ring_bytes);
    out->sbuf_live = sbuf_live;
    out->sbuf_max = SBUF_MAX;
    out->sbuf_bytes = sbuf_bytes;
    out->ring_live = ring_live;
    out->ring_max = IPC_RING_MAX;
    out->ring_bytes = ring_bytes;

    crypto_vault_stats_t vs;
    crypto_vault_stats(&vs);
    out->vault_keys_used = vs.keys_used;
    out->vault_keys_max = vs.keys_max;
    out->vault_generate = vs.generate;
    out->vault_mac = vs.mac;
    out->vault_verify = vs.verify;
    out->vault_encrypt = vs.encrypt;
    out->vault_decrypt = vs.decrypt;
    out->vault_destroy = vs.destroy;
    out->vault_denied = vs.denied;

    if (cs) {
        uint32_t used = 0;
        cap_t c;
        for (uint32_t i = 0; i < CSPACE_SIZE; i++)
            if (cap_lookup(cs, i, &c) == 0) used++;
        out->cspace_used = used;
        out->cspace_size = CSPACE_SIZE;
    }

    out->cpu_busy_pct = util_update();
    if (pac_enabled()) out->flags |= BRAINIX_SYS_F_PAC;
    if (mmu_pan_supported()) out->flags |= BRAINIX_SYS_F_PAN;
    if (mte_supported()) out->flags |= BRAINIX_SYS_F_MTE;
    if (smmu_present()) out->flags |= BRAINIX_SYS_F_SMMU;
}

int sysinfo_proc(uint32_t index, brainix_proc_t *out) {
    if (!out) return -1;
    sched_snapshot_t *snap = snap_buffer();
    int n = sched_snapshot(snap, SCHED_SNAPSHOT_MAX);
    uint32_t seen = 0;
    for (int i = 0; i < n; i++) {
        if (snap[i].flags & SCHED_SNAP_THREAD) continue;
        if (snap[i].tgid != snap[i].id) continue;
        if (seen++ != index) continue;

        mem_zero(out, sizeof(*out));
        out->pid = (uint32_t)snap[i].id;
        out->tgid = (uint32_t)snap[i].tgid;
        out->ppid = (uint32_t)snap[i].parent_id;
        out->state = snap[i].state;
        out->flags = snap[i].flags & (BRAINIX_PROC_F_THREAD |
                                      BRAINIX_PROC_F_EL0 |
                                      BRAINIX_PROC_F_SERVICE |
                                      BRAINIX_PROC_F_DRIVER |
                                      BRAINIX_PROC_F_WINDOW |
                                      BRAINIX_PROC_F_CONSOLE |
                                      BRAINIX_PROC_F_VFS);
        out->age_ms = snap[i].start_ms;
#ifndef CPU_HOST_TEST
        {
            uint64_t now = now_ms();
            if (now > snap[i].start_ms) out->age_ms = now - snap[i].start_ms;
            else out->age_ms = 0;
        }
#else
        out->age_ms = 0;
#endif
        // Threads in this group (threads share the leader's tgid).
        uint32_t threads = 0;
        for (int j = 0; j < n; j++)
            if (snap[j].tgid == snap[i].id) threads++;
        out->threads = threads ? threads : 1;
        out->mapped_bytes =
            mmu_user_mapped_pages(snap[i].ttbr0_pa) * PAGE_SIZE;
        str_copy_n(out->name, snap[i].name, BRAINIX_PROC_NAME_MAX);
        return 0;
    }
    return -1;
}

int sysinfo_cap(cspace_t *cs, uint32_t slot, brainix_capinfo_t *out) {
    if (!cs || !out || slot >= CSPACE_SIZE) return -1;
    cap_t c;
    if (cap_lookup(cs, slot, &c) != 0) return -1;
    mem_zero(out, sizeof(*out));
    out->slot = slot;
    out->type = c.type;
    out->rights = c.rights;
    out->parent = c.parent;
    out->generation = c.generation;
    out->object = c.object_ptr;
    out->range_len = c.range_len;
    return 0;
}

typedef struct {
    brainix_capinfo_t *out;
    int max;
    int n;
    int saw;
} cap_dump_ctx_t;

static int cap_dump_cb(task_t *t, void *ctx) {
    cap_dump_ctx_t *d = (cap_dump_ctx_t *)ctx;
    d->saw = 1;
    if (!t->cspace) return 1;
    for (uint32_t i = 0; i < CSPACE_SIZE && d->n < d->max; i++) {
        cap_t c;
        if (cap_lookup(t->cspace, i, &c) != 0) continue;
        brainix_capinfo_t *e = &d->out[d->n++];
        mem_zero(e, sizeof(*e));
        e->slot = i;
        e->type = c.type;
        e->rights = c.rights;
        e->parent = c.parent;
        e->generation = c.generation;
        e->object = c.object_ptr;
        e->range_len = c.range_len;
    }
    return 1;
}

int sysinfo_task_caps(uint64_t id, brainix_capinfo_t *out, int max) {
    if (!out || max <= 0 || id == 0) return -1;
    cap_dump_ctx_t ctx;
    ctx.out = out;
    ctx.max = max;
    ctx.n = 0;
    ctx.saw = 0;
    (void)sched_with_task(id, cap_dump_cb, &ctx);
    return ctx.saw ? ctx.n : -1;
}

int sysinfo_find_task(const char *name, uint64_t *out_id) {
    if (!name || !out_id) return -1;
    sched_snapshot_t *snap = snap_buffer();
    int n = sched_snapshot(snap, SCHED_SNAPSHOT_MAX);
    for (int i = 0; i < n; i++) {
        if (snap[i].flags & SCHED_SNAP_THREAD) continue;
        if (snap[i].tgid != snap[i].id) continue;
        if (str_eq(snap[i].name, name)) {
            *out_id = snap[i].id;
            return 0;
        }
    }
    return -1;
}
