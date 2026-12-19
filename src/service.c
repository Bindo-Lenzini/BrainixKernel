// BrainixKernel — service.c
//
// Service reincarnation supervisor. See service.h for the model.
//
// Locking: the pure bookkeeping (svc_inst_*) takes g_service_lock. The kernel
// teardown path takes g_service_lock then the dying task's CSpace lock
// (svc_inst_on_exit -> cap_revoke_all), which is safe because the CSpace lock
// is a leaf lock (it never acquires g_service_lock). service_poll never holds
// g_service_lock while calling sched_add (it claims the restart under the lock,
// releases it, and only then creates the task and schedules it), so the lock
// order g_service_lock -> sched_lock is never reversed.

#include "service.h"
#include "spinlock.h"
#include "cryptovault.h"
#include "sbuf.h"
#include "ipc_ring.h"
#include "virtio_net.h"
#include "blk.h"
#include "input.h"
#include "gpu.h"
#include "smmu.h"

static spinlock_t g_service_lock = SPINLOCK_INIT;

// ---------------------------------------------------------------------------
// Pure supervisor bookkeeping (host-testable)
// ---------------------------------------------------------------------------

void svc_inst_init(svc_inst_t *s, const svc_authority_t *auth,
                   uint32_t max_restarts) {
    if (!s) return;
    s->task_id = 0;
    s->instance_gen = 0;
    s->restart_count = 0;
    s->max_restarts = max_restarts;
    s->state = SVC_STOPPED;
    s->pending_restart = 0;
    // Zero the arrays first so an uninitialized instance (stack-allocated in a
    // harness) never leaks stale entries, then copy the authority field-by-field
    // (the kernel is freestanding and has no memcpy, so a struct assignment of
    // the large authority would not link).
    s->authority.cap_count = 0;
    for (int i = 0; i < SVC_CAP_TEMPLATE_MAX; i++) {
        s->authority.caps[i].type = CAP_TYPE_NONE;
        s->authority.caps[i].object_ptr = 0;
        s->authority.caps[i].range_len = 0;
        s->authority.caps[i].rights = 0;
    }
    s->authority.ipc_count = 0;
    for (int i = 0; i < SVC_IPC_BIND_MAX; i++) {
        s->authority.ipc[i].ipc_idx = -1;
        s->authority.ipc[i].endpoint = 0;
        s->authority.ipc[i].rights = 0;
        s->authority.ipc[i].fd = -1;
    }
    s->authority.smmu_bind = 0;
    if (auth) {
        s->authority.cap_count = auth->cap_count;
        for (int i = 0; i < SVC_CAP_TEMPLATE_MAX; i++) {
            s->authority.caps[i].type = auth->caps[i].type;
            s->authority.caps[i].object_ptr = auth->caps[i].object_ptr;
            s->authority.caps[i].range_len = auth->caps[i].range_len;
            s->authority.caps[i].rights = auth->caps[i].rights;
        }
        s->authority.ipc_count = auth->ipc_count;
        for (int i = 0; i < SVC_IPC_BIND_MAX; i++) {
            s->authority.ipc[i].ipc_idx = auth->ipc[i].ipc_idx;
            s->authority.ipc[i].endpoint = auth->ipc[i].endpoint;
            s->authority.ipc[i].rights = auth->ipc[i].rights;
            s->authority.ipc[i].fd = auth->ipc[i].fd;
        }
        s->authority.smmu_bind = auth->smmu_bind;
    }
}

void svc_inst_started(svc_inst_t *s, uint64_t task_id) {
    if (!s) return;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_service_lock);
    s->state = SVC_RUNNING;
    s->task_id = task_id;
    s->instance_gen++;
    s->pending_restart = 0;
    s->restart_count = 0;   // a fresh instance starts with a fresh budget
    spinlock_unlock_irqrestore(&g_service_lock, st);
}

#ifndef SERVICE_HOST_TEST
extern int sched_wake_blocked(void);
#endif

int svc_inst_on_exit(svc_inst_t *s, uint64_t task_id, cspace_t *cs) {
    if (!s) return 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_service_lock);
    // A report for a task that is not the current instance is a stale or
    // duplicate death: ignore it. This keeps a double exit (or a death report
    // racing a restart) from revoking an unrelated CSpace or restarting twice.
    if (s->task_id == 0 || s->task_id != task_id) {
        spinlock_unlock_irqrestore(&g_service_lock, st);
        return 0;
    }
    // Cascade-revoke the dying task's whole CSpace. This runs while the task is
    // still alive (before it is reaped/destroyed), so concurrent holders observe
    // the revocation immediately and no stale capability outlives the service.
    if (cs) cap_revoke_all(cs);
    // Wipe every Crypto Vault key the dying task owned, so a restarted service
    // starts clean and no key material outlives its owner.
    crypto_vault_purge_cspace(cs);
    // Tear down any shared zero-copy buffers the dying task owned, so no
    // mapped buffer outlives the service that held it.
    sbuf_purge_cspace(cs);
    // Close every zero-copy IPC ring endpoint this service owned and wake its
    // peer (the blocked peer observes EOF/closed through its wait probe).
#ifndef SERVICE_HOST_TEST
    if (ipc_ring_purge_cspace(cs) > 0) sched_wake_blocked();
#else
    ipc_ring_purge_cspace(cs);
#endif
    s->state = SVC_STOPPED;
    s->task_id = 0;
    int pending = 0;
    if (s->restart_count < s->max_restarts) {
        s->restart_count++;
        s->pending_restart = 1;
        pending = 1;
    } else {
        s->pending_restart = 0;   // budget exhausted: the death is final
    }
    spinlock_unlock_irqrestore(&g_service_lock, st);
    return pending;
}

int svc_inst_claim_restart(svc_inst_t *s) {
    if (!s) return 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_service_lock);
    int claim = s->pending_restart && s->restart_count <= s->max_restarts;
    if (claim) s->pending_restart = 0;
    spinlock_unlock_irqrestore(&g_service_lock, st);
    return claim;
}

void svc_inst_restarted(svc_inst_t *s, uint64_t new_task_id) {
    if (!s) return;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_service_lock);
    s->state = SVC_RUNNING;
    s->task_id = new_task_id;
    s->instance_gen++;
    s->pending_restart = 0;
    spinlock_unlock_irqrestore(&g_service_lock, st);
}

// ---------------------------------------------------------------------------
// Kernel-side supervisor wiring (not compiled for host harnesses)
// ---------------------------------------------------------------------------
#ifndef SERVICE_HOST_TEST

#include "task.h"
#include "sched.h"
#include "ipc.h"

extern void uart_puts(const char *s);

typedef struct {
    char        name[SVC_NAME_MAX];
    const void *elf;
    uint32_t    elf_size;
    int         argc;
    const char *argv[SVC_ARGV_MAX];
    int         cur_ipc_idx[SVC_IPC_BIND_MAX];  // current channel per bind
    svc_inst_t  inst;
} service_t;

static service_t g_services[SVC_MAX];
static int g_service_count;   // number of registered services (contiguous)

static void copy_name(char *dst, const char *src) {
    int i = 0;
    if (!src) src = "";
    for (; i < SVC_NAME_MAX - 1 && src[i]; i++) dst[i] = src[i];
    dst[i] = '\0';
}

static int name_eq(const char *a, const char *b) {
    for (int i = 0; i < SVC_NAME_MAX; i++) {
        if (a[i] != b[i]) return 0;
        if (a[i] == '\0') return 1;
    }
    return 1;
}

static int authority_valid(const svc_authority_t *auth) {
    if (!auth) return 0;
    if (auth->cap_count < 0 || auth->cap_count > SVC_CAP_TEMPLATE_MAX)
        return 0;
    if (auth->ipc_count < 0 || auth->ipc_count > SVC_IPC_BIND_MAX)
        return 0;
    for (int i = 0; i < auth->cap_count; i++) {
        const svc_cap_entry_t *e = &auth->caps[i];
        if (e->type == CAP_TYPE_NONE || e->rights == 0 ||
            (e->rights & ~CAP_RIGHT_ALL) != 0)
            return 0;
        if ((e->type == CAP_TYPE_MMIO || e->type == CAP_TYPE_DMA_BUF ||
             e->type == CAP_TYPE_SBUF || e->type == CAP_TYPE_IPC_RING) &&
            e->range_len == 0)
            return 0;
    }
    for (int i = 0; i < auth->ipc_count; i++) {
        const svc_ipc_bind_t *b = &auth->ipc[i];
        if (b->ipc_idx < 0 || b->ipc_idx >= IPC_MAX || b->endpoint > 1 ||
            b->rights == 0 || (b->rights & ~IPC_RIGHT_ALL) != 0)
            return 0;
    }
    return 1;
}

static service_t *find_service_by_name(const char *name) {
    if (!name) return 0;
    for (int i = 0; i < g_service_count; i++)
        if (name_eq(g_services[i].name, name)) return &g_services[i];
    return 0;
}

void service_init(void) {
    spinlock_init(&g_service_lock);
    g_service_count = 0;
    for (int i = 0; i < SVC_MAX; i++) {
        g_services[i].name[0] = '\0';
        g_services[i].elf = 0;
        g_services[i].elf_size = 0;
        g_services[i].argc = 0;
        for (int k = 0; k < SVC_IPC_BIND_MAX; k++)
            g_services[i].cur_ipc_idx[k] = -1;
        svc_inst_init(&g_services[i].inst, 0, 0);
    }
}

int service_register(const char *name, const void *elf, uint32_t elf_size,
                     int argc, const char *const *argv,
                     const svc_authority_t *auth, uint32_t max_restarts) {
    if (!name || !elf || argc < 0 || argc > SVC_ARGV_MAX ||
        !authority_valid(auth))
        return -1;

    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_service_lock);
    if (g_service_count >= SVC_MAX) {
        spinlock_unlock_irqrestore(&g_service_lock, st);
        return -1;
    }
    service_t *svc = &g_services[g_service_count];
    copy_name(svc->name, name);
    svc->elf = elf;
    svc->elf_size = elf_size;
    svc->argc = argc;
    for (int i = 0; i < SVC_ARGV_MAX; i++)
        svc->argv[i] = (i < argc && argv) ? argv[i] : 0;
    for (int i = 0; i < SVC_IPC_BIND_MAX; i++)
        svc->cur_ipc_idx[i] = (i < auth->ipc_count) ? auth->ipc[i].ipc_idx : -1;
    svc_inst_init(&svc->inst, auth, max_restarts);
    int idx = g_service_count++;
    spinlock_unlock_irqrestore(&g_service_lock, st);
    return idx;
}

int service_track_started(const char *name, uint64_t task_id) {
    service_t *svc = find_service_by_name(name);
    if (!svc) return -1;
    svc_inst_started(&svc->inst, task_id);
    return 0;
}

void service_on_task_exit(struct task *task, uint64_t exit_code) {
    (void)exit_code;
    if (!task) return;
    // Only registered services are restarted; the quick task-id check (benign
    // race, re-checked under the lock by svc_inst_on_exit) keeps this cheap for
    // every other task that exits.
    for (int i = 0; i < g_service_count; i++) {
        if (g_services[i].inst.task_id == task->id) {
            // If the dying service owns a device driver's shared channel (netd's
            // frame ring, blkd's request/response ring), detach it: the kernel
            // stack must not touch a ring whose backing sbuf is about to be
            // destroyed with the task's CSpace.
            if (name_eq(g_services[i].name, "netd")) {
                vnet_ring_clear();
            }
            if (name_eq(g_services[i].name, "blkd")) {
                blkd_ring_clear();
            }
            if (name_eq(g_services[i].name, "inputd")) {
                inputd_ring_clear();
            }
            if (name_eq(g_services[i].name, "gpud")) {
                gpu_ring_clear();
                gpu_set_driver_task(0);
            }
            if (name_eq(g_services[i].name, "compositord")) {
                // The scanout owner is gone: give the kernel framebuffer back
                // so the desktop does not freeze on the dead compositor's image.
                gpu_scanout_release();
            }
            int pending = svc_inst_on_exit(&g_services[i].inst, task->id,
                                           task->cspace);
            uart_puts("[svc] exit ");
            uart_puts(g_services[i].name);
            uart_puts(pending ? " pending_restart\n" : " no_restart\n");
            return;
        }
    }
}

uint64_t service_gen_for_task(uint64_t task_id) {
    uint64_t gen = 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_service_lock);
    for (int i = 0; i < g_service_count; i++) {
        if (g_services[i].inst.task_id == task_id) {
            gen = g_services[i].inst.instance_gen;
            break;
        }
    }
    spinlock_unlock_irqrestore(&g_service_lock, st);
    return gen;
}

// Return the current instance generation of the managed service `name` (0 if
// not registered). The drvcrash gate uses this to detect a reincarnation
// (the generation advances on every start/restart).
uint64_t service_gen_for_name(const char *name) {
    if (!name) return 0;
    uint64_t gen = 0;
    spinlock_irq_state_t st = spinlock_lock_irqsave(&g_service_lock);
    for (int i = 0; i < g_service_count; i++) {
        if (name_eq(g_services[i].name, name)) {
            gen = g_services[i].inst.instance_gen;
            break;
        }
    }
    spinlock_unlock_irqrestore(&g_service_lock, st);
    return gen;
}

void service_poll(void) {
    for (int i = 0; i < g_service_count; i++) {
        service_t *svc = &g_services[i];
        if (!svc_inst_claim_restart(&svc->inst)) continue;

        // The authority is immutable after registration; only the current IPC
        // channel indexes (cur_ipc_idx) are mutable, and this service's restart
        // was atomically claimed, so no other CPU touches it concurrently.
        const svc_authority_t *auth = &svc->inst.authority;

        task_t *t = task_create_from_elf_ex(svc->name, svc->elf,
                                            svc->elf_size, svc->argc, svc->argv);
        if (!t) {
            uart_puts("[svc] restart ");
            uart_puts(svc->name);
            uart_puts(" failed: no task\n");
            svc->inst.state = SVC_STOPPED;
            continue;
        }
        t->service = 1;
        // Grant exactly the bounded authority: never more than registered.
        if (cap_mint_template(t->cspace, auth->caps, auth->cap_count) != 0) {
            uart_puts("[svc] restart ");
            uart_puts(svc->name);
            uart_puts(" failed: no authority\n");
            task_destroy(t);
            svc->inst.state = SVC_STOPPED;
            continue;
        }
        // A device driver is bound to the same SMMU streams on every
        // reincarnation, with exactly the same DMA windows as the template.
        if (auth->smmu_bind)
            (void)smmu_bind_task_caps(t, auth->caps, auth->cap_count);
        int ok = 1;
        for (int k = 0; k < auth->ipc_count && ok; k++) {
            int idx = svc->cur_ipc_idx[k];
            int fresh = 0;
            // If the channel was released (both endpoints closed), allocate a
            // fresh one; otherwise reuse the same channel so peers stay bound.
            if (idx < 0 || idx >= IPC_MAX || !ipc_shared_page(idx)) {
                idx = ipc_alloc();
                if (idx < 0) {
                    ok = 0;
                    break;
                }
                fresh = 1;
                svc->cur_ipc_idx[k] = idx;
            }
            if (task_install_ipc_endpoint(t, idx, auth->ipc[k].endpoint,
                                          auth->ipc[k].rights) < 0) {
                // Don't leak a freshly-allocated channel that no endpoint holds.
                if (fresh) ipc_abort(idx);
                ok = 0;
                break;
            }
        }
        if (!ok) {
            uart_puts("[svc] restart ");
            uart_puts(svc->name);
            uart_puts(" failed: no ipc\n");
            task_destroy(t);
            svc->inst.state = SVC_STOPPED;
            continue;
        }
        // Record the instance before making it runnable so an immediate crash
        // is still attributed to this service (and budgeted).
        svc_inst_restarted(&svc->inst, t->id);
        uart_puts("[svc] restart ");
        uart_puts(svc->name);
        uart_puts("\n");
        sched_add(t);
    }
}

#endif // SERVICE_HOST_TEST
