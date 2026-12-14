#include "cap.h"
// BrainixKernel — task.h
#ifndef BRAINIX_TASK_H
#define BRAINIX_TASK_H

#include <stdint.h>
#include "elf.h"
#include "cred.h"
#include "ipc.h"

#define TASK_NAME_MAX   16
#define TASK_STACK_SIZE 8192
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

#define FD_RIGHT_READ     IPC_FILE_RIGHT_READ
#define FD_RIGHT_WRITE    IPC_FILE_RIGHT_WRITE
#define FD_RIGHT_DELEGATE IPC_FILE_RIGHT_DELEGATE
#define FD_RIGHT_ALL      IPC_FILE_RIGHT_ALL

typedef struct {
    int      used;
    int      src;         // TFD_*
    int      flags;
    uint32_t offset;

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
} task_fd_t;

typedef enum {
    TASK_READY   = 0,
    TASK_RUNNING = 1,
    TASK_BLOCKED = 2,
    TASK_DEAD    = 3,
    TASK_REAPED  = 4,
} task_state_t;

typedef struct task {
    cspace_t *cspace;    // Capability Space (Этап 2)
    uint64_t      sp_saved;
    uint64_t      id;
    char          name[TASK_NAME_MAX];
    task_state_t  state;
    struct task  *next;
    int           to_window;
    int           console_server;
    int           vfs_backend;
    uint64_t      kstack_base;
    uint64_t      ttbr0_pa;
    uint16_t      asid;
    uint64_t      heap_end;
    uint64_t      parent_id;
    uint64_t      exit_code;
    // Non-zero while the task is executing a syscall. Kept per task (not per
    // CPU) so blocking syscalls and per-CPU idle tasks cannot inherit it.
    volatile int  in_syscall;
    // Set by the CPU that actually switched away from this task. Until then
    // the task may still be using its kernel stack, so another CPU must not
    // reap/free it (SMP exit/free race).
    volatile int  switched_out;
    task_fd_t     fds[TASK_MAX_FDS];
    struct cred  *cred;
} task_t;

static inline void task_clear_service_roles(task_t *task) {
    if (!task) return;
    task->console_server = 0;
    task->vfs_backend = 0;
}

task_t *task_create(const char *name, void (*fn)(void));
task_t *task_create_user(const char *name, const void *code, unsigned long code_size);
task_t *task_create_from_elf(const char *name, const void *elf, uint32_t elf_size);
task_t *task_create_from_elf_ex(const char *name, const void *elf, uint32_t elf_size,
                                int argc, const char *const *argv);

int task_load_elf_into(uint64_t l0_pa, uint16_t asid,
                       const void *elf, uint32_t elf_size,
                       elf_info_t *out_info);

int task_setup_user_stack(uint64_t l0_pa, uint16_t asid,
                          int argc, const char *const *argv,
                          uint64_t *out_sp, uint64_t *out_argv);

task_t *task_fork_clone(task_t *parent, uint64_t new_l0, uint16_t new_asid,
                       uint64_t parent_frame_sp);
int task_fd_retain(task_fd_t *fd);
void task_fd_release(task_fd_t *fd);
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
