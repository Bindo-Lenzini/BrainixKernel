// BrainixKernel — sysinfo.h
//
// Telemetry and read-only introspection for the desktop (System Monitor and
// Crypto Vault & Capabilities). The kernel side reads the live scheduler,
// physical allocator, zero-copy pools, Crypto Vault and a task's CSpace; the
// userland side reaches the same data through SYS_SYSINFO / SYS_PROCINFO /
// SYS_CAPINFO (see <sysinfo_abi.h>).

#ifndef BRAINIX_SYSINFO_H
#define BRAINIX_SYSINFO_H

#include <stdint.h>
#include <sysinfo_abi.h>
#include "cap.h"

// Capture the boot time for uptime reporting. Call once, after the timer is up.
void sysinfo_init(void);

// Rate-limited CPU-load sampler (one sample every 500 ms, 96-sample history).
// Call from the GUI loop; cheap and safe at any time.
void sysinfo_poll(void);

// Fill a system summary. `cs` is the CSpace whose occupancy is reported
// (cspace_used/cspace_size); pass 0 to leave them zero.
void sysinfo_collect(brainix_sysinfo_t *out, cspace_t *cs);

// Copy the `index`-th process-group leader (in scheduler-list order) into
// *out. Returns 0, or -1 when the index is out of range.
int sysinfo_proc(uint32_t index, brainix_proc_t *out);

// Copy the live capability at `slot` of `cs`. Returns 0 or -1.
int sysinfo_cap(cspace_t *cs, uint32_t slot, brainix_capinfo_t *out);

// Copy up to `max` live capabilities of the task with `id` into `out` (sorted
// by slot) and return the number copied, or -1 if the task does not exist.
// The copy happens under the scheduler lock (lock order: scheduler -> CSpace;
// no CSpace path takes the scheduler lock), so the CSpace cannot be freed
// while it is being read.
int sysinfo_task_caps(uint64_t id, brainix_capinfo_t *out, int max);

// Find a process-group leader by exact name. Returns 0 and stores its id on
// success, -1 otherwise.
int sysinfo_find_task(const char *name, uint64_t *out_id);

// CPU-load history (percent of online CPUs running a non-idle task).
uint32_t sysinfo_history_len(void);
uint32_t sysinfo_history(uint32_t i);   // 0 = oldest retained sample

// Human-readable names for the UI.
const char *sysinfo_state_name(uint32_t state);
const char *sysinfo_cap_type_name(uint32_t type);
// Decode a capability target into `buf` (e.g. "slot 4", "BAR 0x10300000",
// "inode 12", "task 7"). Returns buf.
const char *sysinfo_cap_target(const brainix_capinfo_t *cap, char *buf, int max);

#endif // BRAINIX_SYSINFO_H
