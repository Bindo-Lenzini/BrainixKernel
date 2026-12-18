// BrainixKernel — service.h
//
// Service reincarnation supervisor: restarts failed user-space services with
// bounded authority. A service is registered with a fixed authority template
// (the exact capabilities and IPC endpoint bindings it may hold). When a
// service task dies its whole CSpace is cascade-revoked (so no stale
// capability outlives it) and, if the restart budget allows, a fresh instance
// is created and granted exactly the registered authority — never more. This
// makes restart non-escalating: a service can never gain authority by being
// restarted, and a crash cannot leave stale capabilities behind.
//
// The bookkeeping layer (svc_inst_*) is pure and host-testable: it operates on
// a service instance descriptor and a CSpace, independent of task creation.
// The kernel-side layer (service_register/service_poll/service_on_task_exit)
// wires it into task/scheduler/IPC and is only compiled for the kernel.
#ifndef BRAINIX_SERVICE_H
#define BRAINIX_SERVICE_H

#include <stdint.h>
#include "cap.h"

#define SVC_MAX           12
#define SVC_NAME_MAX      16
#define SVC_IPC_BIND_MAX  4
#define SVC_ARGV_MAX      4

typedef enum {
    SVC_STOPPED    = 0,
    SVC_RUNNING    = 1,
    SVC_RESTARTING = 2,
} svc_state_t;

// An IPC endpoint binding a service instance needs re-connected on restart.
typedef struct {
    int      ipc_idx;    // IPC channel index (current channel on restart)
    uint8_t  endpoint;   // 0 or 1
    uint8_t  rights;     // IPC_RIGHT_* (bounded authority)
    int      fd;         // expected fd slot (>=3), or -1 for auto
} svc_ipc_bind_t;

// The bounded authority of a service: the exact capabilities and IPC endpoint
// bindings a service instance is allowed to hold. Immutable after registration,
// so a restarted instance can never exceed the authority it was granted.
typedef struct {
    int             cap_count;
    svc_cap_entry_t caps[SVC_CAP_TEMPLATE_MAX];
    int             ipc_count;
    svc_ipc_bind_t  ipc[SVC_IPC_BIND_MAX];
    // This service is an EL0 device driver: its MMIO capabilities are PCI
    // functions behind the SMMUv3, so each instance (first start and every
    // restart) must be bound to the matching stream and have its DMA windows
    // registered. Non-driver services (compositord, captest) hold a device BAR
    // capability for a kernel-gated syscall but must never own a stream.
    int             smmu_bind;
} svc_authority_t;

// Supervisor bookkeeping for a single managed service instance. The instance is
// tracked by task id, so a stale death report (a task that is not the current
// instance) is ignored, and a restart is only performed once per death (the
// pending flag is claimed atomically, so concurrent CPUs cannot double-restart).
typedef struct {
    uint64_t        task_id;        // current instance task id, 0 = none
    uint64_t        instance_gen;   // bumped on every start/restart
    uint32_t        restart_count;  // restarts performed so far
    uint32_t        max_restarts;   // restart budget (0 = never restart)
    int             state;          // svc_state_t
    int             pending_restart;
    svc_authority_t authority;      // bounded authority (immutable)
} svc_inst_t;

// --- pure supervisor bookkeeping (host-testable) ---

// Initialize a service instance with its bounded authority and restart budget.
// max_restarts is the total number of restarts allowed over the service's
// lifetime (0 disables restart: a death is final, which bounds a crash loop).
void svc_inst_init(svc_inst_t *s, const svc_authority_t *auth,
                   uint32_t max_restarts);

// Record that an instance with `task_id` started running.
void svc_inst_started(svc_inst_t *s, uint64_t task_id);

// A task died. If `task_id` is the current instance, cascade-revoke `cs` (the
// dying task's CSpace, so its authority is withdrawn before it is destroyed)
// and, if the restart budget allows, schedule a restart. Idempotent: a second
// report of the same task_id is a no-op, and a report for a task_id that is not
// the current instance is ignored (stale death). Returns 1 if a restart is now
// pending, else 0.
int svc_inst_on_exit(svc_inst_t *s, uint64_t task_id, cspace_t *cs);

// Atomically claim a pending restart. Exactly one concurrent caller receives 1
// (the rest get 0), so two CPUs cannot restart the same service twice. Returns
// 1 if the caller should perform the restart, else 0.
int svc_inst_claim_restart(svc_inst_t *s);

// Complete a restart: record the new instance's `new_task_id`. Call this after
// the fresh task has been created and granted its authority, before it is made
// runnable, so an immediate crash of the new task is still attributed to the
// service.
void svc_inst_restarted(svc_inst_t *s, uint64_t new_task_id);

// --- kernel-side supervisor (not compiled under SERVICE_HOST_TEST) ---

struct task;

void service_init(void);

// Register a managed service with its bounded authority. `elf`/`argv` are held
// by the caller (they must outlive the service). Returns the service index, or
// -1 on failure (registry full or invalid authority).
int service_register(const char *name, const void *elf, uint32_t elf_size,
                     int argc, const char *const *argv,
                     const svc_authority_t *auth, uint32_t max_restarts);

// Record that the named service's instance `task_id` is running (used to bind
// an already-created service to the supervisor). Returns 0, or -1 if the name
// is not registered.
int service_track_started(const char *name, uint64_t task_id);

// Notify the supervisor that `task` died. Called from the scheduler's task-death
// path while the task is still alive (before it is reaped/destroyed), so its
// CSpace is valid for cascade revocation. No-op for unregistered tasks.
void service_on_task_exit(struct task *task, uint64_t exit_code);

// Return the instance generation of the managed service whose current instance
// is `task_id` (0 if the task is not a managed service instance). A restarted
// instance observes a generation >= 2, so a driver can tell a restart from a
// first start.
uint64_t service_gen_for_task(uint64_t task_id);

// Return the current instance generation of the managed service `name` (0 if
// not registered). The drvcrash gate uses this to detect a reincarnation.
uint64_t service_gen_for_name(const char *name);

// Restart any service that has a pending, claimed restart. Called from the idle
// loop. No-op when nothing is pending.
void service_poll(void);

#endif // BRAINIX_SERVICE_H
