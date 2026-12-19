#include "cap.h"
// BrainixKernel — task.h
#ifndef BRAINIX_TASK_H
#define BRAINIX_TASK_H

#include <stdint.h>
#include "elf.h"
#include "cred.h"
#include "ipc.h"
#include "fp.h"
#include "signal.h"
#include "spinlock.h"

#define TASK_NAME_MAX   16
#define TASK_SMMU_RIDS  4
// Kernel stack per task. The GUI path (window manager -> wallpaper/TrueType ->
// telemetry) already uses more than half of 8 KiB, so a 16 KiB stack leaves
// headroom for deep call chains. Large buffers (page tables, 4 KiB scheduler
// snapshots) must stay off the stack: an overflow here is not caught by a
// guard page and would silently corrupt the neighbouring physical page.
#define TASK_STACK_SIZE 16384
#define TASK_USTACK_SIZE 4096
#define TASK_MAX_ARGC   16
#define TASK_MAX_FDS    16

#define SPSR_EL1H_UNMASKED 0x5ULL
#define SPSR_EL0T_UNMASKED 0x0ULL

// Тип источника fd.
#define TFD_UNUSED      0
#define TFD_INITRD      1
#define TFD_BKFS        2
#define TFD_PIPE_READ   3
#define TFD_PIPE_WRITE  4
#define TFD_SOCKET      5
#define TFD_TCP         6
#define TFD_IPC         7
#define TFD_DIR         8

#define FD_RIGHT_READ     IPC_FILE_RIGHT_READ
#define FD_RIGHT_WRITE    IPC_FILE_RIGHT_WRITE
#define FD_RIGHT_DELEGATE IPC_FILE_RIGHT_DELEGATE
#define FD_RIGHT_ALL      IPC_FILE_RIGHT_ALL

// Per-descriptor flags (task_fd_t.fd_flags / status_flags).
#define FD_FLAG_CLOEXEC    0x01
#define FD_STATUS_APPEND   0x01
#define FD_STATUS_NONBLOCK 0x02

typedef struct {
    int      used;
    int      src;         // TFD_*
    int      flags;
    uint32_t offset;
    // Per-descriptor status kept out of `flags` (which holds the raw open
    // encoding): FD_FLAG_CLOEXEC and the fcntl F_SETFL status bits.
    uint8_t  fd_flags;     // FD_FLAG_CLOEXEC
    uint8_t  status_flags; // FD_STATUS_APPEND | FD_STATUS_NONBLOCK

    // TFD_INITRD:
    const void *file;

    // TFD_BKFS:
    int      bkfs_inode;

    // TFD_PIPE_*:
    int      pipe_idx;

    // TFD_SOCKET:
    int      sock_idx;

    // TFD_TCP:
    int      tcp_idx;

    // TFD_IPC:
    int      ipc_idx;
    uint8_t  ipc_endpoint;
    uint8_t  ipc_rights;
    uint8_t  file_rights;
    uint8_t  vfs_proxy;
    int32_t  cap_idx;   // CSpace descriptor capability token (Stage 5); -1 = none
    uint64_t cap_gen;   // token generation (stale-detection after slot reuse)
} task_fd_t;

// ------------------------------------------------------------------
// Process-level resources shared by a thread group (docs/threads-futex-audit.md).
// ------------------------------------------------------------------

// The address space: page tables, the ASID that tags them, and the user-VA
// cursors that live in it. `refs` counts task_t owners (fork makes a fresh mm
// with refs == 1, a thread clone bumps it); `live` counts threads of the group
// that have not exited yet, so the parent is told about the group, not a
// thread. The ASID belongs to the mm: every thread of a group uses the same
// TTBR0/ASID pair, so an ASID-wide TLB invalidate is valid for all of them.
typedef struct task_mm {
    uint32_t   refs;
    uint32_t   live;
    uint64_t   ttbr0_pa;
    uint16_t   asid;
    uint16_t   pad0;
    uint32_t   pad1;
    uint64_t   mmap_base;
    uint64_t   heap_end;
    // Serialises page-table and VA-cursor mutations between threads of the
    // group (mmap/munmap/mprotect/brk and the COW fault path).
    spinlock_t lock;
} task_mm_t;

// The descriptor table, refcounted so CLONE_FILES/CLONE_THREAD can share it
// while fork keeps an independent copy.
typedef struct task_fdtable {
    uint32_t  refs;
    uint32_t  pad;
    task_fd_t fds[TASK_MAX_FDS];
} task_fdtable_t;

// CLONE_FS state. The namespace is flat, so the umask is the only mutable
// piece; cwd is always "/".
typedef struct task_fs {
    uint32_t refs;
    uint32_t umask;
} task_fs_t;

typedef enum {
    TASK_READY   = 0,
    TASK_RUNNING = 1,
    TASK_BLOCKED = 2,
    TASK_DEAD    = 3,
    TASK_REAPED  = 4,
    // A group leader that has exited while its threads are still alive. It is
    // never scheduled and never reported to the parent; the last thread turns
    // it into TASK_DEAD.
    TASK_EXITING = 5,
} task_state_t;

typedef struct task {
    // Per-task EL0 pointer-authentication key (APIA). These MUST stay at
    // offsets 0 and 8: the exception exit path loads them directly from the
    // current task (RESTORE_FULL_FRAME in src/_start.S, checked by
    // _Static_assert in src/pac.c). fork() and thread clone inherit the key
    // so a copied user stack with signed return addresses still authenticates.
    uint64_t      pac_lo;
    uint64_t      pac_hi;
    cspace_t *cspace;    // Capability Space (Этап 2)
    uint64_t      sp_saved;
    uint64_t      id;
    // CNTPCT wall-clock (ms) when the task was created. fork/thread clone
    // inherit it, so "age" in the System Monitor is the process age, not the
    // thread age.
    uint64_t      start_ms;
    char          name[TASK_NAME_MAX];
    task_state_t  state;
    struct task  *next;
    int           to_window;
    int           console_server;
    int           vfs_backend;
    // Set by the supervisor when this task is a supervised EL0 service
    // instance (telemetry: the System Monitor labels it as a service).
    int           service;
    uint64_t      kstack_base;
    // Process-level resources (shared by threads, copied by fork).
    task_mm_t      *mm;
    task_fdtable_t *fdtab;
    task_fs_t      *fs;
    uint64_t      parent_id;
    // Thread group. For a group leader tgid == id; every thread of the group
    // carries the leader's id and never appears as a child to wait4/waitid.
    uint64_t      tgid;
    int           is_thread;
    // POSIX process group and session. Both are inherited by fork and thread
    // clone; setpgid()/setsid() update every task of the group.
    uint64_t      pgid;
    uint64_t      sid;
    // CLONE_VM|CLONE_VFORK child: a separate process that shares the parent's
    // address space until it execs (or exits). The parent is suspended in
    // clone() until then. `vfork_parent_id` names the blocked parent and
    // `vfork_done` is set by exec so the parent can resume.
    int           is_vfork;
    uint64_t      vfork_parent_id;
    int           vfork_done;
    // Set by a successful exec; used by setpgid() to reject changing the
    // group of a child that has already exec'd.
    int           did_exec;
    // A parent suspended in clone(CLONE_VFORK): the child's id and the value
    // clone() must return once the child execs or exits.
    uint64_t      vfork_child_id;
    uint64_t      vfork_result;
    // CLONE_CHILD_CLEARTID / CLONE_CHILD_SETTID targets (user VAs).
    uint64_t      clear_child_tid;
    uint64_t      set_child_tid;
    // Futex wait registration, protected by sched_lock. `futex_mm` is the
    // task_mm pointer used as the (address space, uaddr) key.
    uint64_t      futex_mm;
    uint64_t      futex_addr;
    uint32_t      futex_bits;
    uint64_t      futex_deadline_ns;
    volatile int  futex_waiting;
    // Robust futex list head, stored by SYS_SET_ROBUST_LIST. Not walked yet.
    uint64_t      robust_list;
    uint64_t      exit_code;
    // Non-zero when the task was terminated by a signal (the signal number).
    // Used for SIGCHLD si_code/si_status while exit_code stays 128+signo.
    int           exit_signal;
    // Non-zero while the task is executing a syscall. Kept per task (not per
    // CPU) so blocking syscalls and per-CPU idle tasks cannot inherit it.
    volatile int  in_syscall;
    // Set by the CPU that actually switched away from this task. Until then
    // the task may still be using its kernel stack, so another CPU must not
    // reap/free it (SMP exit/free race).
    volatile int  switched_out;
    // EL0 driver framework: count of device IRQs delivered to this task since
    // it registered as a device driver (incremented by the kernel IRQ path,
    // read by SYS_DEV_IRQ_COUNT). Non-zero only for a registered driver task.
    volatile uint64_t dev_irq_count;
    // PCI stream ids (RIDs) this driver owns behind the SMMUv3. A driver with
    // two devices (inputd's keyboard + tablet) owns two streams; every DMA
    // buffer it registers is mapped into all of them.
    uint32_t      smmu_rids[TASK_SMMU_RIDS];
    uint32_t      smmu_rid_count;
    // Monotonic deadline (ns) for a blocked nanosleep, 0 when not sleeping.
    // The timer IRQ wakes only sleepers whose deadline has passed.
    uint64_t      sleep_deadline_ns;
    // POSIX signal handlers, masks, and pending set (Roadmap 2.0 item 3).
    task_signal_t sig;
    // Console (implicit fds 0-2) fcntl F_SETFL status bits and the geometry
    // reported by TIOCGWINSZ (there is no line discipline).
    uint8_t       console_status;
    uint16_t      console_rows;
    uint16_t      console_cols;
    struct cred  *cred;
    // Full SIMD/FP context (V0-V31 + FPCR + FPSR), FP_STATE_WORDS words. Only
    // the kernel uses FP (fb.c pixel ops, always in task context), so it is
    // saved/restored at the single context-switch point, not on every
    // exception. Userland is compiled -mgeneral-regs-only and never touches
    // the FP registers, so a task's fp_state is meaningful only for kernel
    // tasks that called an NEON primitive.
    uint64_t      fp_state[FP_STATE_WORDS] __attribute__((aligned(16)));
} task_t;

// Idle tasks are the per-CPU WFI loops; telemetry classifies them by name
// because an AP can run a different slot's idle task object.
static inline int task_is_idle_task(const task_t *t) {
    return t && t->name[0] == 'i' && t->name[1] == 'd' && t->name[2] == 'l' &&
           t->name[3] == 'e' && t->name[4] == 0;
}

static inline void task_clear_service_roles(task_t *task) {
    if (!task) return;
    task->console_server = 0;
    task->vfs_backend = 0;
}

// Process-level resource accessors. Kernel/idle tasks and host-test tasks may
// have no mm at all (ttbr0_pa == 0).
static inline uint64_t task_ttbr0(const task_t *t) {
    return (t && t->mm) ? t->mm->ttbr0_pa : 0;
}
static inline uint16_t task_asid(const task_t *t) {
    return (t && t->mm) ? t->mm->asid : 0;
}

static inline void task_mm_ref(task_mm_t *mm) {
    if (mm) __atomic_add_fetch(&mm->refs, 1, __ATOMIC_RELAXED);
}
static inline void task_fdtab_ref(task_fdtable_t *fdtab) {
    if (fdtab) __atomic_add_fetch(&fdtab->refs, 1, __ATOMIC_RELAXED);
}
static inline void task_fs_ref(task_fs_t *fs) {
    if (fs) __atomic_add_fetch(&fs->refs, 1, __ATOMIC_RELAXED);
}
static inline void cspace_ref(cspace_t *cs) {
    if (cs) __atomic_add_fetch(&cs->refs, 1, __ATOMIC_RELAXED);
}

// Release a reference; returns 1 when the caller was the last owner and must
// run the teardown. This is the exact predicate task_destroy() uses.
static inline int task_mm_put(task_mm_t *mm) {
    return mm && __atomic_sub_fetch(&mm->refs, 1, __ATOMIC_ACQ_REL) == 0;
}
static inline int task_fdtab_put(task_fdtable_t *fdtab) {
    return fdtab && __atomic_sub_fetch(&fdtab->refs, 1, __ATOMIC_ACQ_REL) == 0;
}
static inline int task_fs_put(task_fs_t *fs) {
    return fs && __atomic_sub_fetch(&fs->refs, 1, __ATOMIC_ACQ_REL) == 0;
}
static inline int cspace_put(cspace_t *cs) {
    return cs && __atomic_sub_fetch(&cs->refs, 1, __ATOMIC_ACQ_REL) == 0;
}

task_t *task_create(const char *name, void (*fn)(void));
task_t *task_create_user(const char *name, const void *code, unsigned long code_size);
task_t *task_create_from_elf(const char *name, const void *elf, uint32_t elf_size);
task_t *task_create_from_elf_ex(const char *name, const void *elf, uint32_t elf_size,
                                int argc, const char *const *argv);

int task_load_elf_into(uint64_t l0_pa, uint16_t asid,
                       const void *elf, uint32_t elf_size,
                       elf_info_t *out_info);

// Builds the Linux-compatible initial stack: argc/argv/envp plus an ELF
// auxiliary vector (AT_PHDR points at a copy of the program headers). The
// legacy x0/x1 registers still carry argc/argv for Brainix's own crt0.
int task_setup_user_stack(uint64_t l0_pa, uint16_t asid,
                          int argc, const char *const *argv,
                          int envc, const char *const *envp,
                          const uint8_t *elf, uint32_t elf_size,
                          const elf_info_t *info,
                          uint32_t uid, uint32_t euid,
                          uint32_t gid, uint32_t egid,
                          uint64_t *out_sp, uint64_t *out_argv);

task_t *task_fork_clone(task_t *parent, uint64_t new_l0, uint16_t new_asid,
                       uint64_t parent_frame_sp);

// clone(CLONE_VM|CLONE_THREAD): a new thread in `parent`'s thread group. It
// shares the address space, fd table, fs state and CSpace (each refcounted),
// gets its own kernel stack, and starts on the caller-provided user stack with
// the copied syscall frame returning 0. `tls` is stored in the child's saved
// TPIDR_EL0 (CLONE_SETTLS). Returns NULL on failure.
task_t *task_clone_thread(task_t *parent, uint64_t user_sp, uint64_t tls,
                          uint64_t parent_frame_sp);
// clone(CLONE_VM|CLONE_VFORK): a separate process (own tgid, reported to its
// parent) that shares `parent`'s address space until it execs. The fd table,
// fs state and CSpace are copied like fork. `user_sp` is the child's user
// stack (0 keeps the parent's), `tls` its TPIDR_EL0. The parent is expected to
// suspend itself until the child execs or exits. Returns NULL on failure.
task_t *task_clone_vfork(task_t *parent, uint64_t user_sp, uint64_t tls,
                         uint64_t parent_frame_sp);
int task_fd_retain(task_fd_t *fd);
// Map IPC descriptor rights to the capability rights a descriptor token grants.
// SEND writes the channel, RECEIVE/MAP read it, DELEGATE transfers it. The
// mapping is the same on mint and on the operation check, so a correctly minted
// token is exactly as permissive as the fd's IPC rights (it only differentiates
// when the token is revoked, denying the operation even if the fd rights grant
// it).
static inline uint32_t cap_rights_from_ipc(uint8_t ipc_rights) {
    uint32_t r = 0;
    if (ipc_rights & IPC_RIGHT_SEND)     r |= CAP_RIGHT_WRITE;
    if (ipc_rights & IPC_RIGHT_RECEIVE)  r |= CAP_RIGHT_READ;
    if (ipc_rights & IPC_RIGHT_MAP)      r |= CAP_RIGHT_READ;
    if (ipc_rights & IPC_RIGHT_DELEGATE) r |= CAP_RIGHT_DELEGATE;
    return r;
}

// Map file descriptor rights (FD_RIGHT_* / IPC_FILE_RIGHT_*) to capability
// rights for a CAP_TYPE_VFS_NODE token.
static inline uint32_t cap_rights_from_file(uint8_t file_rights) {
    uint32_t r = 0;
    if (file_rights & FD_RIGHT_READ)     r |= CAP_RIGHT_READ;
    if (file_rights & FD_RIGHT_WRITE)    r |= CAP_RIGHT_WRITE;
    if (file_rights & FD_RIGHT_DELEGATE) r |= CAP_RIGHT_DELEGATE;
    return r;
}

// Mint a descriptor capability token for `task->fds[fd_idx]` (an IPC endpoint
// or VFS descriptor) into the task's CSpace, and record its slot index in the
// fd. On failure the fd's cap_idx is left at -1 (the descriptor then relies on
// its descriptor rights, no CSpace gate). Returns 0 on success, -1 otherwise.
int task_fd_mint_token(task_t *task, int fd_idx);

// Release an fd and revoke its descriptor capability token in `cs` (may be NULL
// if the token is revoked by cspace teardown instead). Resets the fd.
void task_fd_release(task_fd_t *fd, cspace_t *cs);
int task_install_ipc_endpoint(task_t *task, int ipc_idx, uint8_t endpoint,
                              uint8_t rights);
int task_adopt_ipc_endpoint_at(task_t *task, int fd, int ipc_idx,
                               uint8_t endpoint, uint8_t rights);
// Grant a bounded device-resource capability (MMIO window or DMA buffer) to a
// task's CSpace. Kernel-internal: used to hand a driver task its device
// resources, so the driver can only access the bytes its capability covers.
// Returns the capability index, or -1 on failure.
int task_grant_device_cap(task_t *task, cap_type_t type, uint64_t base,
                          uint64_t range_len, uint32_t rights);
void task_destroy(task_t *t);

#endif
