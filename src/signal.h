// BrainixKernel — signal.h
// POSIX signal state and delivery (Roadmap 2.0 item 3).
#ifndef BRAINIX_SIGNAL_H
#define BRAINIX_SIGNAL_H

#include <stdint.h>
#include <posix_abi.h>

#define SIGNAL_MAX POSIX_NSIG

// Compact per-signal origin record. Standard signals coalesce, so the most
// recent post overwrites this (matching POSIX's single pending instance).
typedef struct {
    int32_t  code;      // SI_USER, CLD_EXITED, ...
    int32_t  pid;       // sender or child pid
    uint32_t uid;       // sender or child effective uid
    int32_t  status;    // SIGCHLD status
    uint64_t addr;      // SIGSEGV/SIGBUS fault address
} signal_info_t;

// Per-task signal state. Signal numbers are 1..31; bit 0 is unused.
typedef struct {
    uint64_t handler[SIGNAL_MAX];   // 0 = SIG_DFL, 1 = SIG_IGN, else user VA
    uint64_t flags[SIGNAL_MAX];
    uint64_t restorer[SIGNAL_MAX];  // user-space sigreturn trampoline
    uint64_t mask[SIGNAL_MAX];      // extra signals blocked while running
    uint64_t pending;               // signals posted but not yet delivered
    uint64_t blocked;               // current blocked mask
    signal_info_t info[SIGNAL_MAX]; // origin of the pending instance

    // A deliverable signal arrived while the task was blocked in (or entering)
    // a syscall. The dispatcher turns this into EINTR or a restart after the
    // handler runs.
    volatile uint8_t interrupt;
    // Set while a handler for an interrupted, SA_RESTART syscall is about to
    // run. Delivery records the user frame VA; sigreturn restores the saved
    // syscall arguments and rewinds ELR only for that exact frame, so nested
    // handlers cannot consume an outer restart.
    uint8_t  restart_armed;
    uint64_t restart_frame;         // user VA of the frame that restarts
    uint64_t restart_args[6];       // saved x0..x5
} task_signal_t;

struct task;

void signal_task_init(task_signal_t *sig);
void signal_task_fork(task_signal_t *dst, const task_signal_t *src);
// exec resets caught handlers to SIG_DFL (ignored ones stay ignored) and
// clears the pending/blocked sets, as POSIX requires for a fresh image.
void signal_task_exec(task_signal_t *sig);

// rt_sigaction / rt_sigprocmask helpers (validate and copy in/out).
int signal_action_set(task_signal_t *sig, int signo,
                      const posix_sigaction_t *act, posix_sigaction_t *old);
int signal_mask_set(task_signal_t *sig, int how, uint64_t set,
                    uint64_t *old_bits);

// Post a signal with no permission check (kernel-generated signals).
void signal_post(task_signal_t *sig, int signo);
// Post with origin information (kill sender, child exit, fault address).
void signal_post_info(task_signal_t *sig, int signo,
                      const signal_info_t *info);
// Lowest pending signal that would actually be delivered (not blocked and not
// default-ignored), or 0 when none. Shared by delivery and EINTR handling.
int signal_next_deliverable(const task_signal_t *sig);
// kill(2): resolve the target, check credentials, post.
int signal_send(uint64_t target_id, int signo);
// kill(-pgid) / kill(0) / kill(-1): post to every process-group leader whose
// pgid matches (`pgid` 0 = all tasks). `skip_self` excludes the caller, which
// kill(-1) requires. Returns 0 when at least one signal was posted.
int signal_send_group(uint64_t pgid, int signo, int skip_self);
// Permission-only check for kill(pid, 0); returns 0 or -errno.
int signal_probe(uint64_t target_id);
int signal_probe_group(uint64_t pgid, int skip_self);
// SIGCHLD to a parent when one of its children exits. `status` is the exit
// code (CLD_EXITED) or terminating signal (CLD_KILLED), `code` the si_code.
void signal_notify_child_exit(uint64_t parent_id, uint64_t child_id,
                              uint32_t child_uid, int32_t status, int32_t code);

// Deliver the lowest pending, unblocked signal by rewriting the EL0 exception
// frame at `sp`. Returns the frame to restore; `*switched` is set when a fatal
// default action made the current task die (the returned frame then belongs to
// another task).
uint64_t signal_deliver_frame(uint64_t sp, int *switched);

// SYS_RT_SIGRETURN: restore the context saved in the user frame pointer in x0.
uint64_t signal_rt_sigreturn(uint64_t sp);

#endif
