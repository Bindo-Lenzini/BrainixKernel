// BrainixKernel — syscall.c
// FD-таблица теперь в task_t (per-process).

#include <stdint.h>
#include "protosw.h"
#include <stddef.h>
#include "syscall.h"
#include "task.h"
#include "cred.h"
#include "sched.h"
#include "initrd.h"
#include "bkfs.h"
#include "ksh.h"
#include "uaccess.h"
#include "mmu.h"
#include "physmem.h"
#include "elf.h"
#include "pipe.h"
#include "socket.h"
#include "net.h"
#include "tcp.h"
#include "heap.h"
#include "ipc.h"
#include "cryptovault.h"
#include "sysinfo.h"
#include <sysinfo_abi.h>
#include "sbuf.h"
#include "ipc_ring.h"
#include "cpu.h"
#include "dev.h"
#include "service.h"
#include "virtio_net.h"
#include "blk.h"
#include "input.h"
#include "gpu.h"
#include "fb.h"
#include <fb_abi.h>
#include "smmu.h"
#include "rtc.h"
#include "random.h"
#include "spinlock.h"
#include <vfs_protocol.h>
#include <posix_abi.h>

extern void uart_putc(char c);
extern void uart_puts(const char *s);
extern void uart_write(const char *s, uint64_t len);
extern void uart_putu(uint64_t v);
extern int  uart_rx_pop(uint8_t *out);

#define KIO_BUF 512
#define FD_BASE 3     // 0,1,2 — стандартные
#define CONSOLE_IPC_ENDPOINT 1
#define VFS_PROXY_RIGHTS IPC_FILE_RIGHT_ALL
// Internal syscall_dispatch marker: nanosleep has stored a deadline and must
// block; the dispatcher rewinds ELR so the syscall is re-run on wake.
#define SYSCALL_NANOSLEEP_PENDING ((uint64_t)(int64_t)(-0x4E534C50LL))

static spinlock_t g_getrandom_lock = SPINLOCK_INIT;

static uint64_t syscall_errno(int err) {
    return (uint64_t)(int64_t)(-(int64_t)err);
}

// A signal that interrupted a sleep reports the unslept time through the
// caller's `rem` pointer (POSIX: relative sleeps only) and clears the per-task
// deadline. The pointer comes from the saved syscall arguments because the
// signal may be delivered only after the syscall body has returned.
static void sleep_report_remaining(task_t *cur, const uint64_t *f, uint64_t nr) {
    uint64_t deadline = cur ? cur->sleep_deadline_ns : 0;
    if (cur) cur->sleep_deadline_ns = 0;
    if (!cur || !f || deadline == 0) return;

    const posix_timespec_t *rem;
    if (nr == SYS_NANOSLEEP) {
        rem = (const posix_timespec_t *)(uintptr_t)f[1];
    } else if (nr == SYS_CLOCK_NANOSLEEP) {
        if (f[1] & POSIX_TIMER_ABSTIME) return;   // rem is not updated
        rem = (const posix_timespec_t *)(uintptr_t)f[3];
    } else {
        return;
    }
    if (!rem) return;

    uint64_t now = now_ns();
    posix_timespec_t ts;
    posix_timespec_from_ns(deadline > now ? deadline - now : 0, &ts);
    (void)copy_to_user((void *)(uintptr_t)rem, &ts, sizeof(ts));
}

// A signal that arrived while the task was blocked in (or entering) a syscall
// turns into EINTR, unless the handler asked for SA_RESTART and the syscall is
// restartable. For a restart we save the syscall arguments; sigreturn rewinds
// ELR to re-issue the SVC after the handler returns.
static int syscall_take_interrupt(task_t *cur, uint64_t *f, uint64_t nr) {
    if (!cur || !__atomic_load_n(&cur->sig.interrupt, __ATOMIC_ACQUIRE))
        return 0;
    __atomic_store_n(&cur->sig.interrupt, 0, __ATOMIC_RELEASE);

    int signo = signal_next_deliverable(&cur->sig);
    if (signo == 0) {
        cur->sig.restart_armed = 0;
        return 0;
    }

    // Sleeps report EINTR and never restart, even with SA_RESTART.
    int is_sleep = nr == SYS_NANOSLEEP || nr == SYS_CLOCK_NANOSLEEP;
    if (is_sleep) sleep_report_remaining(cur, f, nr);

    int restart = cur->sig.handler[signo] > 1 &&
                  (cur->sig.flags[signo] & POSIX_SA_RESTART) && !is_sleep;
    if (restart) {
        for (int i = 0; i < 6; i++) cur->sig.restart_args[i] = f[i];
        cur->sig.restart_armed = 1;
    } else {
        cur->sig.restart_armed = 0;
    }

    f[0] = syscall_errno(POSIX_EINTR);
    return 1;
}

static int g_console_ipc_idx = -1;
static uint8_t g_uart_pending[KIO_BUF];
static size_t g_uart_pending_len;

void syscall_console_configure(int ipc_idx) {
    if (ipc_idx < 0 || !ipc_shared_page(ipc_idx)) return;
    g_console_ipc_idx = ipc_idx;
}

// ------------------------------------------------------------------
// Доступ к fd-таблице текущей задачи.
// ------------------------------------------------------------------
static task_fd_t *fd_slot(int fd) {
    task_t *cur = sched_current();
    if (!cur || !cur->fdtab) return 0;
    if (fd < 0 || fd >= TASK_MAX_FDS) return 0;
    return &cur->fdtab->fds[fd];
}

static task_fd_t *fd_used(int fd) {
    task_fd_t *f = fd_slot(fd);
    if (!f) return 0;
    if (!f->used) return 0;
    return f;
}

// Stage 5: descriptor capability gate. A bound descriptor (an IPC endpoint or
// VFS descriptor with a CSpace token) is usable only while its token is live and
// grants `cap_right`. Fds without a token (cap_idx < 0) fall back to their
// descriptor rights (backward compat, no CSpace gate). The check is additive:
// a correctly minted token grants exactly the fd's mapped rights, so it only
// denies once the token is revoked (service teardown / cascade), which is the
// point: revoking a service's CSpace invalidates its descriptors immediately.
static int task_fd_cap_ok(task_t *task, int fd, uint32_t cap_right) {
    if (!task || !task->cspace || !task->fdtab ||
        fd < 0 || fd >= TASK_MAX_FDS)
        return 0;
    task_fd_t *d = &task->fdtab->fds[fd];
    if (!d->used) return 0;
    if (d->cap_idx < 0) return 1;   // no token -> descriptor rights only

    cap_type_t type;
    uint64_t resource_id;
    if (d->vfs_proxy || d->src == TFD_BKFS || d->src == TFD_INITRD) {
        type = CAP_TYPE_VFS_NODE;
        resource_id = (uint64_t)fd;
    } else if (d->src == TFD_IPC) {
        type = CAP_TYPE_IPC_END;
        resource_id = ((uint64_t)(uint32_t)d->ipc_idx << 8) | d->ipc_endpoint;
    } else {
        return 1;   // not a descriptor-capability resource
    }
    return cap_descriptor_authorized(task->cspace, (uint32_t)d->cap_idx,
                                     d->cap_gen, type, resource_id, cap_right);
}

// True if the descriptor still has a live capability token for at least one
// of its read/write rights (used by lseek/fstat). Fds without a token pass.
static int task_fd_rights_cap_ok(task_t *task, int fd,
                                 const task_fd_t *descriptor) {
    if (!descriptor) return 0;
    if ((descriptor->file_rights & FD_RIGHT_READ) &&
        task_fd_cap_ok(task, fd, CAP_RIGHT_READ)) return 1;
    if ((descriptor->file_rights & FD_RIGHT_WRITE) &&
        task_fd_cap_ok(task, fd, CAP_RIGHT_WRITE)) return 1;
    return 0;
}

static void fd_clear_slot(task_fd_t *f) {
    f->used       = 0;
    f->src        = TFD_UNUSED;
    f->flags      = 0;
    f->offset     = 0;
    f->file       = 0;
    f->bkfs_inode = -1;
    f->pipe_idx   = -1;
    f->sock_idx   = -1;
    f->tcp_idx    = -1;
    f->ipc_idx    = -1;
    f->ipc_endpoint = 0;
    f->ipc_rights = 0;
    f->file_rights = 0;
    f->vfs_proxy = 0;
    f->cap_idx = -1;
    f->cap_gen = 0;
}

static int copy_user_string(char *dst, const char *user_string,
                            size_t capacity) {
    if (!dst || !user_string || capacity == 0) return 0;

    uintptr_t source = (uintptr_t)user_string;
    for (size_t i = 0; i < capacity; i++) {
        if (source > UINTPTR_MAX - i ||
            copy_from_user(&dst[i], (const void *)(source + i), 1) < 0) {
            return 0;
        }
        if (dst[i] == 0) return 1;
    }
    return 0;
}

// Like copy_user_string(), but distinguishes a fault (-EFAULT) from an
// unterminated path (-ENAMETOOLONG): returns 0 on success, negative errno.
static int copy_user_path_errno(char *dst, const char *user_path,
                                size_t capacity) {
    if (!dst || !user_path || capacity == 0) return -POSIX_EFAULT;
    uintptr_t source = (uintptr_t)user_path;
    for (size_t i = 0; i < capacity; i++) {
        if (source > UINTPTR_MAX - i ||
            copy_from_user(&dst[i], (const void *)(source + i), 1) < 0) {
            return -POSIX_EFAULT;
        }
        if (dst[i] == 0) return 0;
    }
    return -POSIX_ENAMETOOLONG;
}

static int bkfs_access_allowed(task_t *task, int inode, int want) {
    uint32_t uid, gid, mode;
    if (!task || !task->cred ||
        bkfs_get_metadata(inode, &uid, &gid, &mode) != BKFS_OK) {
        return 0;
    }
    return cred_may_access(task->cred, mode, uid, gid, want);
}

static int task_has_console_right(const task_t *task, uint8_t right) {
    if (!task || g_console_ipc_idx < 0) return 0;
    for (int i = 0; i < TASK_MAX_FDS; i++) {
        const task_fd_t *descriptor = &task->fdtab->fds[i];
        if (descriptor->used && descriptor->src == TFD_IPC &&
            descriptor->ipc_idx == g_console_ipc_idx &&
            descriptor->ipc_endpoint == CONSOLE_IPC_ENDPOINT &&
            (descriptor->ipc_rights & right) == right) {
            return 1;
        }
    }
    return 0;
}

// ------------------------------------------------------------------
// write
// ------------------------------------------------------------------
static uint64_t sys_write(int fd, const void *user_buf, size_t len) {
    if (!user_buf || len == 0) return 0;

    task_fd_t *f = fd_used(fd);

    // fd 1/2 без override — идут в UART или ksh.
    if (!f && (fd == 1 || fd == 2)) {
        task_t *cur = sched_current();
        if (cur && task_ttbr0(cur) && !cur->to_window &&
            !cur->console_server &&
            !task_has_console_right(cur, IPC_RIGHT_SEND)) {
            return (uint64_t)-1;
        }
        if (len > KIO_BUF) len = KIO_BUF;
        uint8_t kbuf[KIO_BUF];
        if (copy_from_user(kbuf, user_buf, len) < 0) return (uint64_t)-1;

        if (cur && cur->to_window) {
            ksh_out_write((const char *)kbuf, (uint32_t)len);
        } else if (g_console_ipc_idx >= 0 && cur &&
                   !cur->console_server) {
            size_t sent = 0;
            while (sent < len) {
                uint32_t chunk = (uint32_t)(len - sent);
                if (chunk > IPC_MESSAGE_MAX) chunk = IPC_MESSAGE_MAX;
                int result = ipc_send(g_console_ipc_idx,
                                      CONSOLE_IPC_ENDPOINT,
                                      kbuf + sent, chunk);
                if (result < 0) {
                    if (sent != 0) return sent;
                    return result == IPC_EAGAIN
                        ? (uint64_t)(int64_t)IPC_EAGAIN : (uint64_t)-1;
                }
                sched_wake_blocked();
                sent += (size_t)result;
                if ((uint32_t)result < chunk) break;
            }
            return sent;
        } else {
            // Write the whole message as one atomic UART transaction. The
            // console-server marker (BRAINIX_CONSOLE_SERVER_READY) and any other
            // fd 1/2 write must never interleave with a concurrent kernel
            // uart_puts or dev_log, or the exact marker substring the smoke test
            // greps for would be corrupted.
            uart_write((const char *)kbuf, len);
        }
        return len;
    }

    if (!f) return (uint64_t)-1;

    // BKFS file.
    if (f->src == TFD_BKFS) {
        task_t *cur = sched_current();
        if (!(f->file_rights & FD_RIGHT_WRITE) ||
            !task_fd_cap_ok(cur, fd, CAP_RIGHT_WRITE) ||
            !bkfs_access_allowed(cur, f->bkfs_inode, CRED_W)) {
            return (uint64_t)-1;
        }
        if (len > KIO_BUF) len = KIO_BUF;
        uint8_t kbuf[KIO_BUF];
        if (copy_from_user(kbuf, user_buf, len) < 0) return (uint64_t)-1;
        // fcntl(F_SETFL, O_APPEND): every write goes to the current EOF.
        if (f->status_flags & FD_STATUS_APPEND) {
            int sz = bkfs_size(f->bkfs_inode);
            if (sz < 0) return (uint64_t)-1;
            f->offset = (uint32_t)sz;
        }
        int w = bkfs_write_at_for(f->bkfs_inode, f->offset, kbuf,
                                  (uint32_t)len, cur->cred);
        if (w < 0) return (uint64_t)-1;
        f->offset += (uint32_t)w;
        return (uint64_t)w;
    }

    // Pipe write.
    if (f->src == TFD_PIPE_WRITE) {
        size_t done = 0;
        uint8_t kbuf[KIO_BUF];
        while (done < len) {
            size_t chunk = len - done;
            if (chunk > KIO_BUF) chunk = KIO_BUF;
            if (copy_from_user(kbuf, (const uint8_t *)user_buf + done, chunk) < 0)
                return done > 0 ? done : (uint64_t)-1;
            int w = pipe_write(f->pipe_idx, kbuf, (uint32_t)chunk);
            if (w < 0) return done > 0 ? done : (uint64_t)-1;
            done += w;
            if ((uint32_t)w < chunk) break;   // pipe полон, отдаём что есть
        }
        // Data (or EOF from a closed end) is a readiness transition for a
        // task blocked in poll().
        if (done != 0) sched_wake_blocked();
        return done;
    }

    return (uint64_t)-1;
}

// ------------------------------------------------------------------
// read
// ------------------------------------------------------------------
static uint64_t sys_read(int fd, void *user_buf, size_t len) {
    if (!user_buf || len == 0) return 0;

    task_fd_t *f = fd_used(fd);

    // fd 0 без override — UART.
    if (!f && fd == 0) {
        task_t *cur = sched_current();
        if (cur && task_ttbr0(cur) && !cur->console_server &&
            !task_has_console_right(cur, IPC_RIGHT_RECEIVE)) {
            return (uint64_t)-1;
        }
        if (len > KIO_BUF) len = KIO_BUF;
        uint8_t kbuf[KIO_BUF];
        if (g_console_ipc_idx >= 0 && cur && !cur->console_server &&
            !cur->to_window) {
            uint32_t capacity = (uint32_t)len;
            if (capacity > IPC_MESSAGE_MAX) capacity = IPC_MESSAGE_MAX;
            ipc_message_info_t peeked;
            int result = ipc_peek_message(
                g_console_ipc_idx, CONSOLE_IPC_ENDPOINT, kbuf, capacity,
                &peeked);
            if (result <= 0) return (uint64_t)(int64_t)result;
            if (peeked.transfer_type != IPC_TRANSFER_NONE)
                return (uint64_t)-1;
            if (copy_to_user(user_buf, kbuf, (size_t)result) < 0)
                return (uint64_t)-1;
            ipc_message_info_t consumed;
            if (!ipc_consume_message(g_console_ipc_idx, CONSOLE_IPC_ENDPOINT,
                                     peeked.sequence, &consumed))
                return (uint64_t)-1;
            sched_wake_blocked();
            return (uint64_t)result;
        }

        size_t got = g_uart_pending_len;
        if (got > len) got = len;
        int stop_at_newline = 0;
        if (!cur || !cur->console_server) {
            for (size_t i = 0; i < g_uart_pending_len; i++) {
                if (g_uart_pending[i] == '\n') {
                    stop_at_newline = 1;
                    break;
                }
            }
        }
        while (g_uart_pending_len < len && !stop_at_newline) {
            uint8_t b;
            if (!uart_rx_pop(&b)) break;
            if (b == '\r') b = '\n';
            g_uart_pending[g_uart_pending_len++] = b;
            got++;
            if ((!cur || !cur->console_server) && b == '\n')
                stop_at_newline = 1;
        }
        if (got == 0) return 0;
        if (copy_to_user(user_buf, g_uart_pending, got) < 0)
            return (uint64_t)-1;
        for (size_t i = got; i < g_uart_pending_len; i++)
            g_uart_pending[i - got] = g_uart_pending[i];
        g_uart_pending_len -= got;
        return got;
    }

    if (!f) return (uint64_t)-1;

    if (f->src == TFD_INITRD) {
        task_t *cur = sched_current();
        if (!(f->file_rights & FD_RIGHT_READ) ||
            !task_fd_cap_ok(cur, fd, CAP_RIGHT_READ)) return (uint64_t)-1;
        const initrd_file_t *file = (const initrd_file_t *)f->file;
        if (len > KIO_BUF) len = KIO_BUF;
        uint8_t kbuf[KIO_BUF];
        uint32_t avail = file->size - f->offset;
        uint32_t take = (avail > len) ? (uint32_t)len : avail;
        for (uint32_t i = 0; i < take; i++) kbuf[i] = file->data[f->offset + i];
        if (take == 0) return 0;
        if (copy_to_user(user_buf, kbuf, take) < 0) return (uint64_t)-1;
        f->offset += take;
        return take;
    }

    if (f->src == TFD_BKFS) {
        task_t *cur = sched_current();
        if (!(f->file_rights & FD_RIGHT_READ) ||
            !task_fd_cap_ok(cur, fd, CAP_RIGHT_READ) ||
            !bkfs_access_allowed(cur, f->bkfs_inode, CRED_R)) {
            return (uint64_t)-1;
        }
        if (len > KIO_BUF) len = KIO_BUF;
        uint8_t kbuf[KIO_BUF];
        int r = bkfs_read_at(f->bkfs_inode, f->offset, kbuf, (uint32_t)len);
        if (r < 0) return (uint64_t)-1;
        if (r == 0) return 0;
        if (copy_to_user(user_buf, kbuf, (size_t)r) < 0) return (uint64_t)-1;
        f->offset += (uint32_t)r;
        return (uint64_t)r;
    }

    if (f->src == TFD_PIPE_READ) {
        if (len > KIO_BUF) len = KIO_BUF;
        uint8_t kbuf[KIO_BUF];
        uint64_t read_ticket;
        int r = pipe_peek_ticket(f->pipe_idx, kbuf, (uint32_t)len,
                                 &read_ticket);
        if (r == 0) return 0;                   // EOF
        if (r < 0) return (uint64_t)-2;         // EAGAIN
        if (copy_to_user(user_buf, kbuf, (size_t)r) < 0) return (uint64_t)-1;
        if (!pipe_consume_ticket(f->pipe_idx, read_ticket, (uint32_t)r))
            return (uint64_t)-1;
        sched_wake_blocked();   // a writer polled for room can retry
        return (uint64_t)r;
    }

    return (uint64_t)-1;
}

// ------------------------------------------------------------------
// open
// ------------------------------------------------------------------
static int fd_alloc_slot(void) {
    for (int i = FD_BASE; i < TASK_MAX_FDS; i++) {
        task_fd_t *f = fd_slot(i);
        if (f && !f->used) return i;
    }
    return -1;
}

static uint64_t sys_open(const char *user_name, int flags) {
    if (!user_name) return (uint64_t)-1;

    const int allowed_flags = BKFS_O_WRONLY | BKFS_O_RDWR |
                              BKFS_O_CREAT | BKFS_O_TRUNC;
    int access_mode = flags & (BKFS_O_WRONLY | BKFS_O_RDWR);
    if ((flags & ~allowed_flags) != 0 ||
        access_mode == (BKFS_O_WRONLY | BKFS_O_RDWR) ||
        ((flags & BKFS_O_TRUNC) && access_mode == BKFS_O_RDONLY)) {
        return (uint64_t)-1;
    }

    char kname[128];
    if (!copy_user_string(kname, user_name, sizeof(kname)) || kname[0] == 0)
        return (uint64_t)-1;

    int create  = (flags & BKFS_O_CREAT) ? 1 : 0;
    int trunc   = (flags & BKFS_O_TRUNC) ? 1 : 0;
    int writable = access_mode != BKFS_O_RDONLY;

    task_t *cur = sched_current();
    if (!cur || !cur->cred) return (uint64_t)-1;

    int fd = fd_alloc_slot();
    if (fd < 0) return (uint64_t)-1;

    if (bkfs_is_ready()) {
        int inode = bkfs_open_or_create_retain(
            kname, create, cur->cred, BKFS_DEFAULT_MODE);
        if (inode >= 0) {
            int want = 0;
            if (access_mode != BKFS_O_WRONLY) want |= CRED_R;
            if (writable) want |= CRED_W;
            if (!bkfs_access_allowed(cur, inode, want)) {
                bkfs_inode_release(inode);
                return (uint64_t)-1;
            }
            if (trunc && bkfs_truncate_for(inode, cur->cred) != BKFS_OK) {
                bkfs_inode_release(inode);
                return (uint64_t)-1;
            }
            task_fd_t *f = fd_slot(fd);
            f->used       = 1;
            f->src        = TFD_BKFS;
            f->flags      = flags;
            f->offset     = 0;
            f->file       = 0;
            f->bkfs_inode = inode;
            f->pipe_idx   = -1;
            f->file_rights =
                (access_mode != BKFS_O_WRONLY ? FD_RIGHT_READ : 0) |
                (writable ? FD_RIGHT_WRITE : 0) | FD_RIGHT_DELEGATE;
            // Stage 5: bind the VFS fd to a CSpace capability token so a service
            // teardown (CSpace revoke) invalidates the descriptor immediately.
            task_fd_mint_token(cur, fd);
            return (uint64_t)fd;
        }
    }

    const initrd_file_t *file = initrd_find(kname);
    if (file && !writable && !create && !trunc) {
        task_fd_t *f = fd_slot(fd);
        f->used       = 1;
        f->src        = TFD_INITRD;
        f->flags      = flags;
        f->offset     = 0;
        f->file       = file;
        f->bkfs_inode = -1;
        f->pipe_idx   = -1;
        f->file_rights = FD_RIGHT_READ | FD_RIGHT_DELEGATE;
        task_fd_mint_token(cur, fd);
        return (uint64_t)fd;
    }

    return (uint64_t)-1;
}

static uint64_t sys_close(int fd) {
    task_fd_t *f = fd_used(fd);
    if (!f) return (uint64_t)-1;
    task_t *cur = sched_current();
    task_fd_release(f, cur ? cur->cspace : 0);
    return 0;
}

static uint64_t sys_fd_restrict(int fd, uint64_t rights) {
    task_fd_t *descriptor = fd_used(fd);
    if (!descriptor) return (uint64_t)-1;

    uint8_t allowed_rights;
    if (descriptor->src == TFD_IPC && descriptor->vfs_proxy) {
        allowed_rights = VFS_PROXY_RIGHTS;
    } else if (descriptor->src == TFD_BKFS ||
               descriptor->src == TFD_INITRD) {
        allowed_rights = FD_RIGHT_ALL;
    } else {
        return (uint64_t)-1;
    }

    if ((rights & ~allowed_rights) != 0 ||
        (rights & ~descriptor->file_rights) != 0) {
        return (uint64_t)-1;
    }
    descriptor->file_rights = (uint8_t)rights;
    // Stage 5: re-mint the descriptor token so it grants exactly the restricted
    // rights (a restrict narrows the capability too, not just the fd rights).
    task_t *cur = sched_current();
    if (cur) task_fd_mint_token(cur, fd);
    return 0;
}

// ------------------------------------------------------------------
// readv / writev (Roadmap 2.0 item 3)
// ------------------------------------------------------------------

// A descriptor is usable for I/O when it is a live slot, or one of the implicit
// standard descriptors 0-2 (which have no slot but are answered by the console).
static int fd_io_valid(int fd) {
    if (fd < 0 || fd >= TASK_MAX_FDS) return 0;
    if (fd < FD_BASE) return 1;
    return fd_used(fd) != 0;
}

// [base, base+len) must stay inside the user VA range. Actual unmapped pages
// are still caught by the per-segment copy helpers; this only turns an
// obviously bogus iov_base into EFAULT instead of a generic I/O error.
static int user_range_ok(uint64_t base, size_t len) {
    return posix_user_range_ok(base, len);
}

// Fetch one iovec entry without wrapping the user address.
static int iovec_fetch(const posix_iovec_t *user_iov, int index,
                       posix_iovec_t *out) {
    uint64_t base = (uint64_t)(uintptr_t)user_iov;
    uint64_t off = (uint64_t)(unsigned)index * sizeof(posix_iovec_t);
    if (!user_iov || off > UINT64_MAX - sizeof(posix_iovec_t) ||
        base > UINT64_MAX - off - sizeof(posix_iovec_t))
        return -POSIX_EFAULT;
    if (copy_from_user(out, (const void *)(uintptr_t)(base + off),
                       sizeof(*out)) < 0)
        return -POSIX_EFAULT;
    return 0;
}

// Translate a legacy read/write result into the POSIX errno space: the only
// error the per-descriptor paths report distinctly is EAGAIN.
static uint64_t iovec_error(uint64_t ret) {
    return syscall_errno((int64_t)ret == IPC_EAGAIN ? POSIX_EAGAIN
                                                    : POSIX_EIO);
}

// Validate the iovec array through copy_from_user, never by dereferencing the
// user pointer directly: with PAN enabled (ARMv8.1+), an EL1 load from a
// user-accessible page faults unless uaccess has disabled PAN, and the
// generic posix_iovec_validate() helper reads iov[i] directly.
static int iovec_validate_user(const posix_iovec_t *user_iov, int iovcnt,
                               size_t *total) {
    if (!total) return -POSIX_EINVAL;
    if (iovcnt < 0 || iovcnt > POSIX_IOV_MAX) return -POSIX_EINVAL;
    if (iovcnt == 0) {
        *total = 0;
        return 0;
    }
    if (!user_iov) return -POSIX_EFAULT;
    size_t sum = 0;
    for (int i = 0; i < iovcnt; i++) {
        posix_iovec_t seg;
        int err = iovec_fetch(user_iov, i, &seg);
        if (err != 0) return err;
        if ((uint64_t)seg.iov_len > (uint64_t)INT64_MAX - sum)
            return -POSIX_EOVERFLOW;
        sum += seg.iov_len;
    }
    *total = sum;
    return 0;
}

static uint64_t sys_readv(int fd, const posix_iovec_t *user_iov, int iovcnt) {
    size_t total = 0;
    int valid = iovec_validate_user(user_iov, iovcnt, &total);
    if (valid < 0) return syscall_errno(-valid);
    if (!fd_io_valid(fd)) return syscall_errno(POSIX_EBADF);
    task_fd_t *df = fd_used(fd);
    if (df && df->src == TFD_DIR) return syscall_errno(POSIX_EISDIR);

    size_t done = 0;
    for (int i = 0; i < iovcnt; i++) {
        posix_iovec_t seg;
        int err = iovec_fetch(user_iov, i, &seg);
        if (err < 0) return done ? done : syscall_errno(-err);
        if (seg.iov_len == 0) continue;
        if (!user_range_ok((uint64_t)(uintptr_t)seg.iov_base, seg.iov_len))
            return done ? done : syscall_errno(POSIX_EFAULT);
        uint64_t r = sys_read(fd, seg.iov_base, seg.iov_len);
        if ((int64_t)r < 0) {
            if (done) break;
            return iovec_error(r);
        }
        done += (size_t)r;
        // A short segment (EOF, console message boundary) ends the transfer.
        if ((size_t)r < seg.iov_len) break;
    }
    return done;
}

static uint64_t sys_writev(int fd, const posix_iovec_t *user_iov, int iovcnt) {
    size_t total = 0;
    int valid = iovec_validate_user(user_iov, iovcnt, &total);
    if (valid < 0) return syscall_errno(-valid);
    if (!fd_io_valid(fd)) return syscall_errno(POSIX_EBADF);

    size_t done = 0;
    for (int i = 0; i < iovcnt; i++) {
        posix_iovec_t seg;
        int err = iovec_fetch(user_iov, i, &seg);
        if (err < 0) return done ? done : syscall_errno(-err);
        if (seg.iov_len == 0) continue;
        if (!user_range_ok((uint64_t)(uintptr_t)seg.iov_base, seg.iov_len))
            return done ? done : syscall_errno(POSIX_EFAULT);
        uint64_t r = sys_write(fd, seg.iov_base, seg.iov_len);
        if ((int64_t)r < 0) {
            if (done) break;
            return iovec_error(r);
        }
        done += (size_t)r;
        if ((size_t)r < seg.iov_len) break;
    }
    return done;
}

// ------------------------------------------------------------------
// fcntl / ioctl (Roadmap 2.0 item 3)
// ------------------------------------------------------------------

// Implicit standard descriptors 0-2 are the kernel console: there is no console
// fd type, so an unused slot in that range answers tty ioctls.
static int fd_is_tty(int fd) {
    if (fd < 0 || fd >= FD_BASE) return 0;
    return fd_used(fd) == 0;
}

// O_NONBLOCK is per descriptor; the implicit console keeps it in task state.
static int fd_nonblocking(int fd) {
    task_t *cur = sched_current();
    if (!cur) return 0;
    task_fd_t *f = fd_used(fd);
    if (f) return (f->status_flags & FD_STATUS_NONBLOCK) != 0;
    if (fd >= 0 && fd < FD_BASE)
        return (cur->console_status & FD_STATUS_NONBLOCK) != 0;
    return 0;
}

// Report F_GETFL in the POSIX/asm-generic O_* encoding. The internal access
// bits already match O_RDONLY/O_WRONLY/O_RDWR.
static int fd_status_flags(const task_fd_t *f) {
    int fl;
    if (f->src == TFD_PIPE_WRITE) fl = POSIX_O_WRONLY;
    else if (f->src == TFD_PIPE_READ) fl = POSIX_O_RDONLY;
    else if (f->src == TFD_SOCKET || f->src == TFD_TCP ||
             f->src == TFD_IPC) fl = POSIX_O_RDWR;
    else {
        switch (f->flags & (BKFS_O_WRONLY | BKFS_O_RDWR)) {
        case BKFS_O_WRONLY: fl = POSIX_O_WRONLY; break;
        case BKFS_O_RDWR:   fl = POSIX_O_RDWR;   break;
        default:            fl = POSIX_O_RDONLY; break;
        }
    }
    fl |= POSIX_O_LARGEFILE;
    if (f->status_flags & FD_STATUS_APPEND) fl |= POSIX_O_APPEND;
    if (f->status_flags & FD_STATUS_NONBLOCK) fl |= POSIX_O_NONBLOCK;
    return fl;
}

static void termios_default(posix_termios_t *t) {
    for (size_t i = 0; i < sizeof(*t); i++) ((uint8_t *)t)[i] = 0;
    // Linux console defaults. Brainix has no line discipline, so these are
    // reported for isatty()/tcgetattr() and accepted by tcsetattr() but do not
    // change how bytes are delivered.
    t->c_iflag = 0x500;          // ICRNL | IXON
    t->c_oflag = 0x5;            // OPOST | ONLCR
    t->c_cflag = 0x4bf;          // B38400 | CS8 | CREAD | HUPCL
    t->c_lflag = 0x8a3b;         // ISIG|ICANON|ECHO*|IEXTEN
    t->c_cc[0] = 3;              // VINTR  ^C
    t->c_cc[1] = 0x1c;           // VQUIT  ^backslash
    t->c_cc[2] = 0x7f;           // VERASE DEL
    t->c_cc[3] = 0x15;           // VKILL  ^U
    t->c_cc[4] = 4;              // VEOF   ^D
    t->c_cc[5] = 0;              // VTIME
    t->c_cc[6] = 1;              // VMIN
    t->c_cc[8] = 0x11;           // VSTART ^Q
    t->c_cc[9] = 0x13;           // VSTOP  ^S
    t->c_cc[10] = 0x1a;          // VSUSP  ^Z
}

static uint64_t sys_fcntl(int fd, int cmd, uint64_t arg) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    task_fd_t *f = fd_used(fd);

    if (cmd == POSIX_F_DUPFD || cmd == POSIX_F_DUPFD_CLOEXEC) {
        if (!f) return syscall_errno(POSIX_EBADF);
        int low = (int)arg;
        if (low < 0 || low >= TASK_MAX_FDS) return syscall_errno(POSIX_EINVAL);
        if (low < FD_BASE) low = FD_BASE;
        int nfd = -1;
        for (int i = low; i < TASK_MAX_FDS; i++) {
            if (!cur->fdtab->fds[i].used) { nfd = i; break; }
        }
        if (nfd < 0) return syscall_errno(POSIX_EMFILE);
        task_fd_t copy = *f;
        if (!task_fd_retain(&copy)) return syscall_errno(POSIX_EMFILE);
        task_fd_release(&cur->fdtab->fds[nfd], cur->cspace);
        cur->fdtab->fds[nfd] = copy;
        // Same reasoning as dup2: the copy aliases the source token, so drop it
        // and mint an independent one for the new descriptor.
        cur->fdtab->fds[nfd].cap_idx = -1;
        cur->fdtab->fds[nfd].cap_gen = 0;
        task_fd_mint_token(cur, nfd);
        if (cmd == POSIX_F_DUPFD_CLOEXEC)
            cur->fdtab->fds[nfd].fd_flags |= FD_FLAG_CLOEXEC;
        else
            cur->fdtab->fds[nfd].fd_flags &= (uint8_t)~FD_FLAG_CLOEXEC;
        return (uint64_t)nfd;
    }

    if (!f) {
        if (fd < 0 || fd >= FD_BASE) return syscall_errno(POSIX_EBADF);
        switch (cmd) {
        case POSIX_F_GETFD:
            return 0;
        case POSIX_F_SETFD:
            return 0;
        case POSIX_F_GETFL:
            return POSIX_O_RDWR | POSIX_O_LARGEFILE |
                   ((cur->console_status & FD_STATUS_NONBLOCK)
                        ? POSIX_O_NONBLOCK : 0);
        case POSIX_F_SETFL: {
            uint8_t st = 0;
            if (arg & POSIX_O_APPEND) st |= FD_STATUS_APPEND;
            if (arg & POSIX_O_NONBLOCK) st |= FD_STATUS_NONBLOCK;
            cur->console_status = st;
            return 0;
        }
        default:
            return syscall_errno(POSIX_EINVAL);
        }
    }

    switch (cmd) {
    case POSIX_F_GETFD:
        return (f->fd_flags & FD_FLAG_CLOEXEC) ? POSIX_FD_CLOEXEC : 0;
    case POSIX_F_SETFD:
        if (arg & POSIX_FD_CLOEXEC) f->fd_flags |= FD_FLAG_CLOEXEC;
        else f->fd_flags &= (uint8_t)~FD_FLAG_CLOEXEC;
        return 0;
    case POSIX_F_GETFL:
        return (uint64_t)fd_status_flags(f);
    case POSIX_F_SETFL: {
        uint8_t st = 0;
        if (arg & POSIX_O_APPEND) st |= FD_STATUS_APPEND;
        if (arg & POSIX_O_NONBLOCK) st |= FD_STATUS_NONBLOCK;
        f->status_flags = st;
        return 0;
    }
    case POSIX_F_GETLK:
    case POSIX_F_SETLK:
    case POSIX_F_SETLKW:
    case POSIX_F_GETOWN:
    case POSIX_F_SETOWN:
        // No file locking and no SIGIO/owner tracking yet.
        return syscall_errno(POSIX_ENOSYS);
    default:
        return syscall_errno(POSIX_EINVAL);
    }
}

static uint64_t sys_ioctl(int fd, uint64_t request, uint64_t arg) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (!fd_is_tty(fd)) return syscall_errno(POSIX_ENOTTY);

    switch (request) {
    case POSIX_TCGETS: {
        if (!arg) return syscall_errno(POSIX_EFAULT);
        posix_termios_t t;
        termios_default(&t);
        if (copy_to_user((void *)(uintptr_t)arg, &t, sizeof(t)) < 0)
            return syscall_errno(POSIX_EFAULT);
        return 0;
    }
    case POSIX_TCSETS:
    case POSIX_TCSETSW:
    case POSIX_TCSETSF: {
        if (!arg) return syscall_errno(POSIX_EFAULT);
        posix_termios_t t;
        if (copy_from_user(&t, (const void *)(uintptr_t)arg, sizeof(t)) < 0)
            return syscall_errno(POSIX_EFAULT);
        return 0;
    }
    case POSIX_TIOCGWINSZ: {
        if (!arg) return syscall_errno(POSIX_EFAULT);
        posix_winsize_t ws;
        ws.ws_row = cur->console_rows;
        ws.ws_col = cur->console_cols;
        ws.ws_xpixel = 0;
        ws.ws_ypixel = 0;
        if (copy_to_user((void *)(uintptr_t)arg, &ws, sizeof(ws)) < 0)
            return syscall_errno(POSIX_EFAULT);
        return 0;
    }
    case POSIX_TIOCSWINSZ: {
        if (!arg) return syscall_errno(POSIX_EFAULT);
        posix_winsize_t ws;
        if (copy_from_user(&ws, (const void *)(uintptr_t)arg, sizeof(ws)) < 0)
            return syscall_errno(POSIX_EFAULT);
        if (ws.ws_row != 0 && ws.ws_col != 0) {
            cur->console_rows = ws.ws_row;
            cur->console_cols = ws.ws_col;
        }
        return 0;
    }
    case POSIX_FIONBIO: {
        if (!arg) return syscall_errno(POSIX_EFAULT);
        int on;
        if (copy_from_user(&on, (const void *)(uintptr_t)arg, sizeof(on)) < 0)
            return syscall_errno(POSIX_EFAULT);
        if (on) cur->console_status |= FD_STATUS_NONBLOCK;
        else cur->console_status &= (uint8_t)~FD_STATUS_NONBLOCK;
        return 0;
    }
    case POSIX_FIONREAD: {
        if (!arg) return syscall_errno(POSIX_EFAULT);
        int avail = 0;
        if (copy_to_user((void *)(uintptr_t)arg, &avail, sizeof(avail)) < 0)
            return syscall_errno(POSIX_EFAULT);
        return 0;
    }
    case POSIX_TCFLSH:
        return 0;
    default:
        return syscall_errno(POSIX_ENOTTY);
    }
}

static uint64_t sys_vfs_fd(int fd, int mark) {    task_t *current = sched_current();
    task_fd_t *descriptor = fd_used(fd);
    if (!descriptor || descriptor->src != TFD_IPC) return (uint64_t)-1;

    if ((mark & VFS_FD_REGISTER) != 0) {
        uint8_t rights = (uint8_t)(mark & IPC_FILE_RIGHT_ALL);
        if (!current || !current->vfs_backend ||
            descriptor->ipc_rights !=
                (IPC_RIGHT_SEND | IPC_RIGHT_RECEIVE) ||
            (mark & ~(VFS_FD_REGISTER | IPC_FILE_RIGHT_ALL)) != 0 ||
            ipc_register_vfs_proxy(descriptor->ipc_idx,
                                   descriptor->ipc_endpoint, rights) < 0) {
            return (uint64_t)-1;
        }
        return rights;
    }

    if (mark == 0) {
        return descriptor->vfs_proxy ? descriptor->file_rights
                                     : (uint64_t)-1;
    }

    if (mark < 0 || (mark & ~IPC_FILE_RIGHT_ALL) != 0 || mark == 0) {
        return (uint64_t)-1;
    }
    int registered_rights = ipc_vfs_proxy_rights(
        descriptor->ipc_idx, descriptor->ipc_endpoint);
    if (registered_rights < 0 || (mark & ~registered_rights) != 0)
        return (uint64_t)-1;
    if (descriptor->vfs_proxy) {
        if (((uint8_t)mark & ~descriptor->file_rights) != 0)
            return (uint64_t)-1;
    }
    descriptor->vfs_proxy = 1;
    descriptor->file_rights = (uint8_t)mark;
    // Stage 5: mint a VFS_NODE capability token for the proxy descriptor, so a
    // service teardown (which revokes the CSpace) invalidates the VFS fd.
    if (current) task_fd_mint_token(current, fd);
    return (uint64_t)mark;
}

static uint32_t vfs_proxy_u32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] |
           ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) |
           ((uint32_t)bytes[3] << 24);
}

static int vfs_proxy_request_allowed(task_t *task, int fd,
                                    const task_fd_t *descriptor,
                                    const uint8_t *message, uint64_t len) {
    if (!descriptor->vfs_proxy) return 1;
    if (len < VFS_IO_HEADER_SIZE) return 0;

    uint32_t magic = vfs_proxy_u32(message);
    uint32_t operation = vfs_proxy_u32(message + 4);
    uint32_t length = vfs_proxy_u32(message + 8);
    if (magic != VFS_IO_MAGIC || length > VFS_IO_DATA_MAX) return 0;

    if (operation == VFS_OP_READ) {
        return (descriptor->file_rights & FD_RIGHT_READ) != 0 &&
               len == VFS_IO_HEADER_SIZE &&
               task_fd_cap_ok(task, fd, CAP_RIGHT_READ);
    }
    if (operation == VFS_OP_WRITE) {
        return (descriptor->file_rights & FD_RIGHT_WRITE) != 0 &&
               len == VFS_IO_HEADER_SIZE + length &&
               task_fd_cap_ok(task, fd, CAP_RIGHT_WRITE);
    }
    if (operation == VFS_OP_SEEK) {
        int has_right =
            ((descriptor->file_rights & FD_RIGHT_READ) &&
             task_fd_cap_ok(task, fd, CAP_RIGHT_READ)) ||
            ((descriptor->file_rights & FD_RIGHT_WRITE) &&
             task_fd_cap_ok(task, fd, CAP_RIGHT_WRITE));
        return has_right &&
               length == sizeof(vfs_seek_request_data_t) &&
               len == VFS_IO_HEADER_SIZE + sizeof(vfs_seek_request_data_t);
    }
    if (operation == VFS_OP_FTRUNCATE) {
        return (descriptor->file_rights & FD_RIGHT_WRITE) != 0 &&
               length == sizeof(vfs_truncate_request_data_t) &&
               len == VFS_IO_HEADER_SIZE + sizeof(vfs_truncate_request_data_t) &&
               task_fd_cap_ok(task, fd, CAP_RIGHT_WRITE);
    }
    if (operation == VFS_OP_FSYNC) {
        int has_right =
            ((descriptor->file_rights & FD_RIGHT_READ) &&
             task_fd_cap_ok(task, fd, CAP_RIGHT_READ)) ||
            ((descriptor->file_rights & FD_RIGHT_WRITE) &&
             task_fd_cap_ok(task, fd, CAP_RIGHT_WRITE));
        return has_right && length == 0 && len == VFS_IO_HEADER_SIZE;
    }
    if (operation == VFS_OP_FSTAT) {
        int has_right =
            ((descriptor->file_rights & FD_RIGHT_READ) &&
             task_fd_cap_ok(task, fd, CAP_RIGHT_READ)) ||
            ((descriptor->file_rights & FD_RIGHT_WRITE) &&
             task_fd_cap_ok(task, fd, CAP_RIGHT_WRITE));
        return has_right && length == 0 && len == VFS_IO_HEADER_SIZE;
    }
    return 0;
}


// ------------------------------------------------------------------
// pipe
// ------------------------------------------------------------------
static uint64_t sys_pipe(const int *user_fds) {
    int idx = pipe_alloc();
    if (idx < 0) return (uint64_t)-1;

    // Занимаем rfd сразу, иначе fd_alloc_slot вернёт тот же слот.
    int rfd = fd_alloc_slot();
    if (rfd < 0) {
        pipe_abort(idx);
        return (uint64_t)-1;
    }

    task_fd_t *fr = fd_slot(rfd);
    fr->used       = 1;
    fr->src        = TFD_PIPE_READ;
    fr->flags      = 0;
    fr->offset     = 0;
    fr->file       = 0;
    fr->bkfs_inode = -1;
    fr->pipe_idx   = idx;
    pipe_ref_read(idx);

    int wfd = fd_alloc_slot();
    if (wfd < 0) {
        pipe_close_read(idx);
        fd_clear_slot(fr);
        return (uint64_t)-1;
    }

    task_fd_t *fw = fd_slot(wfd);
    fw->used       = 1;
    fw->src        = TFD_PIPE_WRITE;
    fw->flags      = 0;
    fw->offset     = 0;
    fw->file       = 0;
    fw->bkfs_inode = -1;
    fw->pipe_idx   = idx;
    pipe_ref_write(idx);

    int kfds[2] = { rfd, wfd };
    if (copy_to_user((void *)user_fds, kfds, sizeof(kfds)) < 0) {
        pipe_close_read(idx);
        pipe_close_write(idx);
        fd_clear_slot(fr);
        fd_clear_slot(fw);
        return (uint64_t)-1;
    }
    return 0;
}

static uint64_t sys_ipc_pair(int *user_fds, uint64_t first_rights,
                             uint64_t second_rights) {
    if (!user_fds || first_rights == 0 || second_rights == 0 ||
        (first_rights & ~IPC_RIGHT_ALL) != 0 ||
        (second_rights & ~IPC_RIGHT_ALL) != 0) {
        return (uint64_t)-1;
    }
    int idx = ipc_alloc();
    if (idx < 0) return (uint64_t)-1;

    int first_fd = fd_alloc_slot();
    if (first_fd < 0) {
        ipc_abort(idx);
        return (uint64_t)-1;
    }
    task_fd_t *first = fd_slot(first_fd);
    first->used = 1;
    first->src = TFD_IPC;
    first->flags = 0;
    first->ipc_idx = idx;
    first->ipc_endpoint = 0;
    first->ipc_rights = (uint8_t)first_rights;
    first->file_rights = 0;
    first->vfs_proxy = 0;
    first->cap_idx = -1;
    first->cap_gen = 0;

    int second_fd = fd_alloc_slot();
    if (second_fd < 0) {
        fd_clear_slot(first);
        ipc_abort(idx);
        return (uint64_t)-1;
    }
    task_fd_t *second = fd_slot(second_fd);
    second->used = 1;
    second->src = TFD_IPC;
    second->flags = 0;
    second->ipc_idx = idx;
    second->ipc_endpoint = 1;
    second->ipc_rights = (uint8_t)second_rights;
    second->file_rights = 0;
    second->vfs_proxy = 0;
    second->cap_idx = -1;
    second->cap_gen = 0;

    ipc_ref(idx, 0);
    ipc_ref(idx, 1);
    // Stage 5: bind both endpoints to CSpace capability tokens.
    task_t *cur = sched_current();
    if (cur) {
        task_fd_mint_token(cur, first_fd);
        task_fd_mint_token(cur, second_fd);
    }
    int user_pair[2] = {first_fd, second_fd};
    if (copy_to_user(user_fds, user_pair, sizeof(user_pair)) < 0) {
        cspace_t *cs = cur ? cur->cspace : 0;
        task_fd_release(first, cs);
        task_fd_release(second, cs);
        return (uint64_t)-1;
    }
    return 0;
}

static uint64_t sys_ipc_send(int fd, const void *user_message, uint64_t len) {
    task_fd_t *descriptor = fd_used(fd);
    task_t *cur = sched_current();
    if (!descriptor || descriptor->src != TFD_IPC ||
        !(descriptor->ipc_rights & IPC_RIGHT_SEND) || !user_message ||
        len == 0 || len > IPC_MESSAGE_MAX ||
        !task_fd_cap_ok(cur, fd, CAP_RIGHT_WRITE)) {
        return (uint64_t)-1;
    }

    uint8_t message[IPC_MESSAGE_MAX];
    if (copy_from_user(message, user_message, len) < 0)
        return (uint64_t)-1;
    if (!vfs_proxy_request_allowed(cur, fd, descriptor, message, len))
        return (uint64_t)-1;
    int result = ipc_send(descriptor->ipc_idx, descriptor->ipc_endpoint,
                          message, (uint32_t)len);
    if (result > 0) sched_wake_blocked();
    return result < 0 ? (uint64_t)(int64_t)result : (uint64_t)result;
}

static uint64_t sys_ipc_send_endpoint(int fd, const void *user_message,
                                      uint64_t len, int transfer_fd,
                                      uint64_t transfer_rights) {
    task_fd_t *descriptor = fd_used(fd);
    task_fd_t *transfer = fd_used(transfer_fd);
    task_t *cur = sched_current();
    if (!descriptor || descriptor->src != TFD_IPC ||
        descriptor->vfs_proxy || !transfer ||
        transfer->src != TFD_IPC ||
        !(descriptor->ipc_rights & IPC_RIGHT_SEND) ||
        !(descriptor->ipc_rights & IPC_RIGHT_DELEGATE) ||
        !(transfer->ipc_rights & IPC_RIGHT_DELEGATE) || !user_message ||
        transfer_rights == 0 || (transfer_rights & ~IPC_RIGHT_ALL) != 0 ||
        (transfer_rights & ~transfer->ipc_rights) != 0 || len == 0 ||
        len > IPC_MESSAGE_MAX ||
        !task_fd_cap_ok(cur, fd, CAP_RIGHT_WRITE | CAP_RIGHT_DELEGATE) ||
        !task_fd_cap_ok(cur, transfer_fd, CAP_RIGHT_DELEGATE)) {
        return (uint64_t)-1;
    }

    uint8_t message[IPC_MESSAGE_MAX];
    if (copy_from_user(message, user_message, len) < 0)
        return (uint64_t)-1;
    int result = ipc_send_endpoint(descriptor->ipc_idx,
                                  descriptor->ipc_endpoint,
                                  message, (uint32_t)len,
                                  transfer->ipc_idx,
                                  transfer->ipc_endpoint,
                                  (uint8_t)transfer_rights);
    if (result > 0) sched_wake_blocked();
    return result < 0 ? (uint64_t)(int64_t)result : (uint64_t)result;
}

static uint64_t sys_ipc_recv(int fd, void *user_message, uint64_t capacity) {
    task_fd_t *descriptor = fd_used(fd);
    task_t *cur = sched_current();
    if (!descriptor || descriptor->src != TFD_IPC ||
        !user_message ||
        !(descriptor->ipc_rights & IPC_RIGHT_RECEIVE) ||
        capacity == 0 || capacity > IPC_MESSAGE_MAX ||
        !task_fd_cap_ok(cur, fd, CAP_RIGHT_READ)) {
        return (uint64_t)-1;
    }

    uint8_t message[IPC_MESSAGE_MAX];
    ipc_message_info_t peeked;
    int result = ipc_peek_message(descriptor->ipc_idx,
                                  descriptor->ipc_endpoint, message,
                                  (uint32_t)capacity, &peeked);
    if (result <= 0) return (uint64_t)(int64_t)result;
    if (peeked.transfer_type != IPC_TRANSFER_NONE) return (uint64_t)-1;
    if (copy_to_user(user_message, message, (uint32_t)result) < 0)
        return (uint64_t)-1;
    ipc_message_info_t consumed;
    if (!ipc_consume_message(descriptor->ipc_idx, descriptor->ipc_endpoint,
                             peeked.sequence, &consumed))
        return (uint64_t)-1;
    sched_wake_blocked();
    return (uint64_t)result;
}

static uint64_t sys_ipc_recv_endpoint(int fd, void *user_message,
                                      uint64_t capacity, int *user_received_fd,
                                      uint32_t *user_received_rights) {
    task_fd_t *descriptor = fd_used(fd);
    task_t *current = sched_current();
    if (!descriptor || descriptor->src != TFD_IPC ||
        descriptor->vfs_proxy || !user_message ||
        !(descriptor->ipc_rights & IPC_RIGHT_RECEIVE) ||
        !user_received_fd || !user_received_rights ||
        capacity == 0 || capacity > IPC_MESSAGE_MAX ||
        !current || !task_fd_cap_ok(current, fd, CAP_RIGHT_READ)) {
        return (uint64_t)-1;
    }

    uint8_t message[IPC_MESSAGE_MAX];
    int transfer_idx = -1;
    uint8_t transfer_endpoint = 0;
    uint8_t transfer_rights = 0;
    uint32_t user_rights = 0;
    ipc_message_info_t peeked;
    int result = ipc_peek_message(descriptor->ipc_idx,
                                  descriptor->ipc_endpoint, message,
                                  (uint32_t)capacity, &peeked);
    if (result <= 0) return (uint64_t)(int64_t)result;
    if (peeked.transfer_type != IPC_TRANSFER_NONE &&
        peeked.transfer_type != IPC_TRANSFER_ENDPOINT) return (uint64_t)-1;
    if (peeked.transfer_type == IPC_TRANSFER_ENDPOINT) {
        transfer_idx = peeked.transfer_idx;
        transfer_endpoint = peeked.transfer_endpoint;
        transfer_rights = peeked.transfer_rights;
    }
    user_rights = transfer_rights;

    int new_fd = -1;
    if (transfer_idx >= 0) {
        for (int candidate = FD_BASE; candidate < TASK_MAX_FDS; candidate++) {
            if (!current->fdtab->fds[candidate].used) {
                new_fd = candidate;
                break;
            }
        }
        if (new_fd < 0) return (uint64_t)-1;
    }

    if (copy_to_user(user_message, message, (uint32_t)result) < 0 ||
        copy_to_user(user_received_fd, &new_fd, sizeof(new_fd)) < 0 ||
        copy_to_user(user_received_rights, &user_rights,
                     sizeof(user_rights)) < 0) {
        return (uint64_t)-1;
    }

    ipc_message_info_t consumed;
    if (!ipc_consume_message(descriptor->ipc_idx, descriptor->ipc_endpoint,
                             peeked.sequence, &consumed)) {
        return (uint64_t)-1;
    }
    if (consumed.transfer_idx != transfer_idx ||
        (transfer_idx >= 0 &&
         (consumed.transfer_endpoint != transfer_endpoint ||
          consumed.transfer_rights != transfer_rights))) {
        if (consumed.transfer_idx >= 0)
            ipc_close(consumed.transfer_idx, consumed.transfer_endpoint);
        return (uint64_t)-1;
    }
    if (transfer_idx >= 0 &&
        task_adopt_ipc_endpoint_at(current, new_fd, transfer_idx,
                                   transfer_endpoint,
                                   transfer_rights) < 0) {
        ipc_close(transfer_idx, transfer_endpoint);
        return (uint64_t)-1;
    }
    sched_wake_blocked();
    return (uint64_t)result;
}

static uint64_t sys_ipc_send_file(int fd, const void *user_message,
                                  uint64_t len, int transfer_fd,
                                  uint64_t transfer_rights) {
    task_fd_t *descriptor = fd_used(fd);
    task_fd_t *transfer = fd_used(transfer_fd);
    task_t *cur = sched_current();
    if (!descriptor || descriptor->src != TFD_IPC ||
        descriptor->vfs_proxy ||
        !(descriptor->ipc_rights & IPC_RIGHT_SEND) ||
        !(descriptor->ipc_rights & IPC_RIGHT_DELEGATE) ||
        !transfer ||
        (transfer->src != TFD_INITRD && transfer->src != TFD_BKFS) ||
        !(transfer->file_rights & FD_RIGHT_DELEGATE) || !user_message ||
        transfer_rights == 0 ||
        (transfer_rights & ~IPC_FILE_RIGHT_ALL) != 0 ||
        (transfer_rights & ~transfer->file_rights) != 0 ||
        (transfer->src == TFD_INITRD &&
         (transfer_rights & FD_RIGHT_WRITE) != 0) ||
        len == 0 || len > IPC_MESSAGE_MAX ||
        !task_fd_cap_ok(cur, fd, CAP_RIGHT_WRITE | CAP_RIGHT_DELEGATE) ||
        !task_fd_cap_ok(cur, transfer_fd, CAP_RIGHT_DELEGATE)) {
        return (uint64_t)-1;
    }

    uint8_t message[IPC_MESSAGE_MAX];
    if (copy_from_user(message, user_message, len) < 0)
        return (uint64_t)-1;
    int result;
    if (transfer->src == TFD_INITRD) {
        result = ipc_send_initrd(descriptor->ipc_idx,
                                 descriptor->ipc_endpoint, message,
                                 (uint32_t)len,
                                 (uintptr_t)transfer->file,
                                 transfer->offset,
                                 (uint8_t)transfer_rights);
    } else {
        result = ipc_send_bkfs(descriptor->ipc_idx,
                               descriptor->ipc_endpoint, message,
                               (uint32_t)len, transfer->bkfs_inode,
                               transfer->offset,
                               (uint8_t)transfer_rights);
    }
    if (result > 0) sched_wake_blocked();
    return result < 0 ? (uint64_t)(int64_t)result : (uint64_t)result;
}

static uint64_t sys_ipc_recv_file(int fd, void *user_message,
                                  uint64_t capacity, int *user_received_fd,
                                  uint32_t *user_received_rights) {
    task_fd_t *descriptor = fd_used(fd);
    task_t *current = sched_current();
    if (!descriptor || descriptor->src != TFD_IPC ||
        descriptor->vfs_proxy ||
        !(descriptor->ipc_rights & IPC_RIGHT_RECEIVE) || !user_message ||
        !user_received_fd || !user_received_rights || !current ||
        capacity == 0 || capacity > IPC_MESSAGE_MAX ||
        !task_fd_cap_ok(current, fd, CAP_RIGHT_READ)) {
        return (uint64_t)-1;
    }

    uint8_t message[IPC_MESSAGE_MAX];
    uintptr_t transfer_file = 0;
    int transfer_inode = -1;
    uint32_t transfer_offset = 0;
    uint8_t transfer_rights = 0;
    ipc_message_info_t peeked;
    int result = ipc_peek_message(descriptor->ipc_idx,
                                  descriptor->ipc_endpoint, message,
                                  (uint32_t)capacity, &peeked);
    if (result <= 0) return (uint64_t)(int64_t)result;
    if (peeked.transfer_type != IPC_TRANSFER_NONE &&
        peeked.transfer_type != IPC_TRANSFER_INITRD &&
        peeked.transfer_type != IPC_TRANSFER_BKFS) return (uint64_t)-1;
    if (peeked.transfer_type == IPC_TRANSFER_INITRD)
        transfer_file = peeked.transfer_file;
    else if (peeked.transfer_type == IPC_TRANSFER_BKFS)
        transfer_inode = peeked.transfer_inode;
    transfer_offset = peeked.transfer_offset;
    transfer_rights = peeked.transfer_rights;

    const initrd_file_t *file = (const initrd_file_t *)transfer_file;
    if (file && (transfer_offset > file->size ||
                 transfer_rights == 0 ||
                 (transfer_rights & ~IPC_FILE_RIGHT_ALL) != 0 ||
                 (transfer_rights & FD_RIGHT_WRITE) != 0)) {
        return (uint64_t)-1;
    }
    if (transfer_inode >= 0 &&
        (transfer_rights == 0 ||
         (transfer_rights & ~IPC_FILE_RIGHT_ALL) != 0 ||
         bkfs_get_metadata(transfer_inode, 0, 0, 0) != BKFS_OK)) {
        return (uint64_t)-1;
    }

    int new_fd = -1;
    if (file || transfer_inode >= 0) {
        for (int candidate = FD_BASE; candidate < TASK_MAX_FDS; candidate++) {
            if (!current->fdtab->fds[candidate].used) {
                new_fd = candidate;
                break;
            }
        }
        if (new_fd < 0) return (uint64_t)-1;
    }

    uint32_t user_rights = transfer_rights;
    if (copy_to_user(user_message, message, (uint32_t)result) < 0 ||
        copy_to_user(user_received_fd, &new_fd, sizeof(new_fd)) < 0 ||
        copy_to_user(user_received_rights, &user_rights,
                     sizeof(user_rights)) < 0) {
        return (uint64_t)-1;
    }

    ipc_message_info_t consumed;
    if (!ipc_consume_message(descriptor->ipc_idx, descriptor->ipc_endpoint,
                             peeked.sequence, &consumed)) {
        return (uint64_t)-1;
    }
    if (consumed.transfer_type != peeked.transfer_type ||
        consumed.transfer_file != peeked.transfer_file ||
        consumed.transfer_inode != peeked.transfer_inode ||
        consumed.transfer_offset != peeked.transfer_offset ||
        consumed.transfer_rights != peeked.transfer_rights) {
        if (consumed.transfer_type == IPC_TRANSFER_BKFS)
            bkfs_inode_release(consumed.transfer_inode);
        else if (consumed.transfer_type == IPC_TRANSFER_ENDPOINT ||
                 consumed.transfer_type == IPC_TRANSFER_VFS)
            ipc_close(consumed.transfer_idx, consumed.transfer_endpoint);
        return (uint64_t)-1;
    }

    if (file || transfer_inode >= 0) {
        task_fd_t *received = &current->fdtab->fds[new_fd];
        received->used = 1;
        received->src = file ? TFD_INITRD : TFD_BKFS;
        received->flags = BKFS_O_RDONLY;
        received->offset = transfer_offset;
        received->file = file;
        received->bkfs_inode = transfer_inode;
        received->pipe_idx = -1;
        received->sock_idx = -1;
        received->tcp_idx = -1;
        received->ipc_idx = -1;
        received->ipc_endpoint = 0;
        received->ipc_rights = 0;
        received->file_rights = transfer_rights;
        received->vfs_proxy = 0;
        received->cap_idx = -1;
        received->cap_gen = 0;
        // Stage 5: bind the received VFS fd to a CSpace capability token.
        task_fd_mint_token(current, new_fd);
    }
    sched_wake_blocked();
    return (uint64_t)result;
}

static uint64_t sys_ipc_send_vfs(int fd, const void *user_message,
                                 uint64_t len, int transfer_fd,
                                 uint64_t transfer_rights) {
    task_fd_t *descriptor = fd_used(fd);
    task_fd_t *transfer = fd_used(transfer_fd);
    task_t *cur = sched_current();
    if (!descriptor || descriptor->src != TFD_IPC ||
        descriptor->vfs_proxy ||
        !(descriptor->ipc_rights & IPC_RIGHT_SEND) ||
        !(descriptor->ipc_rights & IPC_RIGHT_DELEGATE) ||
        !transfer || transfer->src != TFD_IPC || !transfer->vfs_proxy ||
        !(transfer->file_rights & FD_RIGHT_DELEGATE) ||
        !user_message || len == 0 || len > IPC_MESSAGE_MAX ||
        transfer_rights == 0 ||
        (transfer_rights & ~VFS_PROXY_RIGHTS) != 0 ||
        (transfer_rights & ~transfer->file_rights) != 0 ||
        !task_fd_cap_ok(cur, fd, CAP_RIGHT_WRITE | CAP_RIGHT_DELEGATE) ||
        !task_fd_cap_ok(cur, transfer_fd, CAP_RIGHT_DELEGATE)) {
        return (uint64_t)-1;
    }

    int registered_rights = ipc_vfs_proxy_rights(
        transfer->ipc_idx, transfer->ipc_endpoint);
    if (registered_rights < 0 ||
        (transfer_rights & ~(uint64_t)registered_rights) != 0) {
        return (uint64_t)-1;
    }

    uint8_t message[IPC_MESSAGE_MAX];
    if (copy_from_user(message, user_message, len) < 0)
        return (uint64_t)-1;
    int result = ipc_send_vfs(descriptor->ipc_idx,
                              descriptor->ipc_endpoint, message,
                              (uint32_t)len, transfer->ipc_idx,
                              transfer->ipc_endpoint,
                              (uint8_t)transfer_rights);
    if (result > 0) sched_wake_blocked();
    return result < 0 ? (uint64_t)(int64_t)result : (uint64_t)result;
}

static uint64_t sys_ipc_recv_vfs(int fd, void *user_message,
                                 uint64_t capacity, int *user_received_fd,
                                 uint32_t *user_received_rights) {
    task_fd_t *descriptor = fd_used(fd);
    task_t *current = sched_current();
    if (!descriptor || descriptor->src != TFD_IPC ||
        descriptor->vfs_proxy ||
        !(descriptor->ipc_rights & IPC_RIGHT_RECEIVE) ||
        !user_message || !user_received_fd || !user_received_rights ||
        !current || capacity == 0 || capacity > IPC_MESSAGE_MAX) {
        return (uint64_t)-1;
    }

    uint8_t message[IPC_MESSAGE_MAX];
    int transfer_idx = -1;
    uint8_t transfer_endpoint = 0;
    uint8_t transfer_rights = 0;
    ipc_message_info_t peeked;
    int result = ipc_peek_message(descriptor->ipc_idx,
                                  descriptor->ipc_endpoint, message,
                                  (uint32_t)capacity, &peeked);
    if (result <= 0) return (uint64_t)(int64_t)result;
    if (peeked.transfer_type != IPC_TRANSFER_VFS) return (uint64_t)-1;
    transfer_idx = peeked.transfer_idx;
    transfer_endpoint = peeked.transfer_endpoint;
    transfer_rights = peeked.transfer_rights;

    int registered_rights = ipc_vfs_proxy_rights(transfer_idx,
                                                  transfer_endpoint);
    if (registered_rights < 0 || transfer_rights == 0 ||
        (transfer_rights & ~(uint8_t)registered_rights) != 0) {
        return (uint64_t)-1;
    }

    int new_fd = -1;
    for (int candidate = FD_BASE; candidate < TASK_MAX_FDS; candidate++) {
        if (!current->fdtab->fds[candidate].used) {
            new_fd = candidate;
            break;
        }
    }
    if (new_fd < 0) return (uint64_t)-1;

    uint32_t user_rights = transfer_rights;
    if (copy_to_user(user_message, message, (uint32_t)result) < 0 ||
        copy_to_user(user_received_fd, &new_fd, sizeof(new_fd)) < 0 ||
        copy_to_user(user_received_rights, &user_rights,
                     sizeof(user_rights)) < 0) {
        return (uint64_t)-1;
    }

    ipc_message_info_t consumed;
    if (!ipc_consume_message(descriptor->ipc_idx, descriptor->ipc_endpoint,
                             peeked.sequence, &consumed)) {
        return (uint64_t)-1;
    }
    if (consumed.transfer_type != IPC_TRANSFER_VFS ||
        consumed.transfer_idx != transfer_idx ||
        consumed.transfer_endpoint != transfer_endpoint ||
        consumed.transfer_rights != transfer_rights) {
        if (consumed.transfer_idx >= 0)
            ipc_close(consumed.transfer_idx, consumed.transfer_endpoint);
        return (uint64_t)-1;
    }

    if (task_adopt_ipc_endpoint_at(current, new_fd, transfer_idx,
                                   transfer_endpoint,
                                   IPC_RIGHT_SEND | IPC_RIGHT_RECEIVE) < 0) {
        ipc_close(transfer_idx, transfer_endpoint);
        return (uint64_t)-1;
    }
    current->fdtab->fds[new_fd].vfs_proxy = 1;
    current->fdtab->fds[new_fd].file_rights = transfer_rights;
    // The fd was adopted as a plain IPC endpoint (minting an IPC_END token),
    // but it is now a VFS proxy: re-mint the descriptor token as VFS_NODE so
    // task_fd_cap_ok (type VFS_NODE) authorizes the proxy's channel rights.
    // A mint failure leaves cap_idx < 0, which falls back to descriptor rights
    // (backward compat, no CSpace gate), so the fd remains usable.
    task_fd_mint_token(current, new_fd);
    sched_wake_blocked();
    return (uint64_t)result;
}

static uint64_t sys_ipc_map(int fd, uint64_t user_va) {
    task_fd_t *descriptor = fd_used(fd);
    task_t *cur = sched_current();
    if (!descriptor || descriptor->src != TFD_IPC ||
        descriptor->vfs_proxy ||
        !(descriptor->ipc_rights & IPC_RIGHT_MAP) ||
        !cur || !task_ttbr0(cur) ||
        !task_fd_cap_ok(cur, fd, CAP_RIGHT_READ)) {
        return (uint64_t)-1;
    }

    void *page = ipc_shared_page(descriptor->ipc_idx);
    if (!page) return (uint64_t)-1;
    uint16_t refs = phys_get_ref(page);
    if (refs == 0 || refs == UINT16_MAX) return (uint64_t)-1;

    phys_inc_ref(page);
    if (phys_get_ref(page) != (uint16_t)(refs + 1)) {
        phys_free_page(page);
        return (uint64_t)-1;
    }

    if (!mmu_map_user_shared_page(task_ttbr0(cur), user_va,
                                  KVA_TO_PA(page), task_asid(cur))) {
        phys_free_page(page);
        return (uint64_t)-1;
    }
    return 0;
}

// ------------------------------------------------------------------
// dup2
// ------------------------------------------------------------------
static uint64_t sys_dup2(int oldfd, int newfd) {
    if (newfd < 0 || newfd >= TASK_MAX_FDS) return (uint64_t)-1;
    if (oldfd < 0 || oldfd >= TASK_MAX_FDS) return (uint64_t)-1;
    if (oldfd == newfd) return (uint64_t)newfd;

    task_fd_t *fold = fd_used(oldfd);
    if (!fold) return (uint64_t)-1;

    task_fd_t *fnew = fd_slot(newfd);
    task_fd_t copy = *fold;
    if (!task_fd_retain(&copy)) return (uint64_t)-1;
    task_t *cur = sched_current();
    task_fd_release(fnew, cur ? cur->cspace : 0);
    *fnew = copy;
    // POSIX: dup2() never propagates FD_CLOEXEC to the new descriptor.
    fnew->fd_flags &= (uint8_t)~FD_FLAG_CLOEXEC;
    // Stage 5: the dup'd descriptor shares the resource but needs an independent
    // capability token, so closing one fd cannot revoke the token the other uses.
    // Clear the copied token index first (it aliases the source fd's token, and
    // task_fd_mint_token would otherwise revoke it), then mint a fresh one. If
    // minting fails, fall back to the descriptor rights (no CSpace gate).
    fnew->cap_idx = -1;
    fnew->cap_gen = 0;
    if (cur) task_fd_mint_token(cur, newfd);

    return (uint64_t)newfd;
}

// ------------------------------------------------------------------
// brk
// ------------------------------------------------------------------
static uint64_t sys_brk_locked(uint64_t new_end) {
    task_t *cur = sched_current();
    if (!cur || !task_ttbr0(cur)) return 0;

    uint64_t old_end = cur->mm->heap_end;
    if (old_end == 0) old_end = USER_HEAP_BASE;

    if (new_end == 0) return old_end;

    if (new_end < USER_HEAP_BASE) new_end = USER_HEAP_BASE;
    if (new_end > USER_HEAP_MAX)  new_end = USER_HEAP_MAX;

    if (new_end == old_end) return old_end;

    uint64_t old_pages_end = (old_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    uint64_t new_pages_end = (new_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (new_end < old_end) {
        for (uint64_t va = new_pages_end; va < old_pages_end;
             va += PAGE_SIZE) {
            if (!mmu_unmap_user_page(task_ttbr0(cur), va, task_asid(cur)))
                return old_end;
        }
        cur->mm->heap_end = new_end;
        return new_end;
    }

    uint64_t start = old_pages_end;
    uint64_t end = new_pages_end;
    uint64_t va = start;

    for (; va < end; va += PAGE_SIZE) {
        uint8_t *pg = (uint8_t *)phys_alloc_page();
        if (!pg) goto rollback;
        for (int j = 0; j < (int)PAGE_SIZE; j++) pg[j] = 0;
        if (!mmu_map_user_page_prot(task_ttbr0(cur), va, KVA_TO_PA(pg),
                                   VM_READ | VM_WRITE, task_asid(cur))) {
            phys_free_page(pg);
            goto rollback;
        }
    }
    cur->mm->heap_end = new_end;
    return new_end;

rollback:
    for (uint64_t rollback_va = start; rollback_va < va;
         rollback_va += PAGE_SIZE) {
        if (!mmu_unmap_user_page(task_ttbr0(cur), rollback_va, task_asid(cur)))
            break;
    }
    return old_end;
}

static uint64_t sys_brk(uint64_t new_end) {
    task_t *cur = sched_current();
    if (!cur || !task_ttbr0(cur)) return 0;
    spinlock_irq_state_t irq = spinlock_lock_irqsave(&cur->mm->lock);
    uint64_t result = sys_brk_locked(new_end);
    spinlock_unlock_irqrestore(&cur->mm->lock, irq);
    return result;
}

// ------------------------------------------------------------------
// exec
// ------------------------------------------------------------------
// Copy a NULL-terminated user string vector into kernel buffers. The caller
// provides `bufs` with `max` slots of 128 bytes each and `ptrs[max]`.
// Returns 0 or -EFAULT.
static int copy_user_string_vector(const char *const *user_vec,
                                   char *bufs, const char *ptrs[],
                                   int max, int *out_count) {
    int count = 0;
    if (user_vec) {
        uintptr_t vec = (uintptr_t)user_vec;
        int valid = 1;
        int terminated = 0;
        for (; count < max; count++) {
            uint64_t uptr = 0;
            uintptr_t offset = (uintptr_t)count * sizeof(uptr);
            if (vec > UINTPTR_MAX - offset ||
                copy_from_user(&uptr, (const void *)(vec + offset),
                               sizeof(uptr)) < 0) {
                valid = 0;
                break;
            }
            if (uptr == 0) {
                terminated = 1;
                break;
            }
            char *slot = bufs + (uintptr_t)count * 128;
            if (!copy_user_string(slot, (const char *)(uintptr_t)uptr, 128)) {
                valid = 0;
                break;
            }
            ptrs[count] = slot;
        }
        if (valid && !terminated) {
            uintptr_t offset = (uintptr_t)max * sizeof(uint64_t);
            uint64_t terminator = 1;
            if (vec > UINTPTR_MAX - offset ||
                copy_from_user(&terminator, (const void *)(vec + offset),
                               sizeof(terminator)) < 0 ||
                terminator != 0)
                valid = 0;
        }
        if (!valid) return -POSIX_EFAULT;
    }
    *out_count = count;
    return 0;
}

// Replace the calling process image. `envc`/`envp` may be 0/NULL. Returns 0
// on success (the saved frame now enters the new image) or a negative -errno.
// A vfork child detaches from the parent's shared mm instead of rejecting the
// exec the way a multithreaded group does.
static int64_t exec_common(task_t *cur, uint64_t sp, const char *user_path,
                           const char *const *user_argv,
                           const char *const *user_envp)
{
    if (!cur || !cur->cred || !task_ttbr0(cur) || !user_path)
        return -POSIX_EFAULT;

    // exec() replaces the whole address space, so it is only meaningful for a
    // single-threaded group. A multithreaded exec (which Linux implements by
    // killing the other threads) is rejected rather than half-done. A vfork
    // child is a group of one sharing the parent's mm, so it may exec.
    if (!cur->is_vfork && cur->mm &&
        __atomic_load_n(&cur->mm->live, __ATOMIC_ACQUIRE) > 1)
        return -POSIX_EINVAL;

    char kpath[128];
    if (!copy_user_string(kpath, user_path, sizeof(kpath)) || kpath[0] == 0)
        return -POSIX_EFAULT;

    const uint8_t *image_data = 0;
    uint32_t image_size = 0;
    uint8_t *allocated_image = 0;
    const initrd_file_t *file = initrd_find(kpath);
    if (file) {
        int is_elf_name = 0;
        int path_len = 0;
        while (kpath[path_len]) path_len++;
        if (path_len >= 4 &&
            kpath[path_len - 4] == '.' &&
            kpath[path_len - 3] == 'e' &&
            kpath[path_len - 2] == 'l' &&
            kpath[path_len - 1] == 'f') {
            is_elf_name = 1;
        }
        mode_t initrd_mode = is_elf_name ? 0555u : 0444u;
        if (!cred_may_access(cur->cred, initrd_mode, ROOT_UID, ROOT_GID,
                             CRED_X)) {
            return -POSIX_EACCES;
        }
        image_data = file->data;
        image_size = file->size;
    } else {
        int inode = bkfs_open_retain(kpath);
        if (inode < 0) return -POSIX_ENOENT;
        if (!bkfs_access_allowed(cur, inode, CRED_X)) {
            bkfs_inode_release(inode);
            return -POSIX_EACCES;
        }
        int file_size = bkfs_size(inode);
        if (file_size <= 0 || (uint32_t)file_size > BKFS_MAX_FILE_SIZE) {
            bkfs_inode_release(inode);
            return -POSIX_ENOEXEC;
        }
        uint32_t size = (uint32_t)file_size;
        allocated_image = (uint8_t *)kmalloc(size);
        if (!allocated_image) {
            bkfs_inode_release(inode);
            return -POSIX_ENOMEM;
        }
        int loaded = bkfs_read_at(inode, 0, allocated_image, size);
        bkfs_inode_release(inode);
        if (loaded < 0 || (uint32_t)loaded != size) {
            kfree(allocated_image);
            return -POSIX_ENOEXEC;
        }
        image_data = allocated_image;
        image_size = size;
    }

    #define MAX_ARGC 16
    #define VEC_SLOT_SIZE 128
    // The kernel stack is only 8 KB, so the copied vectors live on the heap
    // (argv and envp slots side by side) instead of in this frame.
    char *vec_storage = (char *)kmalloc(2 * MAX_ARGC * VEC_SLOT_SIZE);
    if (!vec_storage) {
        if (allocated_image) kfree(allocated_image);
        return -POSIX_ENOMEM;
    }
    char *argv_bufs = vec_storage;
    char *env_bufs = vec_storage + MAX_ARGC * VEC_SLOT_SIZE;
    const char *argv_ptrs[MAX_ARGC];
    const char *env_ptrs[MAX_ARGC];
    int argc = 0;
    int envc = 0;

    if (copy_user_string_vector(user_argv, argv_bufs, argv_ptrs,
                                MAX_ARGC, &argc) < 0 ||
        copy_user_string_vector(user_envp, env_bufs, env_ptrs,
                                MAX_ARGC, &envc) < 0) {
        kfree(vec_storage);
        if (allocated_image) kfree(allocated_image);
        return -POSIX_EFAULT;
    }

    if (argc == 0) {
        int i = 0;
        while (kpath[i] && i < 127) { argv_bufs[i] = kpath[i]; i++; }
        argv_bufs[i] = 0;
        argv_ptrs[0] = argv_bufs;
        argc = 1;
    }

    task_mm_t *new_mm = (task_mm_t *)kmalloc(sizeof(task_mm_t));
    if (!new_mm) {
        kfree(vec_storage);
        if (allocated_image) kfree(allocated_image);
        return -POSIX_ENOMEM;
    }
    {
        uint8_t *p = (uint8_t *)new_mm;
        for (uint64_t i = 0; i < sizeof(task_mm_t); i++) p[i] = 0;
    }
    new_mm->refs = 1;
    new_mm->live = 1;
    spinlock_init(&new_mm->lock);

    uint64_t new_l0 = mmu_create_user_as();
    if (!new_l0) {
        kfree(new_mm);
        kfree(vec_storage);
        if (allocated_image) kfree(allocated_image);
        return -POSIX_ENOMEM;
    }
    uint16_t new_asid = mmu_alloc_asid();
    if (new_asid == 0) {
        mmu_destroy_user_as(new_l0, 0);
        kfree(new_mm);
        kfree(vec_storage);
        if (allocated_image) kfree(allocated_image);
        return -POSIX_EAGAIN;
    }

    elf_info_t info;
    if (!task_load_elf_into(new_l0, new_asid, image_data, image_size, &info)) {
        mmu_destroy_user_as(new_l0, new_asid);
        mmu_release_asid(new_asid);
        kfree(new_mm);
        kfree(vec_storage);
        if (allocated_image) kfree(allocated_image);
        return -POSIX_ENOEXEC;
    }
    uint64_t new_sp = 0, new_argv = 0;
    int setup_ok = task_setup_user_stack(new_l0, new_asid, argc, argv_ptrs,
                               envc, env_ptrs,
                               image_data, image_size, &info,
                               cur->cred->uid, cur->cred->euid,
                               cur->cred->gid, cur->cred->egid,
                               &new_sp, &new_argv);
    if (!setup_ok) {
        mmu_destroy_user_as(new_l0, new_asid);
        mmu_release_asid(new_asid);
        kfree(new_mm);
        kfree(vec_storage);
        if (allocated_image) kfree(allocated_image);
        return -POSIX_ENOMEM;
    }
    kfree(vec_storage);
    if (allocated_image) kfree(allocated_image);

    new_mm->ttbr0_pa = new_l0;
    new_mm->asid = new_asid;
    new_mm->heap_end = USER_HEAP_BASE;
    new_mm->mmap_base = 0;

    task_mm_t *old_mm = cur->mm;
    uint64_t old_l0 = old_mm ? old_mm->ttbr0_pa : 0;
    uint16_t old_asid = old_mm ? old_mm->asid : 0;
    cur->mm = new_mm;

    // POSIX: descriptors marked FD_CLOEXEC (via open or fcntl) close on exec.
    for (int i = FD_BASE; i < TASK_MAX_FDS; i++) {
        if (cur->fdtab->fds[i].used && (cur->fdtab->fds[i].fd_flags & FD_FLAG_CLOEXEC))
            task_fd_release(&cur->fdtab->fds[i], cur->cspace);
    }
    signal_task_exec(&cur->sig);
    task_clear_service_roles(cur);
    cur->did_exec = 1;

    mmu_switch_ttbr0(new_l0, new_asid);

    uint64_t *frame = (uint64_t *)sp;
    frame[0x000 / 8] = (uint64_t)argc;
    frame[0x008 / 8] = new_argv;
    frame[0x100 / 8] = info.entry;
    frame[0x108 / 8] = SPSR_EL0T_UNMASKED;
    frame[0x110 / 8] = new_sp;

    // A vfork child leaves the parent's address space: drop its live
    // reference and wake the suspended parent. The parent keeps its mm.
    int was_vfork = cur->is_vfork;
    if (was_vfork) {
        cur->is_vfork = 0;
        cur->vfork_parent_id = 0;
        if (old_mm)
            __atomic_sub_fetch(&old_mm->live, 1, __ATOMIC_ACQ_REL);
        sched_vfork_complete(cur);
    }

    if (old_mm && task_mm_put(old_mm)) {
        if (old_l0) {
            mmu_destroy_user_as(old_l0, old_asid);
            mmu_release_asid(old_asid);
        }
        kfree(old_mm);
    }
    return 0;
}

// Legacy SYS_EXEC: historical -1 on failure and the frame on success.
static uint64_t sys_exec(uint64_t sp, const char *user_path,
                         const char *const *user_argv) {
    int64_t r = exec_common(sched_current(), sp, user_path, user_argv, 0);
    return r < 0 ? (uint64_t)-1 : sp;
}

// execve(2): POSIX -errno on failure; on success the saved frame enters the
// new image (returning sp, so the dispatcher must not overwrite x0).
static uint64_t sys_execve(uint64_t sp, const char *user_path,
                           const char *const *user_argv,
                           const char *const *user_envp) {
    int64_t r = exec_common(sched_current(), sp, user_path, user_argv,
                            user_envp);
    if (r < 0) return syscall_errno((int)-r);
    return sp;
}

// ------------------------------------------------------------------
// fork
// ------------------------------------------------------------------
// Copy the caller into a new process (COW address space, cloned descriptors
// and credentials). The child's frame returns 0; the parent gets the new id.
// Returns a negative -errno on failure.
static int64_t fork_process(uint64_t sp) {
    task_t *parent = sched_current();
    if (!parent || !task_ttbr0(parent)) return -POSIX_ESRCH;

    uint64_t child_l0 = mmu_create_user_as();
    if (!child_l0) return -POSIX_ENOMEM;

    uint16_t child_asid = mmu_alloc_asid();
    if (child_asid == 0) {
        mmu_destroy_user_as(child_l0, 0);
        return -POSIX_EAGAIN;
    }

    if (!mmu_clone_user_as_cow(task_ttbr0(parent), task_asid(parent), child_l0,
                               child_asid)) {
        mmu_release_asid(child_asid);
        return -POSIX_ENOMEM;
    }

    task_t *child = task_fork_clone(parent, child_l0, child_asid, sp);
    if (!child) {
        mmu_destroy_user_as(child_l0, child_asid);
        mmu_release_asid(child_asid);
        return -POSIX_ENOMEM;
    }

    sched_add(child);
    return (int64_t)child->id;
}

static uint64_t sys_fork(uint64_t sp) {
    int64_t child = fork_process(sp);
    ((uint64_t *)sp)[0x000 / 8] = child < 0 ? (uint64_t)-1 : (uint64_t)child;
    return sp;
}

// POSIX clone(): the low byte of `flags` is the signal sent to the parent when
// the child exits. Without CLONE_VM this is a plain process fork (COW address
// space, copied descriptors). CLONE_VM|CLONE_THREAD creates a thread that
// shares the address space, fd table, fs state and CSpace with its group.
// CLONE_VM|CLONE_VFORK creates a separate process sharing the address space
// until it execs; the parent is suspended in this syscall until then, which is
// what posix_spawn() and vfork() need.
static uint64_t sys_clone(int flags, void *stack, int *ptid, void *tls,
                          int *ctid, uint64_t sp) {
    uint64_t result;
    int exit_signal = flags & 0xff;
    int clone_flags = flags & ~0xff;

    // Reject flags whose semantics are not implemented (ENOSYS tells a libc
    // to fall back) versus flags that are invalid in combination (EINVAL).
    const int rejected = POSIX_CLONE_PTRACE |
                         POSIX_CLONE_PARENT | POSIX_CLONE_NEWNS |
                         POSIX_CLONE_UNTRACED;
    if (clone_flags & rejected) {
        result = syscall_errno(POSIX_ENOSYS);
    } else if ((clone_flags & ~(POSIX_CLONE_THREAD_FLAGS |
                                POSIX_CLONE_VFORK)) != 0) {
        result = syscall_errno(POSIX_EINVAL);
    } else if (exit_signal != 0 && exit_signal != POSIX_SIGCHLD) {
        result = syscall_errno(POSIX_EINVAL);
    } else if (clone_flags & POSIX_CLONE_VFORK) {
        task_t *cur = sched_current();
        if (!cur || !cur->mm || !task_ttbr0(cur)) {
            result = syscall_errno(POSIX_ESRCH);
        } else if (!(clone_flags & POSIX_CLONE_VM)) {
            // vfork is defined as sharing the address space.
            result = syscall_errno(POSIX_EINVAL);
        } else if (cur->vfork_child_id) {
            // Re-entered after blocking (the dispatcher rewound ELR): the
            // parent only resumes once the child has exec'd or died, and the
            // value it reports is the id captured when the child was created.
            if (sched_vfork_done(cur->vfork_child_id)) {
                result = cur->vfork_result;
                cur->vfork_child_id = 0;
            } else {
                return SYSCALL_NANOSLEEP_PENDING;
            }
        } else if (stack && ((uintptr_t)stack & 0xF) != 0) {
            result = syscall_errno(POSIX_EINVAL);
        } else {
            uint64_t child_tls = (clone_flags & POSIX_CLONE_SETTLS)
                ? (uint64_t)tls : ((const uint64_t *)sp)[0x118 / 8];
            task_t *child = task_clone_vfork(cur, (uint64_t)stack, child_tls,
                                             sp);
            if (!child) {
                result = syscall_errno(POSIX_ENOMEM);
            } else {
                uint32_t tid = (uint32_t)child->id;
                int ok = 1;
                if (clone_flags & POSIX_CLONE_CHILD_SETTID) {
                    child->set_child_tid = (uint64_t)ctid;
                    ok = copy_to_user((void *)ctid, &tid, sizeof(tid)) >= 0;
                }
                if (clone_flags & POSIX_CLONE_CHILD_CLEARTID)
                    child->clear_child_tid = (uint64_t)ctid;
                if (ok && (clone_flags & POSIX_CLONE_PARENT_SETTID))
                    ok = copy_to_user((void *)ptid, &tid, sizeof(tid)) >= 0;
                if (!ok) {
                    __atomic_sub_fetch(&child->mm->live, 1,
                                       __ATOMIC_ACQ_REL);
                    task_destroy(child);
                    result = syscall_errno(POSIX_EFAULT);
                } else {
                    cur->vfork_child_id = child->id;
                    cur->vfork_result = child->id;
                    sched_add(child);
                    // The parent is suspended inside clone() until the child
                    // execs or dies. Blocking is done by the dispatcher's
                    // retry path, which rewinds ELR so clone() runs again and
                    // reports the id once sched_vfork_done() turns true.
                    return SYSCALL_NANOSLEEP_PENDING;
                }
            }
        }
    } else if (clone_flags & POSIX_CLONE_VM) {
        task_t *cur = sched_current();
        if (!(clone_flags & POSIX_CLONE_THREAD)) {
            // A shared mm without a thread group has no leader to report to
            // the parent; refuse instead of leaking an unowned address space.
            result = syscall_errno(POSIX_EINVAL);
        } else if (!(clone_flags & POSIX_CLONE_SIGHAND)) {
            // Linux requires CLONE_SIGHAND alongside CLONE_THREAD.
            result = syscall_errno(POSIX_EINVAL);
        } else if (!cur || !cur->mm || !task_ttbr0(cur)) {
            result = syscall_errno(POSIX_ESRCH);
        } else if (!stack || ((uintptr_t)stack & 0xF) != 0) {
            result = syscall_errno(POSIX_EINVAL);
        } else {
            // The caller-provided pointers must be in the shared address
            // space before anything is created.
            if (((clone_flags & POSIX_CLONE_PARENT_SETTID) && !ptid) ||
                ((clone_flags & POSIX_CLONE_CHILD_SETTID) && !ctid)) {
                result = syscall_errno(POSIX_EFAULT);
            } else {
                // Without CLONE_SETTLS the child keeps the parent's TPIDR_EL0;
                // with it, the caller-supplied pointer becomes the new TLS.
                uint64_t child_tls = (clone_flags & POSIX_CLONE_SETTLS)
                    ? (uint64_t)tls : ((const uint64_t *)sp)[0x118 / 8];
                task_t *child = task_clone_thread(cur, (uint64_t)stack,
                                                  child_tls, sp);
                if (!child) {
                    result = syscall_errno(POSIX_ENOMEM);
                } else {
                    uint32_t tid = (uint32_t)child->id;
                    int ok = 1;
                    if (clone_flags & POSIX_CLONE_CHILD_SETTID) {
                        child->set_child_tid = (uint64_t)ctid;
                        ok = copy_to_user((void *)ctid, &tid, sizeof(tid)) >= 0;
                    }
                    if (clone_flags & POSIX_CLONE_CHILD_CLEARTID)
                        child->clear_child_tid = (uint64_t)ctid;
                    if (ok && (clone_flags & POSIX_CLONE_PARENT_SETTID))
                        ok = copy_to_user((void *)ptid, &tid, sizeof(tid)) >= 0;
                    if (!ok) {
                        // Nothing is scheduled yet: undo the child cleanly.
                        // It never ran, so its live reference is dropped here
                        // (the exit paths drop it for a task that did run).
                        __atomic_sub_fetch(&child->mm->live, 1,
                                           __ATOMIC_ACQ_REL);
                        task_destroy(child);
                        result = syscall_errno(POSIX_EFAULT);
                    } else {
                        sched_add(child);
                        result = child->id;
                    }
                }
            }
        }
    } else {
        // ptid/tls/ctid only carry meaning together with CLONE_*SETTID/
        // CLONE_SETTLS, all of which require CLONE_VM above, so a plain fork
        // may leave them uninitialised (musl's __syscall(SYS_clone, SIGCHLD, 0)
        // passes just two arguments).
        (void)ptid; (void)tls; (void)ctid; (void)stack;
        int64_t child = fork_process(sp);
        result = child < 0 ? syscall_errno((int)-child) : (uint64_t)child;
    }
    // The child's copied frame already returns 0; only the parent sees the
    // new id (or the error).
    ((uint64_t *)sp)[0x000 / 8] = result;
    return sp;
}

// ------------------------------------------------------------------
// wait
// ------------------------------------------------------------------
static uint64_t sys_wait(uint64_t sp, int pid) {
    task_t *cur = sched_current();
    uint64_t result = (uint64_t)-1;

    if (cur) {
        uint64_t exit_code;
        int wait_result = sched_wait_child(cur->tgid, pid, &exit_code);
        if (wait_result > 0) result = exit_code;
        else if (wait_result == 0) result = (uint64_t)-2;
    }

    ((uint64_t *)sp)[0x000 / 8] = result;
    return sp;
}

// ------------------------------------------------------------------
// readdir
// ------------------------------------------------------------------
static uint64_t sys_readdir(uint64_t sp, uint64_t idx,
                            const char *user_buf, uint64_t max_len)
{
    (void)sp;
    if (!user_buf || max_len == 0) return (uint64_t)-1;
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return (uint64_t)-1;

    char kname[64];
    uint32_t ksize = 0;
    if (!bkfs_list_for((int)idx, kname, sizeof(kname), &ksize, cur->cred))
        return (uint64_t)-1;

    uint32_t n = 0;
    while (kname[n] && n < max_len - 1) n++;
    if (copy_to_user((void *)user_buf, kname, n + 1) < 0) return (uint64_t)-1;
    return n;
}

// ------------------------------------------------------------------
// exit
// ------------------------------------------------------------------
static void build_exit_msg(char *out, uint64_t code, int *len) {
    const char *pre = "[exit ";
    int i = 0;
    for (int j = 0; pre[j]; j++) out[i++] = pre[j];
    char tmp[16]; int t = 0;
    if (code == 0) tmp[t++] = '0';
    while (code) { tmp[t++] = (char)('0' + (code % 10)); code /= 10; }
    while (t > 0) out[i++] = tmp[--t];
    out[i++] = ']';
    out[i++] = '\n';
    *len = i;
}

// Robust futex list: struct robust_list_head { next; futex_offset; pending; }
// and each entry's first word is its own next pointer, so the futex word is
// at entry + futex_offset. When a thread dies still owning one of these
// futexes, Linux leaves FUTEX_OWNER_DIED (keeping WAITERS) in the word and
// wakes one waiter; musl's robust mutex turns that into EOWNERDEAD. Every
// pointer comes from user space, so each read is fault-checked and the walk
// is bounded.
#define ROBUST_LIST_MAX 1024

static void robust_futex_death(task_t *cur, uint64_t entry, int64_t offset) {
    uint64_t uaddr = entry + (uint64_t)offset;
    // Reject a user-supplied offset that wraps around.
    if (offset > 0 && uaddr < entry) return;
    if (offset < 0 && uaddr > entry) return;
    if ((uaddr & 3) != 0 || uaddr >= USER_VA_LIMIT) return;

    uint32_t word = 0;
    if (copy_from_user(&word, (void *)(uintptr_t)uaddr, sizeof(word)) < 0)
        return;
    if ((word & POSIX_FUTEX_TID_MASK) != (uint32_t)cur->id) return;
    uint32_t died = (word & POSIX_FUTEX_WAITERS) | POSIX_FUTEX_OWNER_DIED;
    if (copy_to_user((void *)(uintptr_t)uaddr, &died, sizeof(died)) < 0)
        return;
    (void)sched_futex_wake((uint64_t)(uintptr_t)cur->mm, uaddr,
                           0x7FFFFFFF, POSIX_FUTEX_BITSET_MATCH_ANY);
}

static void exit_robust_list(task_t *cur) {
    if (!cur || !cur->robust_list || !cur->mm) return;
    uint64_t head = cur->robust_list;
    struct {
        uint64_t next;
        int64_t  offset;
        uint64_t pending;
    } h;
    if (copy_from_user(&h, (void *)(uintptr_t)head, sizeof(h)) < 0) return;

    uint64_t entry = h.next;
    for (int i = 0; i < ROBUST_LIST_MAX && entry && entry != head; i++) {
        robust_futex_death(cur, entry, h.offset);
        uint64_t next = 0;
        if (copy_from_user(&next, (void *)(uintptr_t)entry, sizeof(next)) < 0)
            break;
        entry = next;
    }
    // A lock that died between its user-space CAS and clearing `pending`.
    // Re-processing an entry already walked is harmless: its owner bits no
    // longer match.
    if (h.pending && h.pending != head)
        robust_futex_death(cur, h.pending, h.offset);
}

// CLONE_CHILD_CLEARTID / set_tid_address: zero the user word and wake the
// futex parked on it (pthread_join and musl's thread-list lock rely on it).
static void exit_clear_child_tid(task_t *cur) {
    if (!cur || !cur->clear_child_tid || !cur->mm) return;
    uint32_t zero = 0;
    if (copy_to_user((void *)(uintptr_t)cur->clear_child_tid, &zero,
                     sizeof(zero)) >= 0)
        (void)sched_futex_wake((uint64_t)(uintptr_t)cur->mm,
                               cur->clear_child_tid, 0x7FFFFFFF,
                               POSIX_FUTEX_BITSET_MATCH_ANY);
}

static uint64_t do_exit(uint64_t code, uint64_t sp) {
    task_t *cur = sched_current();

    // Пишем [exit N]:
    //   * в ksh, если задача помечена to_window;
    //   * в UART, только если это kernel-задача (ttbr0_pa == 0);
    //   * user-задачи молчат — exit-код доставляется родителю через wait().
    char msg[32];
    int mlen = 0;
    build_exit_msg(msg, code, &mlen);

    if (cur && cur->to_window) {
        ksh_out_write(msg, (uint32_t)mlen);
        ksh_out_flush_partial();
    } else if (cur && task_ttbr0(cur) == 0) {
        for (int i = 0; i < mlen; i++) uart_putc(msg[i]);
    }

    // Robust mutexes must see their owner's death before the mm can go away,
    // and before clear_child_tid lets the joiner destroy the thread.
    exit_robust_list(cur);
    cur->robust_list = 0;
    exit_clear_child_tid(cur);

    // A thread exits only itself; the group leader parks itself until the last
    // thread leaves. A single-threaded process keeps the historical path. A
    // vfork child shares its parent's mm but is its own process, so it must
    // not be mistaken for a thread of that mm.
    if (cur && (cur->is_thread ||
                (!cur->is_vfork && cur->mm &&
                 __atomic_load_n(&cur->mm->live, __ATOMIC_ACQUIRE) > 1))) {
        sched_thread_exit(code);
    } else if (cur) {
        sched_mark_current_dead(code);
    }
    return sched_yield_from_frame(sp);
}

// exit_group(2): every thread of the group dies. The caller takes the normal
// exit path; the others are marked dead and their live references are dropped,
// so the group is reported to the parent exactly once.
static uint64_t do_exit_group(uint64_t code, uint64_t sp) {
    task_t *cur = sched_current();
    if (cur && cur->mm)
        (void)sched_exit_group_threads(cur->tgid, cur->id, code);
    return do_exit(code, sp);
}

// ------------------------------------------------------------------
// dispatch
// ------------------------------------------------------------------
// ------------------------------------------------------------------
// socket (AF_INET/SOCK_DGRAM)
// ------------------------------------------------------------------
static uint64_t sys_socket(int domain, int type, int protocol) {
    uart_puts("[sys_socket] called\n");
    uart_puts("[sys_socket] called\n");
 uart_puts("[sys_socket] called\n");
    // Ищем протокол в таблице protosw (вместо if/else)
    if (domain == 0) domain = AF_INET; if (domain == 0) domain = AF_INET; if (domain == 0) domain = AF_INET; struct protosw *pr = pffindproto(domain, type, protocol);
    if (!pr) return (uint64_t)-1; // Семейство/тип не поддерживается

    int fd = fd_alloc_slot();
    if (fd < 0) return (uint64_t)-1;

    task_fd_t *f = fd_slot(fd);
    f->used       = 1;
    f->flags      = 0;
    f->offset     = 0;
    f->file       = 0;
    f->bkfs_inode = -1;
    f->pipe_idx   = -1;
    f->sock_idx   = -1;
    f->tcp_idx    = -1;

    // Вызываем pr_attach из таблицы протоколов!
    int idx = pr->pr_attach(f); 
    if (idx < 0) { 
        f->used = 0; 
        return (uint64_t)-1; 
    }

    // Настраиваем fd в зависимости от типа
    if (type == SOCK_DGRAM) {
        f->src      = TFD_SOCKET;
        f->sock_idx = idx;
    } else if (type == SOCK_STREAM) {
        f->src     = TFD_TCP;
        f->tcp_idx = idx;
    } else {
        f->used = 0;
        return (uint64_t)-1;
    }
    
    return (uint64_t)fd;
}



// ------------------------------------------------------------------
// bind — назначить локальный порт (network byte order).
// ------------------------------------------------------------------
static uint64_t sys_bind(int fd, uint16_t port_be) {
    task_fd_t *f = fd_used(fd);
    if (!f || (f->src != TFD_SOCKET && f->src != TFD_TCP)) return (uint64_t)-1;
    
    int type = (f->src == TFD_TCP) ? SOCK_STREAM : SOCK_DGRAM;
    struct protosw *pr = pffindproto(AF_INET, type, 0);
    if (!pr || !pr->pr_bind) return (uint64_t)-1;

    struct sockaddr_in sa;
    sa.sin_family = AF_INET;
    sa.sin_port = port_be;
    sa.sin_addr = 0;
    return pr->pr_bind(f, (struct sockaddr *)&sa);
}

// ------------------------------------------------------------------
// sendto
//   a0 = fd
//   a1 = user buf
//   a2 = len
//   a3 = dst_port_be
//   a4 = user_dst_ip[4]   (по ABI — в x4, но у нас SVC передаёт только x0-x2)
//
// ВНИМАНИЕ: SVC в нашем ABI передаёт только 3 аргумента (x0,x1,x2).
// Для sendto используем структуру: buf передаём как [len, port, ip, data...]
// Проще: a0=fd, a1=упакованный аргумент. Неудобно.
//
// Компромисс: расширяем ABI до 5 аргументов (x0..x4). Просто в диспетчере
// читаем f[3], f[4].
// ------------------------------------------------------------------
static uint64_t sys_sendto(int fd, const void *user_buf, uint64_t len,
                           uint64_t dst_port_be, const uint8_t *user_dst_ip)
{
    task_fd_t *f = fd_used(fd);
    if (!f || (f->src != TFD_SOCKET && f->src != TFD_TCP)) return (uint64_t)-1;

    int type = (f->src == TFD_TCP) ? SOCK_STREAM : SOCK_DGRAM;
    struct protosw *pr = pffindproto(AF_INET, type, 0);
    if (!pr || !pr->pr_send) return (uint64_t)-1;

    if (!user_buf || len == 0 || len > SOCK_MAX_PACKET) return (uint64_t)-1;
    
    uint8_t kbuf[SOCK_MAX_PACKET];
    if (copy_from_user(kbuf, user_buf, len) < 0) return (uint64_t)-1;
    
    uint8_t ip[4];
    if (copy_from_user(ip, user_dst_ip, 4) < 0) return (uint64_t)-1;

    struct sockaddr_in sa;
    sa.sin_family = AF_INET;
    sa.sin_port = (uint16_t)dst_port_be;
    uint8_t *a = (uint8_t *)&sa.sin_addr;
    a[0] = ip[0]; a[1] = ip[1]; a[2] = ip[2]; a[3] = ip[3];

    int ret = pr->pr_send(f, kbuf, len, (struct sockaddr *)&sa);
    if (ret < 0) return (uint64_t)-1;
    return (uint64_t)ret;
}

// ------------------------------------------------------------------
// recvfrom — забрать UDP-пакет из очереди сокета.
//   a0 = fd
//   a1 = user buf
//   a2 = max len
//   a3 = user uint16_t* для src_port (host order) или 0
//   a4 = user uint8_t[4] для src_ip или 0
// Возврат: >0 — размер, 0 — нет данных, -1 — ошибка.
// ------------------------------------------------------------------
static uint64_t sys_recvfrom(int fd, void *user_buf, uint64_t max_len,
                             uint16_t *user_src_port, uint8_t *user_src_ip)
{
    task_fd_t *f = fd_used(fd);
    if (!f || (f->src != TFD_SOCKET && f->src != TFD_TCP)) return (uint64_t)-1;

    int type = (f->src == TFD_TCP) ? SOCK_STREAM : SOCK_DGRAM;
    struct protosw *pr = pffindproto(AF_INET, type, 0);
    if (!pr || !pr->pr_recv) return (uint64_t)-1;

    if (!user_buf || max_len == 0) return (uint64_t)-1;
    if (max_len > SOCK_MAX_PACKET) max_len = SOCK_MAX_PACKET;

    uint8_t kbuf[SOCK_MAX_PACKET];
    struct sockaddr_in sa;
    uint64_t ticket = 0;
    int ret = pr->pr_recv(f, kbuf, max_len, (struct sockaddr *)&sa,
                          &ticket);
    if (ret < 0 || (ret == 0 && ticket == 0)) return (uint64_t)ret;

    if (ret > 0 && copy_to_user(user_buf, kbuf, ret) < 0)
        return (uint64_t)-1;

    if (user_src_port) {
        if (copy_to_user(user_src_port, &sa.sin_port, 2) < 0) return (uint64_t)-1;
    }
    if (user_src_ip) {
        uint8_t *a = (uint8_t *)&sa.sin_addr;
        if (copy_to_user(user_src_ip, a, 4) < 0) return (uint64_t)-1;
    }
    if (pr->pr_consume && !pr->pr_consume(f, (uint32_t)ret, ticket))
        return (uint64_t)-1;
    return (uint64_t)ret;
}

// ------------------------------------------------------------------
// connect(fd, ip[4], port_host)
// ------------------------------------------------------------------
static uint64_t sys_connect(int fd, const uint8_t *user_ip, uint16_t port_host) {
    task_fd_t *f = fd_used(fd);
    if (!f || f->src != TFD_TCP) return (uint64_t)-1;

    struct protosw *pr = pffindproto(AF_INET, SOCK_STREAM, 0);
    if (!pr || !pr->pr_connect) return (uint64_t)-1;

    uint8_t ip[4];
    if (copy_from_user(ip, user_ip, 4) < 0) return (uint64_t)-1;

    struct sockaddr_in sa;
    sa.sin_family = AF_INET;
    sa.sin_port = port_host;
    uint8_t *a = (uint8_t *)&sa.sin_addr;
    a[0] = ip[0]; a[1] = ip[1]; a[2] = ip[2]; a[3] = ip[3];

    return (uint64_t)pr->pr_connect(f, (struct sockaddr *)&sa);
}

static uint64_t sys_send(int fd, const void *user_buf, size_t len) {
    task_fd_t *f = fd_used(fd);
    if (!f || f->src != TFD_TCP) return (uint64_t)-1;
    if (!user_buf || len == 0) return 0;

    if (len > 1400) len = 1400;
    uint8_t kbuf[1400];
    if (copy_from_user(kbuf, user_buf, len) < 0) return (uint64_t)-1;

    int r = tcp_send_data(f->tcp_idx, kbuf, (uint32_t)len);
    if (r <= 0) return (uint64_t)-1;
    return (uint64_t)r;
}

static uint64_t sys_recv(int fd, void *user_buf, size_t max_len) {
    task_fd_t *f = fd_used(fd);
    if (!f || f->src != TFD_TCP) return (uint64_t)-1;
    if (!user_buf || max_len == 0) return (uint64_t)-1;

    if (tcp_rx_available(f->tcp_idx) == 0) {
        if (tcp_peer_closed(f->tcp_idx)) return 0;
        return (uint64_t)-2;
    }

    if (max_len > 4096) max_len = 4096;
    uint8_t kbuf[4096];
    uint64_t ticket = 0;
    uint32_t got = tcp_peek_data(f->tcp_idx, kbuf, (uint32_t)max_len,
                                 &ticket);
    if (got == 0) return (uint64_t)-2;
    if (copy_to_user(user_buf, kbuf, got) < 0) return (uint64_t)-1;
    if (!tcp_consume_data(f->tcp_idx, ticket, got)) return (uint64_t)-1;
    return (uint64_t)got;
}

static uint64_t sys_getuid(void) {
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return (uint64_t)-1;
    return (uint64_t)cur->cred->uid;
}

static uint64_t sys_geteuid(void) {
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return (uint64_t)-1;
    return (uint64_t)cur->cred->euid;
}

static uint64_t sys_getgid(void) {
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return (uint64_t)-1;
    return (uint64_t)cur->cred->gid;
}

static uint64_t sys_getegid(void) {
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return (uint64_t)-1;
    return (uint64_t)cur->cred->egid;
}

// ------------------------------------------------------------------
// POSIX/musl ABI foundation (Roadmap 2.0 item 3)
// New syscalls return a negative POSIX errno on failure.
// ------------------------------------------------------------------
static uint64_t sys_getpid(void) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    // getpid() is the thread-group id: every thread of a process sees the same
    // value, gettid() is the per-thread id.
    return cur->tgid;
}

static uint64_t sys_getppid(void) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    return cur->parent_id;
}

static int task_fd_metadata_seekable(const task_fd_t *descriptor) {
    if (!descriptor) return 0;
    return descriptor->src == TFD_INITRD || descriptor->src == TFD_BKFS;
}

static uint64_t sys_lseek(int fd, int64_t offset, int whence) {
    task_t *cur = sched_current();
    task_fd_t *f = fd_used(fd);
    if (!f) {
        if (fd >= 0 && fd <= 2) return syscall_errno(POSIX_ESPIPE);
        return syscall_errno(POSIX_EBADF);
    }
    if (!task_fd_metadata_seekable(f)) return syscall_errno(POSIX_ESPIPE);
    if (!task_fd_rights_cap_ok(cur, fd, f))
        return syscall_errno(POSIX_EBADF);

    int64_t size = 0;
    if (f->src == TFD_INITRD) {
        const initrd_file_t *file = (const initrd_file_t *)f->file;
        if (!file) return syscall_errno(POSIX_EIO);
        size = (int64_t)file->size;
    } else {
        int result = bkfs_size(f->bkfs_inode);
        if (result < 0) return syscall_errno(POSIX_EIO);
        size = (int64_t)result;
    }

    int64_t new_offset = 0;
    int result = posix_seek_apply((uint64_t)f->offset, size, offset, whence,
                                  &new_offset);
    if (result < 0) return syscall_errno(-result);
    if (new_offset > (int64_t)UINT32_MAX)
        return syscall_errno(POSIX_EOVERFLOW);
    f->offset = (uint32_t)new_offset;
    return (uint64_t)new_offset;
}

// Return a small, stable inode number for an initrd entry without exposing its
// kernel address (the table is kernel-resident, so the pointer itself must not
// leak through struct stat).
static uint64_t initrd_file_ino(const initrd_file_t *file) {
    for (int i = 0; i < initrd_count(); i++) {
        if (initrd_get(i) == file) return (uint64_t)(uint32_t)i + 1;
    }
    return 0;
}

static int stat_resolve_path(task_t *cur, const char *path,
                             posix_stat_t *st) {
    posix_time_t now = (posix_time_t)rtc_epoch_seconds();
    if (bkfs_is_ready()) {
        int inode = bkfs_open(path);
        if (inode >= 0) {
            uint32_t uid, gid, mode;
            if (bkfs_get_metadata(inode, &uid, &gid, &mode) != BKFS_OK)
                return -POSIX_EIO;
            int size = bkfs_size(inode);
            if (size < 0) return -POSIX_EIO;
            posix_stat_set(st, POSIX_DEV_BKFS,
                           (uint64_t)(uint32_t)inode + 1,
                           POSIX_S_IFREG | (mode & 07777u), 1,
                           uid, gid, (int64_t)size);
            posix_stat_set_time(st, now, 0);
            return 0;
        }
    }
    const initrd_file_t *file = initrd_find(path);
    if (file) {
        posix_stat_set(st, POSIX_DEV_INITRD, initrd_file_ino(file),
                       POSIX_S_IFREG | 0444u, 1, 0, 0,
                       (int64_t)file->size);
        posix_stat_set_time(st, now, 0);
        return 0;
    }
    (void)cur;
    return -POSIX_ENOENT;
}

// ------------------------------------------------------------------
// getcwd / access / openat (Roadmap 2.0 item 3)
// ------------------------------------------------------------------

// Apply the POSIX open(2) status bits to a freshly installed descriptor.
static void fd_apply_open_flags(task_t *cur, int fd, int flags) {
    task_fd_t *f = fd_slot(fd);
    if (!cur || !f) return;
    if (flags & POSIX_O_CLOEXEC) f->fd_flags |= FD_FLAG_CLOEXEC;
    if (flags & POSIX_O_APPEND) f->status_flags |= FD_STATUS_APPEND;
    if (flags & POSIX_O_NONBLOCK) f->status_flags |= FD_STATUS_NONBLOCK;
}

// The namespace is flat: the only directory is the root, so getcwd() always
// reports "/" and access()/openat() resolve bare names plus leading slashes.
static uint64_t sys_getcwd(char *user_buf, size_t size) {
    if (!user_buf) return syscall_errno(POSIX_EFAULT);
    if (size == 0) return syscall_errno(POSIX_EINVAL);
    if (size < 2) return syscall_errno(POSIX_ERANGE);
    if (copy_to_user(user_buf, "/", 2) < 0) return syscall_errno(POSIX_EFAULT);
    return 2;
}

// Resolve the dirfd of a relative path in the flat namespace: AT_FDCWD and a
// live directory descriptor (always the root) are accepted, any other live
// descriptor is not a directory (ENOTDIR), and a dead one is EBADF.
static int dirfd_relative_ok(int dirfd) {
    if (dirfd == POSIX_AT_FDCWD) return 0;
    if (dirfd >= 0 && dirfd < TASK_MAX_FDS) {
        task_fd_t *d = fd_used(dirfd);
        if (d && d->src == TFD_DIR) return 0;
    }
    return fd_io_valid(dirfd) ? -POSIX_ENOTDIR : -POSIX_EBADF;
}

static uint64_t access_check(task_t *cur, const char *name, int mode) {
    if (*name == 0) return 0;      // "/" always exists

    posix_stat_t st;
    int rc = stat_resolve_path(cur, name, &st);
    if (rc < 0) return syscall_errno(-rc);

    int want = 0;
    if (mode & POSIX_R_OK) want |= CRED_R;
    if (mode & POSIX_W_OK) want |= CRED_W;
    if (mode & POSIX_X_OK) want |= CRED_X;
    if (want != 0 &&
        !cred_may_access(cur->cred, (mode_t)(st.st_mode & 07777u),
                         st.st_uid, st.st_gid, want))
        return syscall_errno(POSIX_EACCES);
    return 0;
}

static uint64_t sys_access(const char *user_path, int mode) {
    if ((mode & ~(POSIX_R_OK | POSIX_W_OK | POSIX_X_OK)) != 0)
        return syscall_errno(POSIX_EINVAL);
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);
    if (path[0] == 0) return syscall_errno(POSIX_ENOENT);
    const char *name = path;
    while (*name == '/') name++;
    return access_check(cur, name, mode);
}

// faccessat(2): the flat namespace has no directories, so a relative path
// needs AT_FDCWD and an absolute path ignores dirfd. Flags are accepted for
// compatibility but the only credentials are the caller's real ids.
static uint64_t sys_faccessat(int dirfd, const char *user_path, int mode,
                              int flags) {
    if ((mode & ~(POSIX_R_OK | POSIX_W_OK | POSIX_X_OK)) != 0)
        return syscall_errno(POSIX_EINVAL);
    const int accepted = POSIX_AT_EACCESS | POSIX_AT_SYMLINK_NOFOLLOW;
    if ((flags & ~accepted) != 0) return syscall_errno(POSIX_EINVAL);
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);
    if (path[0] == 0) return syscall_errno(POSIX_ENOENT);
    if (path[0] != '/') {
        int drc = dirfd_relative_ok(dirfd);
        if (drc < 0) return syscall_errno(-drc);
    }
    const char *name = path;
    while (*name == '/') name++;
    return access_check(cur, name, mode);
}

static int bkfs_posix_errno(int code) {
    switch (code) {
    case BKFS_ENOSPC: return POSIX_ENOSPC;
    case BKFS_EEXIST: return POSIX_EEXIST;
    case BKFS_EINVAL: return POSIX_EINVAL;
    case BKFS_EBUSY:  return POSIX_EBUSY;
    default:          return POSIX_EIO;
    }
}

// openat() with POSIX O_* flags. Only the flat root exists, so dirfd is either
// AT_FDCWD (relative names) or ignored for an absolute path; a real descriptor
// is not a directory and is rejected with ENOTDIR.
static uint64_t sys_openat(int dirfd, const char *user_path, int flags,
                           uint64_t mode) {
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    int access_mode = flags & POSIX_O_ACCMODE;
    int legacy;
    if (access_mode == POSIX_O_RDONLY) legacy = BKFS_O_RDONLY;
    else if (access_mode == POSIX_O_WRONLY) legacy = BKFS_O_WRONLY;
    else if (access_mode == POSIX_O_RDWR) legacy = BKFS_O_RDWR;
    else return syscall_errno(POSIX_EINVAL);

    const int accepted = POSIX_O_ACCMODE | POSIX_O_CREAT | POSIX_O_EXCL |
                         POSIX_O_TRUNC | POSIX_O_APPEND | POSIX_O_NONBLOCK |
                         POSIX_O_CLOEXEC | POSIX_O_LARGEFILE |
                         POSIX_O_DIRECTORY;
    if ((flags & ~accepted) != 0) return syscall_errno(POSIX_EINVAL);
    int create = (flags & POSIX_O_CREAT) != 0;
    int trunc = (flags & POSIX_O_TRUNC) != 0;
    int excl = (flags & POSIX_O_EXCL) != 0;
    int writable = access_mode != POSIX_O_RDONLY;
    if (excl && !create) return syscall_errno(POSIX_EINVAL);
    if (trunc && !writable) return syscall_errno(POSIX_EINVAL);
    if (mode & ~(uint64_t)0777) return syscall_errno(POSIX_EINVAL);
    if (create) legacy |= BKFS_O_CREAT;
    if (trunc) legacy |= BKFS_O_TRUNC;

    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);
    if (path[0] == 0) return syscall_errno(POSIX_ENOENT);
    if (path[0] != '/') {
        int drc = dirfd_relative_ok(dirfd);
        if (drc < 0) return syscall_errno(-drc);
    }
    const char *name = path;
    while (*name == '/') name++;
    if (*name == 0) {
        // The flat namespace has exactly one directory: the root. Opening it
        // read-only yields a directory descriptor that getdents64 enumerates;
        // creating or writing a directory is EISDIR.
        if (writable || create || trunc) return syscall_errno(POSIX_EISDIR);
        int dfd = fd_alloc_slot();
        if (dfd < 0) return syscall_errno(POSIX_EMFILE);
        task_fd_t *dir = fd_slot(dfd);
        dir->used        = 1;
        dir->src         = TFD_DIR;
        dir->flags       = legacy;
        dir->offset      = 0;
        dir->file        = 0;
        dir->bkfs_inode  = -1;
        dir->pipe_idx    = -1;
        dir->file_rights = FD_RIGHT_READ;
        fd_apply_open_flags(cur, dfd, flags);
        task_fd_mint_token(cur, dfd);
        return (uint64_t)dfd;
    }
    if (flags & POSIX_O_DIRECTORY) return syscall_errno(POSIX_ENOTDIR);

    int fd = fd_alloc_slot();
    if (fd < 0) return syscall_errno(POSIX_EMFILE);

    if (bkfs_is_ready()) {
        if (excl && bkfs_open(name) >= 0) return syscall_errno(POSIX_EEXIST);
        int inode = bkfs_open_or_create_retain(name, create, cur->cred,
                                               (uint32_t)(mode & 0777));
        if (inode >= 0) {
            int want = 0;
            if (access_mode != POSIX_O_WRONLY) want |= CRED_R;
            if (writable) want |= CRED_W;
            if (!bkfs_access_allowed(cur, inode, want)) {
                bkfs_inode_release(inode);
                return syscall_errno(POSIX_EACCES);
            }
            if (trunc && bkfs_truncate_for(inode, cur->cred) != BKFS_OK) {
                bkfs_inode_release(inode);
                return syscall_errno(POSIX_EACCES);
            }
            task_fd_t *f = fd_slot(fd);
            f->used       = 1;
            f->src        = TFD_BKFS;
            f->flags      = legacy;
            f->offset     = 0;
            f->file       = 0;
            f->bkfs_inode = inode;
            f->pipe_idx   = -1;
            f->file_rights =
                (access_mode != POSIX_O_WRONLY ? FD_RIGHT_READ : 0) |
                (writable ? FD_RIGHT_WRITE : 0) | FD_RIGHT_DELEGATE;
            fd_apply_open_flags(cur, fd, flags);
            task_fd_mint_token(cur, fd);
            return (uint64_t)fd;
        }
        if (inode != BKFS_ENOENT)
            return syscall_errno(bkfs_posix_errno(inode));
    }

    const initrd_file_t *file = initrd_find(name);
    if (file && !writable && !create && !trunc) {
        task_fd_t *f = fd_slot(fd);
        f->used       = 1;
        f->src        = TFD_INITRD;
        f->flags      = legacy;
        f->offset     = 0;
        f->file       = file;
        f->bkfs_inode = -1;
        f->pipe_idx   = -1;
        f->file_rights = FD_RIGHT_READ | FD_RIGHT_DELEGATE;
        fd_apply_open_flags(cur, fd, flags);
        task_fd_mint_token(cur, fd);
        return (uint64_t)fd;
    }
    if (file || (bkfs_is_ready() && bkfs_open(name) >= 0))
        return syscall_errno(POSIX_EACCES);
    return syscall_errno(POSIX_ENOENT);
}

// ------------------------------------------------------------------
// Directory enumeration and removal (Roadmap 2.0 item 3)
// ------------------------------------------------------------------

// Copy a kernel string into `dst` and return its length. Names are bounded by
// the source buffers (initrd 32 bytes, BKFS 59 bytes).
static size_t kstr_copy(char *dst, size_t cap, const char *src) {
    size_t n = 0;
    while (src[n] && n + 1 < cap) { dst[n] = src[n]; n++; }
    if (cap) dst[n] = 0;
    return n;
}

// getdents64(fd, buf, count): enumerate the flat root. The descriptor must be a
// TFD_DIR (openat("/", O_RDONLY)) and its offset indexes "." and ".." followed
// by the initrd files and then the BKFS inodes visible to the caller.
static uint64_t sys_getdents64(int fd, void *user_buf, size_t count) {
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);
    task_fd_t *f = fd_used(fd);
    if (!f) return syscall_errno(POSIX_EBADF);
    if (f->src != TFD_DIR) return syscall_errno(POSIX_ENOTDIR);
    if (!(f->file_rights & FD_RIGHT_READ)) return syscall_errno(POSIX_EBADF);
    if (!user_buf) return syscall_errno(POSIX_EFAULT);
    if (count == 0) return syscall_errno(POSIX_EINVAL);
    if (count > 2048) count = 2048;

    // d_reclen is always a multiple of 8, so an aligned backing store keeps
    // every linux_dirent64 record naturally aligned.
    uint64_t out_align[2048 / 8];
    uint8_t *out = (uint8_t *)out_align;
    size_t used = 0;
    int emitted = 0;
    int index = (int)f->offset;
    int initrd_files = initrd_count();

    for (;;) {
        char kname[64];
        const char *name;
        uint64_t ino;
        uint8_t type = POSIX_DT_REG;
        size_t name_len;

        if (index == 0) {
            kname[0] = '.'; kname[1] = 0;
            ino = 1; type = POSIX_DT_DIR;
        } else if (index == 1) {
            kname[0] = '.'; kname[1] = '.'; kname[2] = 0;
            ino = 1; type = POSIX_DT_DIR;
        } else if (index - 2 < initrd_files) {
            const initrd_file_t *file = initrd_get(index - 2);
            if (!file) break;
            kstr_copy(kname, sizeof(kname), file->name);
            ino = (uint64_t)(uint32_t)(index - 2) + 1;
        } else {
            int inode = -1;
            uint32_t mode = 0;
            if (!bkfs_list_entry_for(index - 2 - initrd_files, kname,
                                     sizeof(kname), 0, &inode, &mode,
                                     cur->cred))
                break;
            ino = (uint64_t)(uint32_t)inode + 1;
        }
        name = kname;
        name_len = 0;
        while (name[name_len]) name_len++;

        uint16_t reclen = posix_dirent64_reclen((uint32_t)name_len);
        if (used + reclen > count) {
            if (!emitted) return syscall_errno(POSIX_EINVAL);
            break;
        }
        posix_dirent64_t *d = (posix_dirent64_t *)(void *)(out + used);
        d->d_ino = ino;
        d->d_off = (int64_t)(index + 1);
        d->d_reclen = reclen;
        d->d_type = type;
        for (size_t i = 0; i < name_len; i++) d->d_name[i] = name[i];
        for (size_t i = name_len; i < (size_t)reclen - POSIX_DIRENT64_NAME_OFF;
             i++)
            d->d_name[i] = 0;
        used += reclen;
        index++;
        emitted = 1;
    }

    if (used == 0) return 0;                 // end of directory
    if (copy_to_user(user_buf, out, used) < 0)
        return syscall_errno(POSIX_EFAULT);
    f->offset = (uint32_t)index;
    return used;
}

// unlinkat(dirfd, path, flags): remove a BKFS file. The initrd is read-only
// (EROFS) and the flat root is a directory, so removing it is EISDIR.
static uint64_t sys_unlinkat(int dirfd, const char *user_path, int flags) {
    const int accepted = POSIX_AT_REMOVEDIR;
    if ((flags & ~accepted) != 0) return syscall_errno(POSIX_EINVAL);
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);
    if (path[0] == 0) return syscall_errno(POSIX_ENOENT);
    if (path[0] != '/') {
        int drc = dirfd_relative_ok(dirfd);
        if (drc < 0) return syscall_errno(-drc);
    }
    const char *name = path;
    while (*name == '/') name++;
    if (*name == 0) return syscall_errno(POSIX_EISDIR);
    if (flags & POSIX_AT_REMOVEDIR) return syscall_errno(POSIX_ENOTDIR);
    if (initrd_find(name)) return syscall_errno(POSIX_EROFS);

    int result = bkfs_delete_for(name, cur->cred);
    if (result == BKFS_OK) return 0;
    if (result == BKFS_ENOENT) return syscall_errno(POSIX_ENOENT);
    if (result == BKFS_EINVAL) return syscall_errno(POSIX_EACCES);
    return syscall_errno(bkfs_posix_errno(result));
}

// ------------------------------------------------------------------
// poll / ppoll (Roadmap 2.0 item 3)
// ------------------------------------------------------------------
#define POSIX_POLL_MAX 32

// True when the implicit console stdin has a message buffered. Mirrors the
// rights gate in sys_read(): a task without a console receive capability has
// no usable stdin.
static int console_stdin_readable(task_t *cur) {
    if (!cur || !task_ttbr0(cur)) return 0;
    if (!cur->console_server &&
        !task_has_console_right(cur, IPC_RIGHT_RECEIVE)) return 0;
    if (cur->console_server) return g_uart_pending_len != 0;
    if (g_console_ipc_idx < 0 || cur->to_window) return g_uart_pending_len != 0;

    uint8_t probe[IPC_MESSAGE_MAX];
    ipc_message_info_t info;
    int result = ipc_peek_message(g_console_ipc_idx, CONSOLE_IPC_ENDPOINT,
                                  probe, sizeof(probe), &info);
    return result > 0;
}

// Compute the revents for one descriptor. `events` is the requested set.
static short poll_fd_events(task_t *cur, int fd, short events) {
    if (fd < 0) return 0;
    short rev = 0;
    int can_in = 0, can_out = 0;

    if (fd <= 2 && !fd_used(fd)) {
        if (fd == 0) {
            can_in = 1;
            if (console_stdin_readable(cur)) rev |= POSIX_POLLIN;
        } else {
            can_out = 1;
            rev |= POSIX_POLLOUT;
        }
    } else {
        task_fd_t *f = (fd < TASK_MAX_FDS) ? fd_used(fd) : 0;
        if (!f) return POSIX_POLLNVAL;
        switch (f->src) {
        case TFD_DIR:
            can_in = 1;
            rev |= POSIX_POLLIN;
            break;
        case TFD_INITRD:
            if (!(f->file_rights & FD_RIGHT_READ)) return POSIX_POLLNVAL;
            can_in = 1;
            rev |= POSIX_POLLIN;
            break;
        case TFD_BKFS:
            if (f->file_rights & FD_RIGHT_READ) {
                can_in = 1;
                rev |= POSIX_POLLIN;
            }
            if (f->file_rights & FD_RIGHT_WRITE) {
                can_out = 1;
                rev |= POSIX_POLLOUT;
            }
            if (!can_in && !can_out) return POSIX_POLLNVAL;
            break;
        case TFD_PIPE_READ: {
            int readable = 0, writable = 0, eof = 0;
            if (!pipe_poll(f->pipe_idx, &readable, &writable, &eof))
                return POSIX_POLLNVAL;
            can_in = 1;
            if (readable) rev |= POSIX_POLLIN;
            if (eof) rev |= POSIX_POLLIN | POSIX_POLLHUP;
            break;
        }
        case TFD_PIPE_WRITE: {
            int readable = 0, writable = 0, eof = 0;
            if (!pipe_poll(f->pipe_idx, &readable, &writable, &eof))
                return POSIX_POLLNVAL;
            can_out = 1;
            if (writable) rev |= POSIX_POLLOUT;
            else if (!readable && eof) rev |= POSIX_POLLERR;
            break;
        }
        case TFD_SOCKET: {
            uint8_t probe[1];
            uint8_t ip[4];
            uint16_t port = 0;
            uint64_t ticket = 0;
            if (sock_peek_rx(f->sock_idx, probe, 0, ip, &port, &ticket) < 0)
                return POSIX_POLLNVAL;
            can_in = 1;
            can_out = 1;
            if (ticket != 0) rev |= POSIX_POLLIN;
            rev |= POSIX_POLLOUT;
            break;
        }
        case TFD_TCP: {
            int state = tcp_connection_state(f->tcp_idx);
            can_in = 1;
            can_out = 1;
            if (tcp_rx_available(f->tcp_idx) != 0) rev |= POSIX_POLLIN;
            if (tcp_peer_closed(f->tcp_idx)) rev |= POSIX_POLLIN | POSIX_POLLHUP;
            if (state == TCP_ESTABLISHED) rev |= POSIX_POLLOUT;
            break;
        }
        case TFD_IPC: {
            uint8_t probe[IPC_MESSAGE_MAX];
            ipc_message_info_t info;
            int result = ipc_peek_message(f->ipc_idx, f->ipc_endpoint, probe,
                                          sizeof(probe), &info);
            if (result < 0) return POSIX_POLLNVAL;
            can_in = 1;
            can_out = 1;
            if (result == 0) rev |= POSIX_POLLIN | POSIX_POLLHUP;
            else if (result > 0) rev |= POSIX_POLLIN;
            else rev |= POSIX_POLLOUT;   // IPC_EAGAIN: peer alive, queue empty
            break;
        }
        default:
            return POSIX_POLLNVAL;
        }
    }

    // Asking for a direction the descriptor cannot support is POLLERR, as on
    // Linux (temporarily full/empty descriptors simply report nothing).
    if ((events & POSIX_POLLOUT) && !can_out) rev |= POSIX_POLLERR;
    if ((events & (POSIX_POLLIN | POSIX_POLLRDNORM | POSIX_POLLRDBAND)) &&
        !can_in)
        rev |= POSIX_POLLERR;
    return rev;
}

// Shared poll/ppoll body. `user_ts` is a relative timeout (ppoll); a NULL
// pointer means "use timeout_ms" (poll).
static uint64_t poll_common(posix_pollfd_t *user_fds, unsigned long nfds,
                            int timeout_ms, const posix_timespec_t *user_ts) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (nfds > POSIX_POLL_MAX) return syscall_errno(POSIX_EINVAL);
    if (nfds != 0 &&
        !posix_user_range_ok((uint64_t)(uintptr_t)user_fds,
                             (size_t)nfds * sizeof(posix_pollfd_t)))
        return syscall_errno(POSIX_EFAULT);

    posix_pollfd_t fds[POSIX_POLL_MAX];
    for (unsigned long i = 0; i < nfds; i++) {
        if (copy_from_user(&fds[i], &user_fds[i], sizeof(fds[i])) < 0)
            return syscall_errno(POSIX_EFAULT);
        if ((fds[i].events & ~POSIX_POLL_REQUESTED) != 0)
            return syscall_errno(POSIX_EINVAL);
        fds[i].revents = 0;
    }

    int block;
    uint64_t duration_ns = 0;
    if (user_ts) {
        posix_timespec_t ts;
        if (copy_from_user(&ts, user_ts, sizeof(ts)) < 0)
            return syscall_errno(POSIX_EFAULT);
        if (!posix_timespec_valid(&ts)) return syscall_errno(POSIX_EINVAL);
        int rc = posix_timespec_to_ns(&ts, &duration_ns);
        if (rc < 0) return syscall_errno(-rc);
        block = duration_ns != 0;
    } else if (timeout_ms < 0) {
        block = 1;
    } else {
        block = timeout_ms != 0;
        duration_ns = (uint64_t)timeout_ms * 1000000ULL;
    }

    // A previous attempt may already have stored the deadline; relative
    // timeouts must not restart after every wakeup.
    uint64_t deadline = cur->sleep_deadline_ns;
    if (block && deadline == 0 && duration_ns != 0) {
        uint64_t now = now_ns();
        if (now > UINT64_MAX - duration_ns)
            return syscall_errno(POSIX_EOVERFLOW);
        deadline = now + duration_ns;
        if (deadline == 0) return syscall_errno(POSIX_EOVERFLOW);
    }

    int ready = 0;
    for (unsigned long i = 0; i < nfds; i++) {
        fds[i].revents = poll_fd_events(cur, fds[i].fd, fds[i].events);
        if (fds[i].revents != 0) ready++;
    }

    if (ready == 0 && block) {
        if (deadline != 0 && now_ns() < deadline) {
            cur->sleep_deadline_ns = deadline;
            return SYSCALL_NANOSLEEP_PENDING;
        }
        if (deadline == 0) {
            // No timeout at all: block until an event bumps the wake
            // generation (console input, IPC, pipe close, ...).
            return SYSCALL_NANOSLEEP_PENDING;
        }
    }

    cur->sleep_deadline_ns = 0;
    for (unsigned long i = 0; i < nfds; i++) {
        if (copy_to_user(&user_fds[i].revents, &fds[i].revents,
                         sizeof(fds[i].revents)) < 0)
            return syscall_errno(POSIX_EFAULT);
    }
    return (uint64_t)ready;
}

static uint64_t sys_poll(posix_pollfd_t *user_fds, unsigned long nfds,
                         int timeout_ms) {
    return poll_common(user_fds, nfds, timeout_ms, 0);
}

static uint64_t sys_ppoll(posix_pollfd_t *user_fds, unsigned long nfds,
                          const posix_timespec_t *user_ts,
                          const void *user_sigmask) {
    // The temporary signal mask is accepted and ignored: Brainix applies the
    // task's mask at delivery, so a per-call mask cannot be honoured yet.
    (void)user_sigmask;
    return poll_common(user_fds, nfds, -1, user_ts);
}

// ------------------------------------------------------------------
// Child-exit reporting: wait4 / waitid
// ------------------------------------------------------------------
// wait4/waitid filter by pid: a positive pid names one child, 0 means any
// child in the caller's process group, -1 any child, and pid < -1 any child in
// process group -pid. wait_target_pgid() supplies the group filter below.
// Stopped/continued children are never reported: job control is not
// implemented yet, so WUNTRACED/WCONTINUED only widen the accepted options.
static int64_t wait_target_child(int pid) {
    if (pid > 0) return pid;
    if (pid == 0 || pid == -1) return -1;
    // pid < -1 waits for any child in process group -pid.
    return -1;
}

static int64_t wait_target_pgid(task_t *cur, int pid) {
    if (pid < -1) return (int64_t)(-(int64_t)pid);
    // wait4(0) waits for any child in the caller's process group.
    if (pid == 0 && cur) return (int64_t)cur->pgid;
    return 0;
}

// wait4() packs the exit status the way <sys/wait.h> macros unpack it: the
// terminating signal in the low 7 bits, or the exit code in bits 8-15.
static uint64_t wait_status_encode(uint64_t exit_code, int exit_signal) {
    if (exit_signal != 0) return (uint64_t)(exit_signal & 0x7f);
    return (exit_code & 0xff) << 8;
}

static uint64_t sys_wait4(int pid, int *user_status, int options,
                          posix_rusage_t *user_rusage) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if ((options & ~(POSIX_WNOHANG | POSIX_WUNTRACED | POSIX_WCONTINUED)) != 0)
        return syscall_errno(POSIX_EINVAL);
    if (user_status &&
        !posix_user_range_ok((uint64_t)(uintptr_t)user_status, sizeof(int)))
        return syscall_errno(POSIX_EFAULT);
    if (user_rusage &&
        !posix_user_range_ok((uint64_t)(uintptr_t)user_rusage,
                             sizeof(posix_rusage_t)))
        return syscall_errno(POSIX_EFAULT);

    int64_t child_id = wait_target_child(pid);
    int64_t pgid = wait_target_pgid(cur, pid);

    uint64_t exit_code = 0;
    int exit_signal = 0;
    uint64_t reaped_id = 0;
    int r = pgid
        ? sched_wait_child_status_pgid(cur->tgid, (uint64_t)pgid, &exit_code,
                                       &exit_signal, &reaped_id, 0)
        : sched_wait_child_status(cur->tgid, child_id, &exit_code,
                                  &exit_signal, &reaped_id, 0);
    if (r < 0) return syscall_errno(POSIX_ECHILD);
    if (r == 0) {
        if (options & POSIX_WNOHANG) {
            int zero = 0;
            if (user_status && copy_to_user(user_status, &zero, sizeof(zero)) < 0)
                return syscall_errno(POSIX_EFAULT);
            return 0;
        }
        // Block until a child exits and bumps the wake generation; the SVC is
        // retried, so the reaped child is found on the next attempt.
        cur->sleep_deadline_ns = 0;
        return SYSCALL_NANOSLEEP_PENDING;
    }

    cur->sleep_deadline_ns = 0;
    if (user_rusage) {
        posix_rusage_t zero = { 0 };
        if (copy_to_user(user_rusage, &zero, sizeof(zero)) < 0)
            return syscall_errno(POSIX_EFAULT);
    }
    int status = (int)wait_status_encode(exit_code, exit_signal);
    if (user_status && copy_to_user(user_status, &status, sizeof(status)) < 0)
        return syscall_errno(POSIX_EFAULT);
    return reaped_id;
}

static uint64_t sys_waitid(int idtype, int id, posix_siginfo_t *user_info,
                           int options, posix_rusage_t *user_rusage) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if ((options & ~(POSIX_WEXITED | POSIX_WSTOPPED | POSIX_WCONTINUED |
                     POSIX_WNOHANG | POSIX_WNOWAIT)) != 0)
        return syscall_errno(POSIX_EINVAL);
    if ((options & (POSIX_WEXITED | POSIX_WSTOPPED | POSIX_WCONTINUED)) == 0)
        return syscall_errno(POSIX_EINVAL);
    if (user_info &&
        !posix_user_range_ok((uint64_t)(uintptr_t)user_info,
                             sizeof(posix_siginfo_t)))
        return syscall_errno(POSIX_EFAULT);
    if (user_rusage &&
        !posix_user_range_ok((uint64_t)(uintptr_t)user_rusage,
                             sizeof(posix_rusage_t)))
        return syscall_errno(POSIX_EFAULT);

    int64_t child_id = -1;
    int64_t pgid = 0;
    if (idtype == POSIX_P_ALL) {
        child_id = -1;
    } else if (idtype == POSIX_P_PID) {
        if (id <= 0) return syscall_errno(POSIX_ECHILD);
        child_id = id;
    } else if (idtype == POSIX_P_PGID) {
        if (id < 0) return syscall_errno(POSIX_EINVAL);
        pgid = id == 0 ? (int64_t)cur->pgid : (int64_t)id;
    } else if (idtype == POSIX_P_PIDFD) {
        return syscall_errno(POSIX_ECHILD);
    } else {
        return syscall_errno(POSIX_EINVAL);
    }

    int nohang = (options & POSIX_WNOHANG) != 0;
    int nowait = (options & POSIX_WNOWAIT) != 0;
    uint64_t exit_code = 0;
    int exit_signal = 0;
    uint64_t reaped_id = 0;
    uint32_t child_uid = 0;
    int r;
    if (pgid) {
        r = nowait
            ? sched_peek_child_status_pgid(cur->tgid, (uint64_t)pgid,
                                           &exit_code, &exit_signal,
                                           &reaped_id, &child_uid)
            : sched_wait_child_status_pgid(cur->tgid, (uint64_t)pgid,
                                           &exit_code, &exit_signal,
                                           &reaped_id, &child_uid);
    } else {
        r = nowait
            ? sched_peek_child_status(cur->tgid, child_id, &exit_code,
                                      &exit_signal, &reaped_id, &child_uid)
            : sched_wait_child_status(cur->tgid, child_id, &exit_code,
                                      &exit_signal, &reaped_id, &child_uid);
    }
    if (r < 0) return syscall_errno(POSIX_ECHILD);
    if (r == 0) {
        if (nohang) {
            // POSIX: a successful WNOHANG call with no exited child zeroes the
            // caller's siginfo_t.
            if (user_info) {
                posix_siginfo_t zero = { 0 };
                if (copy_to_user(user_info, &zero, sizeof(zero)) < 0)
                    return syscall_errno(POSIX_EFAULT);
            }
            return 0;
        }
        cur->sleep_deadline_ns = 0;
        return SYSCALL_NANOSLEEP_PENDING;
    }

    cur->sleep_deadline_ns = 0;
    if (user_rusage) {
        posix_rusage_t zero = { 0 };
        if (copy_to_user(user_rusage, &zero, sizeof(zero)) < 0)
            return syscall_errno(POSIX_EFAULT);
    }
    if (user_info) {
        posix_siginfo_t info = { 0 };
        info.si_signo = POSIX_SIGCHLD;
        info.si_code = exit_signal != 0 ? POSIX_CLD_KILLED : POSIX_CLD_EXITED;
        info._sifields._chld.si_pid = (int32_t)reaped_id;
        info._sifields._chld.si_uid = child_uid;
        info._sifields._chld.si_status =
            exit_signal != 0 ? exit_signal : (int32_t)(exit_code & 0xff);
        if (copy_to_user(user_info, &info, sizeof(info)) < 0)
            return syscall_errno(POSIX_EFAULT);
    }
    return 0;
}

// ------------------------------------------------------------------
// Identity, process groups and resource limits
// ------------------------------------------------------------------
// Process groups and sessions are real per-process ids shared by every thread
// of the group: fork and thread creation inherit them, setpgid moves a process
// within its session, and setsid starts a new one (a group leader is EPERM).
// Resource limits are reported but not enforced (there is no per-process
// accounting yet); RLIMIT_NOFILE matches the descriptor table.
static uint64_t sys_posix_getid(int which) {
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_ESRCH);
    if (which == 0) return cur->cred->uid;
    if (which == 1) return cur->cred->euid;
    if (which == 2) return cur->cred->gid;
    return cur->cred->egid;
}

static uint64_t sys_gettid(void) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    return cur->id;
}

// Process groups and sessions. The ids live on every task of a thread group
// and are updated together, so a thread always observes its process's state.
static uint64_t sys_getpgid(int pid) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (pid < 0) return syscall_errno(POSIX_EINVAL);
    uint64_t pgid = 0;
    if (!sched_task_group_info(pid ? (uint64_t)pid : cur->id,
                               &pgid, 0, 0, 0, 0))
        return syscall_errno(POSIX_ESRCH);
    return pgid;
}

static uint64_t sys_setpgid(int pid, int pgid) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (pid < 0 || pgid < 0) return syscall_errno(POSIX_EINVAL);

    uint64_t t_pgid = 0, t_sid = 0, t_tgid = 0, t_parent = 0;
    int did_exec = 0;
    if (!sched_task_group_info(pid ? (uint64_t)pid : cur->id,
                               &t_pgid, &t_sid, &t_tgid, &t_parent,
                               &did_exec))
        return syscall_errno(POSIX_ESRCH);

    int is_self = (t_tgid == cur->tgid);
    // POSIX allows a parent to move its own child before the child execs.
    if (!is_self && t_parent != cur->tgid)
        return syscall_errno(POSIX_EPERM);
    if (!is_self && did_exec) return syscall_errno(POSIX_EACCES);
    // A session leader cannot change its process group.
    if (t_sid == t_tgid && t_pgid == t_tgid)
        return syscall_errno(POSIX_EPERM);
    if (t_sid != cur->sid) return syscall_errno(POSIX_EPERM);

    uint64_t new_pgid = pgid == 0 ? t_tgid : (uint64_t)pgid;
    if (new_pgid == t_pgid) return 0;
    // Joining another group is only possible within the same session.
    if (new_pgid != t_tgid && !sched_group_exists(new_pgid, t_sid))
        return syscall_errno(POSIX_EPERM);
    sched_set_group_ids(t_tgid, new_pgid, 0);
    return 0;
}

static uint64_t sys_setsid(void) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (cur->pgid == cur->tgid) return syscall_errno(POSIX_EPERM);
    sched_set_group_ids(cur->tgid, cur->tgid, cur->tgid);
    return cur->tgid;
}

static uint64_t sys_getsid(int pid) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (pid < 0) return syscall_errno(POSIX_EINVAL);
    uint64_t sid = 0;
    if (!sched_task_group_info(pid ? (uint64_t)pid : cur->id,
                               0, &sid, 0, 0, 0))
        return syscall_errno(POSIX_ESRCH);
    return sid;
}

static void rlimit_default(int resource, posix_rlimit_t *out) {
    out->rlim_cur = POSIX_RLIM_INFINITY;
    out->rlim_max = POSIX_RLIM_INFINITY;
    if (resource == POSIX_RLIMIT_NOFILE) {
        out->rlim_cur = TASK_MAX_FDS;
        out->rlim_max = TASK_MAX_FDS;
    } else if (resource == POSIX_RLIMIT_STACK) {
        out->rlim_cur = TASK_STACK_SIZE;
    } else if (resource == POSIX_RLIMIT_NPROC) {
        out->rlim_cur = 256;
    }
}

static uint64_t sys_getrlimit(int resource, posix_rlimit_t *user_rlim) {
    if (resource < 0 || resource >= POSIX_RLIMIT_NLIMITS)
        return syscall_errno(POSIX_EINVAL);
    if (!user_rlim ||
        !posix_user_range_ok((uint64_t)(uintptr_t)user_rlim,
                             sizeof(posix_rlimit_t)))
        return syscall_errno(POSIX_EFAULT);
    posix_rlimit_t lim;
    rlimit_default(resource, &lim);
    if (copy_to_user(user_rlim, &lim, sizeof(lim)) < 0)
        return syscall_errno(POSIX_EFAULT);
    return 0;
}

static uint64_t sys_setrlimit(int resource, const posix_rlimit_t *user_rlim) {
    if (resource < 0 || resource >= POSIX_RLIMIT_NLIMITS)
        return syscall_errno(POSIX_EINVAL);
    if (!user_rlim ||
        !posix_user_range_ok((uint64_t)(uintptr_t)user_rlim,
                             sizeof(posix_rlimit_t)))
        return syscall_errno(POSIX_EFAULT);
    posix_rlimit_t lim;
    if (copy_from_user(&lim, user_rlim, sizeof(lim)) < 0)
        return syscall_errno(POSIX_EFAULT);
    // Accepted but not enforced: there is no per-process accounting yet.
    (void)lim;
    return 0;
}

static uint64_t sys_prlimit64(int pid, int resource,
                              const posix_rlimit_t *user_new,
                              posix_rlimit_t *user_old) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (pid != 0 && (uint64_t)pid != cur->id) return syscall_errno(POSIX_EPERM);
    if (user_old) {
        uint64_t r = sys_getrlimit(resource, user_old);
        if ((int64_t)r < 0) return r;
    }
    if (user_new) return sys_setrlimit(resource, user_new);
    return 0;
}

static uint64_t sys_umask(int mask) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    uint32_t old = cur->fs->umask;
    cur->fs->umask = (uint32_t)mask & 0777u;
    return old;
}

// ------------------------------------------------------------------
// File write-back: ftruncate/truncate/fsync/fdatasync/sync
// ------------------------------------------------------------------
// Only writable BKFS inodes can change size; initrd is read-only, and pipes,
// sockets, the console and directories cannot be truncated (Linux EINVAL).
static uint64_t sys_ftruncate(int fd, int64_t length) {
    if (length < 0) return syscall_errno(POSIX_EINVAL);
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);
    task_fd_t *f = fd_used(fd);
    if (!f) {
        if (fd >= 0 && fd <= 2) return syscall_errno(POSIX_EINVAL);
        return syscall_errno(POSIX_EBADF);
    }
    if (f->src == TFD_INITRD) return syscall_errno(POSIX_EROFS);
    if (f->src != TFD_BKFS) return syscall_errno(POSIX_EINVAL);
    if (!task_fd_rights_cap_ok(cur, fd, f)) return syscall_errno(POSIX_EBADF);
    if ((fd_status_flags(f) & POSIX_O_ACCMODE) == POSIX_O_RDONLY)
        return syscall_errno(POSIX_EINVAL);

    int result = bkfs_truncate_to_for(f->bkfs_inode, (uint32_t)length,
                                      cur->cred);
    if (result == BKFS_OK) return 0;
    if (result == BKFS_EINVAL) return syscall_errno(POSIX_EINVAL);
    if (result == BKFS_ENOENT) return syscall_errno(POSIX_ENOENT);
    return syscall_errno(bkfs_posix_errno(result));
}

static uint64_t sys_truncate(const char *user_path, int64_t length) {
    if (length < 0) return syscall_errno(POSIX_EINVAL);
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);
    if (path[0] == 0) return syscall_errno(POSIX_ENOENT);
    const char *name = path;
    while (*name == '/') name++;
    if (*name == 0) return syscall_errno(POSIX_EISDIR);
    if (initrd_find(name)) return syscall_errno(POSIX_EROFS);

    int inode = bkfs_open(name);
    if (inode < 0)
        return syscall_errno(inode == BKFS_ENOENT ? POSIX_ENOENT
                                                  : bkfs_posix_errno(inode));
    int result = bkfs_truncate_to_for(inode, (uint32_t)length, cur->cred);
    if (result == BKFS_OK) return 0;
    if (result == BKFS_EINVAL) return syscall_errno(POSIX_EINVAL);
    if (result == BKFS_ENOENT) return syscall_errno(POSIX_ENOENT);
    return syscall_errno(bkfs_posix_errno(result));
}

// Nothing is cached: BKFS writes go straight to the block device, so a flush
// is a validation-only no-op. Pipes, sockets, the console and directories
// cannot be flushed (Linux EINVAL).
static uint64_t sys_fsync(int fd) {
    task_t *cur = sched_current();
    task_fd_t *f = fd_used(fd);
    if (!f) {
        if (fd >= 0 && fd <= 2) return syscall_errno(POSIX_EINVAL);
        return syscall_errno(POSIX_EBADF);
    }
    if (f->src != TFD_BKFS && f->src != TFD_INITRD)
        return syscall_errno(POSIX_EINVAL);
    if (cur && !task_fd_rights_cap_ok(cur, fd, f))
        return syscall_errno(POSIX_EBADF);
    return 0;
}

// ------------------------------------------------------------------
// File metadata: renameat, fchmod/fchown (by descriptor or path), utimensat
// ------------------------------------------------------------------
// The namespace is flat, so both rename directories are the root: a relative
// path needs AT_FDCWD or a live directory descriptor.
static int flat_dirfd_ok(int dirfd, const char *path) {
    if (path[0] == '/') return 0;
    return dirfd_relative_ok(dirfd);
}

static uint64_t sys_renameat2(int olddirfd, const char *user_old,
                              int newdirfd, const char *user_new,
                              int flags) {
    if (flags != 0) return syscall_errno(POSIX_EINVAL);
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    char old_path[128], new_path[128];
    int rc = copy_user_path_errno(old_path, user_old, sizeof(old_path));
    if (rc < 0) return syscall_errno(-rc);
    rc = copy_user_path_errno(new_path, user_new, sizeof(new_path));
    if (rc < 0) return syscall_errno(-rc);
    if (old_path[0] == 0 || new_path[0] == 0)
        return syscall_errno(POSIX_ENOENT);
    rc = flat_dirfd_ok(olddirfd, old_path);
    if (rc < 0) return syscall_errno(-rc);
    rc = flat_dirfd_ok(newdirfd, new_path);
    if (rc < 0) return syscall_errno(-rc);

    const char *old_name = old_path;
    while (*old_name == '/') old_name++;
    const char *new_name = new_path;
    while (*new_name == '/') new_name++;
    if (*old_name == 0 || *new_name == 0) return syscall_errno(POSIX_EBUSY);
    if (initrd_find(old_name) || initrd_find(new_name))
        return syscall_errno(POSIX_EROFS);

    int result = bkfs_rename_for(old_name, new_name, cur->cred);
    if (result == BKFS_OK) return 0;
    if (result == BKFS_ENOENT) return syscall_errno(POSIX_ENOENT);
    if (result == BKFS_EEXIST) return syscall_errno(POSIX_EEXIST);
    if (result == BKFS_EBUSY) return syscall_errno(POSIX_EBUSY);
    if (result == BKFS_EINVAL) return syscall_errno(POSIX_EACCES);
    return syscall_errno(bkfs_posix_errno(result));
}

static uint64_t sys_renameat(int olddirfd, const char *user_old,
                             int newdirfd, const char *user_new) {
    return sys_renameat2(olddirfd, user_old, newdirfd, user_new, 0);
}

// Descriptors that can carry a mode/owner: BKFS inodes. The console, pipes,
// sockets and initrd have fixed metadata (EINVAL), like Linux on a read-only
// filesystem.
static uint64_t metadata_fd_inode(int fd, int *inode_out) {
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);
    task_fd_t *f = fd_used(fd);
    if (!f) {
        if (fd >= 0 && fd <= 2) return syscall_errno(POSIX_EINVAL);
        return syscall_errno(POSIX_EBADF);
    }
    if (f->src == TFD_INITRD) return syscall_errno(POSIX_EROFS);
    if (f->src != TFD_BKFS) return syscall_errno(POSIX_EINVAL);
    if (!task_fd_rights_cap_ok(cur, fd, f)) return syscall_errno(POSIX_EBADF);
    *inode_out = f->bkfs_inode;
    return 0;
}

static uint64_t sys_fchmod(int fd, uint32_t mode) {
    if (mode > 07777u) return syscall_errno(POSIX_EINVAL);
    int inode = -1;
    uint64_t ready = metadata_fd_inode(fd, &inode);
    if (ready != 0) return ready;
    task_t *cur = sched_current();
    int result = bkfs_chmod_inode_for(inode, mode, cur->cred);
    if (result == BKFS_OK) return 0;
    if (result == BKFS_ENOENT) return syscall_errno(POSIX_ENOENT);
    if (result == BKFS_EINVAL) return syscall_errno(POSIX_EACCES);
    return syscall_errno(bkfs_posix_errno(result));
}

static uint64_t sys_fchown(int fd, uint32_t uid, uint32_t gid) {
    int inode = -1;
    uint64_t ready = metadata_fd_inode(fd, &inode);
    if (ready != 0) return ready;
    task_t *cur = sched_current();
    int result = bkfs_chown_inode_for(inode, uid, gid, cur->cred);
    if (result == BKFS_OK) return 0;
    if (result == BKFS_ENOENT) return syscall_errno(POSIX_ENOENT);
    if (result == BKFS_EINVAL) return syscall_errno(POSIX_EACCES);
    return syscall_errno(bkfs_posix_errno(result));
}

static uint64_t sys_fchmodat(int dirfd, const char *user_path, uint32_t mode,
                             int flags) {
    if (flags & ~POSIX_AT_SYMLINK_NOFOLLOW) return syscall_errno(POSIX_EINVAL);
    if (mode > 07777u) return syscall_errno(POSIX_EINVAL);
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);
    if (path[0] == 0) return syscall_errno(POSIX_ENOENT);
    rc = flat_dirfd_ok(dirfd, path);
    if (rc < 0) return syscall_errno(-rc);
    const char *name = path;
    while (*name == '/') name++;
    if (*name == 0) return syscall_errno(POSIX_EINVAL);
    if (initrd_find(name)) return syscall_errno(POSIX_EROFS);

    int result = bkfs_chmod_for(name, mode, cur->cred);
    if (result == BKFS_OK) return 0;
    if (result == BKFS_ENOENT) return syscall_errno(POSIX_ENOENT);
    if (result == BKFS_EINVAL) return syscall_errno(POSIX_EACCES);
    return syscall_errno(bkfs_posix_errno(result));
}

static uint64_t sys_fchownat(int dirfd, const char *user_path, uint32_t uid,
                             uint32_t gid, int flags) {
    if (flags & ~POSIX_AT_SYMLINK_NOFOLLOW) return syscall_errno(POSIX_EINVAL);
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);
    if (path[0] == 0) return syscall_errno(POSIX_ENOENT);
    rc = flat_dirfd_ok(dirfd, path);
    if (rc < 0) return syscall_errno(-rc);
    const char *name = path;
    while (*name == '/') name++;
    if (*name == 0) return syscall_errno(POSIX_EINVAL);
    if (initrd_find(name)) return syscall_errno(POSIX_EROFS);

    int result = bkfs_chown_for(name, uid, gid, cur->cred);
    if (result == BKFS_OK) return 0;
    if (result == BKFS_ENOENT) return syscall_errno(POSIX_ENOENT);
    if (result == BKFS_EINVAL) return syscall_errno(POSIX_EACCES);
    return syscall_errno(bkfs_posix_errno(result));
}

// BKFS stores no timestamps: accept the request for an existing file (and for
// a descriptor with AT_EMPTY_PATH) without changing anything. `times` is
// validated like Linux so a bad pointer still faults.
static uint64_t sys_utimensat(int dirfd, const char *user_path,
                              const posix_timespec_t *user_times, int flags) {
    if (flags & ~(POSIX_AT_SYMLINK_NOFOLLOW | POSIX_AT_EMPTY_PATH))
        return syscall_errno(POSIX_EINVAL);
    if (user_times &&
        !posix_user_range_ok((uint64_t)(uintptr_t)user_times,
                             2 * sizeof(posix_timespec_t)))
        return syscall_errno(POSIX_EFAULT);

    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    if (!user_path) {
        if (!(flags & POSIX_AT_EMPTY_PATH)) return syscall_errno(POSIX_EFAULT);
        if (!fd_used(dirfd)) return syscall_errno(POSIX_EBADF);
        return 0;
    }

    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);
    if (path[0] == 0) return syscall_errno(POSIX_ENOENT);
    rc = flat_dirfd_ok(dirfd, path);
    if (rc < 0) return syscall_errno(-rc);
    const char *name = path;
    while (*name == '/') name++;
    if (*name == 0) return syscall_errno(POSIX_EISDIR);
    if (initrd_find(name)) return syscall_errno(POSIX_EROFS);
    if (bkfs_open(name) < 0) return syscall_errno(POSIX_ENOENT);
    return 0;
}

// ------------------------------------------------------------------
// Filesystem capacity (statfs/fstatfs) and the unsupported namespace calls
// ------------------------------------------------------------------
static void statfs_zero(posix_statfs_t *st) {
    uint8_t *bytes = (uint8_t *)st;
    for (uint32_t i = 0; i < sizeof(*st); i++) bytes[i] = 0;
}

static void statfs_fill_bkfs(posix_statfs_t *st) {
    uint64_t total_blocks = 0, free_blocks = 0;
    uint64_t total_inodes = 0, free_inodes = 0;
    uint32_t block_size = 512;
    (void)bkfs_statfs(&total_blocks, &free_blocks, &total_inodes,
                      &free_inodes, &block_size);
    statfs_zero(st);
    st->f_type = (int64_t)POSIX_STATFS_MAGIC_BKFS;
    st->f_bsize = (int64_t)block_size;
    st->f_blocks = total_blocks;
    st->f_bfree = free_blocks;
    st->f_bavail = free_blocks;
    st->f_files = total_inodes;
    st->f_ffree = free_inodes;
    st->f_fsid[0] = (int32_t)POSIX_DEV_BKFS;
    st->f_namelen = POSIX_STATFS_NAMELEN;
    st->f_frsize = (int64_t)block_size;
}

static void statfs_fill_initrd(posix_statfs_t *st) {
    uint64_t bytes = 0;
    int count = initrd_count();
    for (int i = 0; i < count; i++) {
        const initrd_file_t *file = initrd_get(i);
        if (file) bytes += file->size;
    }
    statfs_zero(st);
    st->f_type = (int64_t)POSIX_STATFS_MAGIC_INITRD;
    st->f_bsize = 512;
    st->f_blocks = (bytes + 511u) / 512u;
    st->f_files = (uint64_t)count;
    st->f_fsid[0] = (int32_t)POSIX_DEV_INITRD;
    st->f_namelen = POSIX_STATFS_NAMELEN;
    st->f_frsize = 512;
}

static void statfs_fill_pseudo(posix_statfs_t *st) {
    statfs_zero(st);
    st->f_type = (int64_t)POSIX_STATFS_MAGIC_PSEUDO;
    st->f_bsize = 512;
    st->f_frsize = 512;
}

static uint64_t statfs_copy_out(posix_statfs_t *user_st,
                                const posix_statfs_t *st) {
    if (copy_to_user(user_st, st, sizeof(*st)) < 0)
        return syscall_errno(POSIX_EFAULT);
    return 0;
}

static uint64_t sys_statfs(const char *user_path, posix_statfs_t *user_st) {
    if (!user_st) return syscall_errno(POSIX_EFAULT);
    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);

    const char *name = path;
    while (*name == '/') name++;
    posix_statfs_t st;
    if (*name == 0) statfs_fill_bkfs(&st);            // the root is BKFS
    else if (initrd_find(name)) statfs_fill_initrd(&st);
    else if (bkfs_open(name) >= 0) statfs_fill_bkfs(&st);
    else return syscall_errno(POSIX_ENOENT);
    return statfs_copy_out(user_st, &st);
}

static uint64_t sys_fstatfs(int fd, posix_statfs_t *user_st) {
    if (!user_st) return syscall_errno(POSIX_EFAULT);
    task_fd_t *f = fd_used(fd);
    posix_statfs_t st;
    if (!f) {
        if (fd >= 0 && fd <= 2) statfs_fill_pseudo(&st);
        else return syscall_errno(POSIX_EBADF);
    } else if (f->src == TFD_BKFS || f->src == TFD_DIR) {
        statfs_fill_bkfs(&st);
    } else if (f->src == TFD_INITRD) {
        statfs_fill_initrd(&st);
    } else {
        statfs_fill_pseudo(&st);                      // console/pipes/sockets
    }
    return statfs_copy_out(user_st, &st);
}

// The flat root has no directory inodes: mkdir reports EEXIST for a name that
// is taken and EOPNOTSUPP otherwise, which is what a libc expects from a
// filesystem that cannot hold directories.
static uint64_t sys_mkdirat(int dirfd, const char *user_path, uint32_t mode) {
    if ((mode & ~07777u) != 0) return syscall_errno(POSIX_EINVAL);
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);
    if (path[0] == 0) return syscall_errno(POSIX_ENOENT);
    rc = flat_dirfd_ok(dirfd, path);
    if (rc < 0) return syscall_errno(-rc);

    const char *name = path;
    while (*name == '/') name++;
    if (*name == 0) return syscall_errno(POSIX_EEXIST);
    if (initrd_find(name) || bkfs_open(name) >= 0)
        return syscall_errno(POSIX_EEXIST);
    return syscall_errno(POSIX_EOPNOTSUPP);
}

static int flat_name_of(char *path, const char **name_out) {
    const char *name = path;
    while (*name == '/') name++;
    *name_out = name;
    return 0;
}

// Hard links need a second name for one inode, which BKFS does not have.
static uint64_t sys_linkat(int olddirfd, const char *user_old, int newdirfd,
                           const char *user_new, int flags) {
    if ((flags & ~POSIX_AT_EMPTY_PATH) != 0)
        return syscall_errno(POSIX_EINVAL);
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    char old_path[128], new_path[128];
    int rc = copy_user_path_errno(old_path, user_old, sizeof(old_path));
    if (rc < 0) return syscall_errno(-rc);
    rc = copy_user_path_errno(new_path, user_new, sizeof(new_path));
    if (rc < 0) return syscall_errno(-rc);
    if (old_path[0] == 0 || new_path[0] == 0)
        return syscall_errno(POSIX_ENOENT);
    rc = flat_dirfd_ok(olddirfd, old_path);
    if (rc < 0) return syscall_errno(-rc);
    rc = flat_dirfd_ok(newdirfd, new_path);
    if (rc < 0) return syscall_errno(-rc);

    const char *old_name = old_path, *new_name = new_path;
    flat_name_of(old_path, &old_name);
    flat_name_of(new_path, &new_name);
    if (*old_name == 0 || *new_name == 0) return syscall_errno(POSIX_ENOENT);
    if (initrd_find(old_name)) return syscall_errno(POSIX_EROFS);
    if (bkfs_open(old_name) < 0) return syscall_errno(POSIX_ENOENT);
    if (initrd_find(new_name) || bkfs_open(new_name) >= 0)
        return syscall_errno(POSIX_EEXIST);
    return syscall_errno(POSIX_EOPNOTSUPP);
}

// Symlinks are not representable either, so creating one fails cleanly while
// reading a "link" reports EINVAL (not a symlink) like Linux does.
static uint64_t sys_symlinkat(const char *user_target, int newdirfd,
                              const char *user_link) {
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    char target[128], link_path[128];
    int rc = copy_user_path_errno(target, user_target, sizeof(target));
    if (rc < 0) return syscall_errno(-rc);
    if (target[0] == 0) return syscall_errno(POSIX_ENOENT);
    rc = copy_user_path_errno(link_path, user_link, sizeof(link_path));
    if (rc < 0) return syscall_errno(-rc);
    if (link_path[0] == 0) return syscall_errno(POSIX_ENOENT);
    rc = flat_dirfd_ok(newdirfd, link_path);
    if (rc < 0) return syscall_errno(-rc);

    const char *link_name = link_path;
    flat_name_of(link_path, &link_name);
    if (*link_name == 0) return syscall_errno(POSIX_EEXIST);
    if (initrd_find(link_name) || bkfs_open(link_name) >= 0)
        return syscall_errno(POSIX_EEXIST);
    return syscall_errno(POSIX_EOPNOTSUPP);
}

static uint64_t sys_readlinkat(int dirfd, const char *user_path, char *user_buf,
                               int buf_size) {
    if (!user_buf || buf_size <= 0) return syscall_errno(POSIX_EINVAL);
    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);
    if (path[0] == 0) return syscall_errno(POSIX_EINVAL);
    rc = flat_dirfd_ok(dirfd, path);
    if (rc < 0) return syscall_errno(-rc);

    const char *name = path;
    flat_name_of(path, &name);
    if (*name == 0 || initrd_find(name) || bkfs_open(name) >= 0)
        return syscall_errno(POSIX_EINVAL);
    return syscall_errno(POSIX_ENOENT);
}

// The process has no current directory: the flat root is the only place, so
// chdir("/") succeeds and every file is ENOTDIR.
static uint64_t sys_chdir(const char *user_path) {
    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);
    const char *name = path;
    flat_name_of(path, &name);
    if (*name == 0) return 0;
    if (initrd_find(name) || bkfs_open(name) >= 0)
        return syscall_errno(POSIX_ENOTDIR);
    return syscall_errno(POSIX_ENOENT);
}

static uint64_t sys_fchdir(int fd) {
    task_fd_t *f = fd_used(fd);
    if (!f) {
        if (fd >= 0 && fd <= 2) return syscall_errno(POSIX_ENOTDIR);
        return syscall_errno(POSIX_EBADF);
    }
    if (f->src == TFD_DIR) return 0;
    return syscall_errno(POSIX_ENOTDIR);
}

// ------------------------------------------------------------------
// POSIX-shaped descriptor and process syscalls (Roadmap 2.0 item 3)
// ------------------------------------------------------------------
// The legacy read/write/close return the bare -1 sentinel. A stock libc
// syscall layer expects -errno, so these variants translate the internal
// result and validate the user buffer up front.

static uint64_t posix_fd_ready(int fd) {
    if (fd < 0) return 0;
    if (fd <= 2) return 1;                 // implicit console descriptors
    return fd_used(fd) != 0;
}

static uint64_t sys_posix_read(int fd, void *user_buf, size_t len) {
    if (len != 0 && !posix_user_range_ok((uint64_t)(uintptr_t)user_buf, len))
        return syscall_errno(POSIX_EFAULT);
    if (!posix_fd_ready(fd)) return syscall_errno(POSIX_EBADF);
    task_fd_t *df = fd_used(fd);
    if (df && df->src == TFD_DIR) return syscall_errno(POSIX_EISDIR);
    uint64_t ret = sys_read(fd, user_buf, len);
    if ((int64_t)ret == IPC_EAGAIN) return syscall_errno(POSIX_EAGAIN);
    if ((int64_t)ret < 0)
        return syscall_errno(posix_fd_ready(fd) ? POSIX_EIO : POSIX_EBADF);
    return ret;
}

static uint64_t sys_posix_write(int fd, const void *user_buf, size_t len) {
    if (len != 0 && !posix_user_range_ok((uint64_t)(uintptr_t)user_buf, len))
        return syscall_errno(POSIX_EFAULT);
    if (!posix_fd_ready(fd)) return syscall_errno(POSIX_EBADF);
    uint64_t ret = sys_write(fd, user_buf, len);
    if ((int64_t)ret == IPC_EAGAIN) return syscall_errno(POSIX_EAGAIN);
    if ((int64_t)ret < 0)
        return syscall_errno(posix_fd_ready(fd) ? POSIX_EIO : POSIX_EBADF);
    return ret;
}

static uint64_t sys_posix_close(int fd) {
    if (fd < 0) return syscall_errno(POSIX_EBADF);
    // The console descriptors 0-2 have no slot to release; closing them is a
    // documented no-op (the implicit console path stays available).
    if (fd <= 2 && !fd_used(fd)) return 0;
    if (!fd_used(fd)) return syscall_errno(POSIX_EBADF);
    return sys_close(fd) == 0 ? 0 : syscall_errno(POSIX_EBADF);
}

static uint64_t sys_set_tid_address(void *user_tid) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    // Linux semantics: the word is cleared (and its futex woken) when this
    // thread exits. The robust list is stored by SYS_SET_ROBUST_LIST.
    cur->clear_child_tid = (uint64_t)(uintptr_t)user_tid;
    return cur->id;
}

static uint64_t sys_dup3(int oldfd, int newfd, int flags) {
    if ((flags & ~POSIX_O_CLOEXEC) != 0) return syscall_errno(POSIX_EINVAL);
    if (oldfd == newfd) return syscall_errno(POSIX_EINVAL);
    if (newfd < 0 || newfd >= TASK_MAX_FDS) return syscall_errno(POSIX_EBADF);
    if (!posix_fd_ready(oldfd)) return syscall_errno(POSIX_EBADF);
    uint64_t ret = sys_dup2(oldfd, newfd);
    if ((int64_t)ret < 0) return syscall_errno(POSIX_EBADF);
    if (flags & POSIX_O_CLOEXEC) {
        task_fd_t *f = fd_slot(newfd);
        if (f) f->fd_flags |= FD_FLAG_CLOEXEC;
    }
    return ret;
}

static uint64_t sys_kill(int64_t pid, int sig);

// dup(2): allocate the lowest free slot. The implicit console descriptors
// have no slot to share yet, so they cannot be duplicated (documented).
static uint64_t sys_dup(int oldfd) {
    if (!posix_fd_ready(oldfd)) return syscall_errno(POSIX_EBADF);
    if (oldfd <= 2) return syscall_errno(POSIX_EMFILE);
    int fd = fd_alloc_slot();
    if (fd < 0) return syscall_errno(POSIX_EMFILE);
    uint64_t ret = sys_dup2(oldfd, fd);
    return (int64_t)ret < 0 ? syscall_errno(POSIX_EMFILE) : ret;
}

// tkill(2): Brainix has no thread groups, so the task id is the pid.
static uint64_t sys_tkill(int tid, int sig) {
    return sys_kill(tid, sig);
}

// The PI lock word is updated with a kernel-side CAS, which bypasses the
// user-mode fault handler. Break COW first (fork marks pages read-only) and
// reject genuinely read-only mappings instead of taking a kernel data abort.
static int futex_prepare_write(task_t *cur, uint64_t addr) {
    if (mmu_cow_fault(task_ttbr0(cur), task_asid(cur), addr)) return 1;
    return mmu_user_page_writable(task_ttbr0(cur), addr);
}

// Priority-inheritance futexes. The kernel does not schedule by priority, so
// there is no actual inheritance; what is implemented is the Linux lock-word
// protocol musl's PTHREAD_PRIO_INHERIT mutexes rely on: 0 = free, the owner's
// tid in FUTEX_TID_MASK, FUTEX_WAITERS while contended, FUTEX_OWNER_DIED after
// a robust owner's death. LOCK_PI returns 0 after acquiring (keeping
// OWNER_DIED, which musl's follow-up trylock reports as EOWNERDEAD); the
// requeue-PI pair's waiter-moving semantics are still ENOSYS.
// Atomic compare-and-swap on a user word. The kernel's LL/SC sequence runs at
// EL1, and with PAN enabled (ARMv8.1+) an EL1 load/store from a user-accessible
// page faults unless PAN is cleared. SCTLR_EL1.SPAN=0 makes any exception
// entry set PAN again, so a preemption inside this window cannot leak an
// unprivileged access into the interrupted task.
static int user_cas_u32(uint32_t *uaddr, uint32_t *expected, uint32_t desired) {
    mmu_pan_off();
    int ok = __atomic_compare_exchange_n(uaddr, expected, desired, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    mmu_pan_on();
    return ok;
}

static int futex_pi_acquire(uint32_t *uaddr, uint32_t tid, int try_only) {
    for (int attempt = 0; attempt < 16; attempt++) {
        uint32_t word = 0;
        if (copy_from_user(&word, uaddr, sizeof(word)) < 0)
            return -POSIX_EFAULT;
        uint32_t own = word & POSIX_FUTEX_TID_MASK;
        if (own == tid) return -POSIX_EDEADLK;
        if (own == 0) {
            // A free word is acquirable even when a waiter published
            // FUTEX_WAITERS; the bit only describes contention, not ownership.
            uint32_t new_word = tid | (word & POSIX_FUTEX_OWNER_DIED);
            uint32_t expected = word;
            if (user_cas_u32(uaddr, &expected, new_word))
                return 0;
            continue;
        }
        if (try_only) return -POSIX_EBUSY;
        // Contended: publish the waiters bit, then let the caller block.
        uint32_t expected = word;
        (void)user_cas_u32(uaddr, &expected,
                           word | POSIX_FUTEX_WAITERS);
        break;
    }
    // Publish the waiters bit one last time so an owner that is about to
    // unlock sees us (a free word is safe: the unlock bumped the wake
    // generation, so the dispatcher retries this syscall).
    uint32_t final_word = 0;
    if (copy_from_user(&final_word, uaddr, sizeof(final_word)) == 0 &&
        (final_word & POSIX_FUTEX_TID_MASK)) {
        uint32_t expected = final_word;
        (void)user_cas_u32(uaddr, &expected,
                           final_word | POSIX_FUTEX_WAITERS);
    }
    return 1;
}

// FUTEX_UNLOCK_PI: clear the owner but leave FUTEX_WAITERS in place when a
// waiter published it, then wake one. The CAS loop makes the read of the
// waiters bit and the store atomic with respect to a waiter setting it, so the
// wakeup cannot be lost.
static uint64_t futex_pi_unlock(task_t *cur, uint32_t *uaddr) {
    uint32_t tid = (uint32_t)cur->id;
    for (int attempt = 0; attempt < 16; attempt++) {
        uint32_t word = 0;
        if (copy_from_user(&word, uaddr, sizeof(word)) < 0)
            return syscall_errno(POSIX_EFAULT);
        if ((word & POSIX_FUTEX_TID_MASK) != tid)
            return syscall_errno(POSIX_EPERM);
        uint32_t new_word = word & POSIX_FUTEX_WAITERS;
        uint32_t expected = word;
        if (!user_cas_u32(uaddr, &expected, new_word))
            continue;
        // Wake unconditionally: sched_futex_wake() also bumps the wake
        // generation, which is what makes a locker that lost a CAS race and
        // decided to block retry instead of sleeping on a now-free word.
        (void)sched_futex_wake((uint64_t)(uintptr_t)cur->mm,
                               (uint64_t)(uintptr_t)uaddr, 1,
                               POSIX_FUTEX_BITSET_MATCH_ANY);
        return 0;
    }
    return syscall_errno(POSIX_EAGAIN);
}

// futex(2): FUTEX_WAIT/WAIT_BITSET block the caller until a matching
// FUTEX_WAKE/WAKE_BITSET, the timeout, or a signal. The wait is a retried
// syscall: the value check and the waiter registration happen before the
// dispatcher blocks, and FUTEX_WAKE bumps the wake generation even when it
// finds no registered waiter, so a check-then-block race is retried instead of
// losing the wakeup (docs/threads-futex-audit.md). All futexes are per-mm, so
// the PRIVATE flag changes nothing. Priority-inheritance locks use the Linux
// owner-tid protocol without a priority boost; a robust mutex is plain futex
// plus the list walked by exit_robust_list() when its owner dies.
static uint64_t sys_futex(void *uaddr, int op, uint32_t val,
                          const posix_timespec_t *timeout, void *uaddr2,
                          uint32_t val3) {
    task_t *cur = sched_current();
    if (!cur || !cur->mm) return syscall_errno(POSIX_ESRCH);
    if (!uaddr || ((uintptr_t)uaddr & 3) != 0)
        return syscall_errno(POSIX_EINVAL);

    int cmd = op & POSIX_FUTEX_CMD_MASK;
    uint64_t mm_key = (uint64_t)(uintptr_t)cur->mm;
    uint64_t addr = (uint64_t)(uintptr_t)uaddr;
    uint32_t word = 0;

    if ((cmd == POSIX_FUTEX_LOCK_PI || cmd == POSIX_FUTEX_TRYLOCK_PI ||
         cmd == POSIX_FUTEX_UNLOCK_PI) &&
        !futex_prepare_write(cur, addr))
        return syscall_errno(POSIX_EFAULT);

    // A stale registration from an interrupted attempt must not make a later
    // wake hand this task a spurious wakeup.
    __atomic_store_n(&cur->futex_waiting, 0, __ATOMIC_RELEASE);

    switch (cmd) {
    case POSIX_FUTEX_WAIT:
    case POSIX_FUTEX_WAIT_BITSET: {
        if (cmd == POSIX_FUTEX_WAIT_BITSET && val3 == 0)
            return syscall_errno(POSIX_EINVAL);
        if (copy_from_user(&word, uaddr, sizeof(word)) < 0)
            return syscall_errno(POSIX_EFAULT);
        if (word != val) return syscall_errno(POSIX_EAGAIN);

        // A retry of this same call must not extend a relative timeout: the
        // deadline stored on the first attempt wins.
        uint64_t deadline = cur->futex_deadline_ns;
        if (timeout) {
            posix_timespec_t ts;
            uint64_t rel = 0;
            if (copy_from_user(&ts, timeout, sizeof(ts)) < 0) {
                cur->futex_deadline_ns = 0;
                return syscall_errno(POSIX_EFAULT);
            }
            if (posix_timespec_to_ns(&ts, &rel) < 0) {
                cur->futex_deadline_ns = 0;
                return syscall_errno(POSIX_EINVAL);
            }
            if (deadline == 0) {
                // FUTEX_WAIT takes a relative timeout, FUTEX_WAIT_BITSET an
                // absolute one (CLOCK_MONOTONIC unless CLOCK_REALTIME was
                // requested; both share this monotonic counter here).
                deadline = (cmd == POSIX_FUTEX_WAIT) ? now_ns() + rel : rel;
            }
        }
        uint64_t now = now_ns();
        if (deadline != 0 && now >= deadline) {
            cur->futex_deadline_ns = 0;
            return syscall_errno(POSIX_ETIMEDOUT);
        }
        cur->futex_deadline_ns = deadline;
        uint32_t bits = (cmd == POSIX_FUTEX_WAIT)
            ? POSIX_FUTEX_BITSET_MATCH_ANY : val3;
        sched_futex_wait_begin(mm_key, addr, bits, deadline);
        return SYSCALL_NANOSLEEP_PENDING;
    }
    case POSIX_FUTEX_WAKE:
    case POSIX_FUTEX_WAKE_BITSET: {
        if (cmd == POSIX_FUTEX_WAKE_BITSET && val3 == 0)
            return syscall_errno(POSIX_EINVAL);
        uint32_t bits = (cmd == POSIX_FUTEX_WAKE)
            ? POSIX_FUTEX_BITSET_MATCH_ANY : val3;
        return (uint64_t)sched_futex_wake(mm_key, addr, (int)val, bits);
    }
    case POSIX_FUTEX_LOCK_PI:
    case POSIX_FUTEX_TRYLOCK_PI: {
        int rc = futex_pi_acquire((uint32_t *)uaddr, (uint32_t)cur->id,
                                  cmd == POSIX_FUTEX_TRYLOCK_PI);
        if (rc <= 0) {
            cur->futex_deadline_ns = 0;
            return rc == 0 ? 0 : syscall_errno(-rc);
        }
        // Contended LOCK_PI: the timeout is an absolute CLOCK_REALTIME
        // timespec. Convert it once to a monotonic deadline so a retried
        // syscall does not restart it.
        uint64_t deadline = cur->futex_deadline_ns;
        if (timeout) {
            posix_timespec_t ts;
            uint64_t abs = 0;
            if (copy_from_user(&ts, timeout, sizeof(ts)) < 0) {
                cur->futex_deadline_ns = 0;
                return syscall_errno(POSIX_EFAULT);
            }
            if (posix_timespec_to_ns(&ts, &abs) < 0) {
                cur->futex_deadline_ns = 0;
                return syscall_errno(POSIX_EINVAL);
            }
            if (deadline == 0) {
                uint64_t realtime =
                    (uint64_t)rtc_epoch_seconds() * 1000000000ULL;
                if (abs <= realtime) {
                    cur->futex_deadline_ns = 0;
                    return syscall_errno(POSIX_ETIMEDOUT);
                }
                uint64_t delta = abs - realtime;
                uint64_t now = now_ns();
                if (now > UINT64_MAX - delta) {
                    cur->futex_deadline_ns = 0;
                    return syscall_errno(POSIX_EOVERFLOW);
                }
                deadline = now + delta;
            }
        }
        if (deadline != 0 && now_ns() >= deadline) {
            cur->futex_deadline_ns = 0;
            return syscall_errno(POSIX_ETIMEDOUT);
        }
        cur->futex_deadline_ns = deadline;
        sched_futex_wait_begin(mm_key, addr, POSIX_FUTEX_BITSET_MATCH_ANY,
                               deadline);
        return SYSCALL_NANOSLEEP_PENDING;
    }
    case POSIX_FUTEX_UNLOCK_PI:
        cur->futex_deadline_ns = 0;
        return futex_pi_unlock(cur, (uint32_t *)uaddr);
    case POSIX_FUTEX_REQUEUE:
    case POSIX_FUTEX_CMP_REQUEUE:
        // Condition variables use REQUEUE to move waiters between two words.
        // There is no priority/requeue machinery, so the waiters on both
        // words are woken instead; a spurious wakeup is allowed by futex.
        if (!uaddr2) return syscall_errno(POSIX_EINVAL);
        if (cmd == POSIX_FUTEX_CMP_REQUEUE) {
            if (copy_from_user(&word, uaddr, sizeof(word)) < 0)
                return syscall_errno(POSIX_EFAULT);
            if (word != val3) return syscall_errno(POSIX_EAGAIN);
        }
        (void)sched_futex_wake(mm_key, addr, (int)val,
                               POSIX_FUTEX_BITSET_MATCH_ANY);
        return (uint64_t)sched_futex_wake(mm_key,
                                          (uint64_t)(uintptr_t)uaddr2,
                                          (int)val,
                                          POSIX_FUTEX_BITSET_MATCH_ANY);
    default:
        // FUTEX_FD and the requeue-PI pair (WAIT_REQUEUE_PI/CMP_REQUEUE_PI).
        return syscall_errno(POSIX_ENOSYS);
    }
}

static uint64_t sys_set_robust_list(void *head, size_t len) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    // Linux's struct robust_list_head is {next, futex_offset, pending} = 24
    // bytes on AArch64. A null pointer clears the list, as musl does before
    // unmapping a detached thread's stack.
    if (len != 24) return syscall_errno(POSIX_EINVAL);
    cur->robust_list = (uint64_t)(uintptr_t)head;
    return 0;
}

// get_robust_list(2): report the caller's own list head and entry size. musl
// probes this before enabling robust mutexes, so a working answer is what
// makes PTHREAD_MUTEX_ROBUST available; ptrace-style access to another task
// is not supported.
static uint64_t sys_get_robust_list(int pid, uint64_t *user_head,
                                    size_t *user_len) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (pid != 0 && (uint64_t)pid != cur->id)
        return syscall_errno(POSIX_ESRCH);
    if (!user_head || !user_len) return syscall_errno(POSIX_EFAULT);
    uint64_t head = cur->robust_list;
    size_t len = 24;
    if (copy_to_user(user_head, &head, sizeof(head)) < 0)
        return syscall_errno(POSIX_EFAULT);
    if (copy_to_user(user_len, &len, sizeof(len)) < 0)
        return syscall_errno(POSIX_EFAULT);
    return 0;
}

static uint64_t sys_pipe2(int *user_fds, int flags) {
    const int accepted = POSIX_O_CLOEXEC | POSIX_O_NONBLOCK;
    if ((flags & ~accepted) != 0) return syscall_errno(POSIX_EINVAL);
    if (!user_fds ||
        !posix_user_range_ok((uint64_t)(uintptr_t)user_fds,
                             2 * sizeof(int)))
        return syscall_errno(POSIX_EFAULT);

    // sys_pipe() writes the pair straight into the user buffer; read it back
    // to tag the descriptors, and close them if that copy fails.
    if ((int64_t)sys_pipe(user_fds) < 0) return syscall_errno(POSIX_EMFILE);
    int kfds[2];
    if (copy_from_user(kfds, user_fds, sizeof(kfds)) < 0) {
        return syscall_errno(POSIX_EFAULT);
    }
    for (int i = 0; i < 2; i++) {
        task_fd_t *f = fd_slot(kfds[i]);
        if (!f) continue;
        if (flags & POSIX_O_CLOEXEC) f->fd_flags |= FD_FLAG_CLOEXEC;
        if (flags & POSIX_O_NONBLOCK) f->status_flags |= FD_STATUS_NONBLOCK;
    }
    return 0;
}

static uint64_t sys_stat(const char *user_path, posix_stat_t *user_st) {
    if (!user_st) return syscall_errno(POSIX_EFAULT);
    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);
    if (path[0] == 0) return syscall_errno(POSIX_ENOENT);

    posix_stat_t st;
    rc = stat_resolve_path(cur, path, &st);
    if (rc < 0) return syscall_errno(-rc);
    if (copy_to_user(user_st, &st, sizeof(st)) < 0)
        return syscall_errno(POSIX_EFAULT);
    return 0;
}

static uint64_t sys_fstat(int fd, posix_stat_t *user_st) {
    if (!user_st) return syscall_errno(POSIX_EFAULT);
    task_t *cur = sched_current();
    task_fd_t *f = fd_used(fd);
    posix_stat_t st;
    posix_time_t now = (posix_time_t)rtc_epoch_seconds();
    uint32_t uid = (cur && cur->cred) ? cur->cred->uid : 0;
    uint32_t gid = (cur && cur->cred) ? cur->cred->gid : 0;

    if (!f) {
        if (fd >= 0 && fd <= 2) {
            posix_stat_set(&st, POSIX_DEV_CONSOLE,
                           (uint64_t)(uint32_t)fd + 1,
                           POSIX_S_IFCHR | 0620u, 1, uid, gid, 0);
            posix_stat_set_time(&st, now, 0);
        } else {
            return syscall_errno(POSIX_EBADF);
        }
    } else if (f->src == TFD_INITRD) {
        if (!task_fd_rights_cap_ok(cur, fd, f))
            return syscall_errno(POSIX_EBADF);
        const initrd_file_t *file = (const initrd_file_t *)f->file;
        if (!file) return syscall_errno(POSIX_EIO);
        posix_stat_set(&st, POSIX_DEV_INITRD, initrd_file_ino(file),
                       POSIX_S_IFREG | 0444u, 1, 0, 0,
                       (int64_t)file->size);
        posix_stat_set_time(&st, now, 0);
    } else if (f->src == TFD_BKFS) {
        if (!task_fd_rights_cap_ok(cur, fd, f))
            return syscall_errno(POSIX_EBADF);
        uint32_t file_uid, file_gid, mode;
        if (bkfs_get_metadata(f->bkfs_inode, &file_uid, &file_gid,
                              &mode) != BKFS_OK)
            return syscall_errno(POSIX_EIO);
        int size = bkfs_size(f->bkfs_inode);
        if (size < 0) return syscall_errno(POSIX_EIO);
        posix_stat_set(&st, POSIX_DEV_BKFS,
                       (uint64_t)(uint32_t)f->bkfs_inode + 1,
                       POSIX_S_IFREG | (mode & 07777u), 1,
                       file_uid, file_gid, (int64_t)size);
        posix_stat_set_time(&st, now, 0);
    } else if (f->src == TFD_DIR) {
        // The flat root, reported like a Linux directory inode.
        posix_stat_set(&st, POSIX_DEV_INITRD, 1,
                       POSIX_S_IFDIR | 0555u, 2, uid, gid, 0);
        posix_stat_set_time(&st, now, 0);
    } else if (f->src == TFD_PIPE_READ || f->src == TFD_PIPE_WRITE) {
        posix_stat_set(&st, POSIX_DEV_PIPE,
                       (uint64_t)(uint32_t)f->pipe_idx + 1,
                       POSIX_S_IFIFO | 0600u, 1, uid, gid, 0);
        posix_stat_set_time(&st, now, 0);
    } else if (f->src == TFD_SOCKET || f->src == TFD_TCP) {
        uint64_t ino = f->src == TFD_SOCKET
            ? (uint64_t)(uint32_t)f->sock_idx + 1
            : (uint64_t)(uint32_t)f->tcp_idx + 1;
        posix_stat_set(&st, POSIX_DEV_SOCKET, ino,
                       POSIX_S_IFSOCK | 0600u, 1, uid, gid, 0);
        posix_stat_set_time(&st, now, 0);
    } else if (f->src == TFD_IPC) {
        if (f->vfs_proxy) return syscall_errno(POSIX_EBADF);
        posix_stat_set(&st, POSIX_DEV_IPC,
                       (uint64_t)(uint32_t)f->ipc_idx + 1,
                       POSIX_S_IFIFO | 0600u, 1, uid, gid, 0);
        posix_stat_set_time(&st, now, 0);
    } else {
        return syscall_errno(POSIX_EBADF);
    }

    if (copy_to_user(user_st, &st, sizeof(st)) < 0)
        return syscall_errno(POSIX_EFAULT);
    return 0;
}

static void uts_copy_field(char dst[POSIX_UTS_LEN], const char *src) {
    size_t i = 0;
    while (src && src[i] && i + 1 < POSIX_UTS_LEN) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

// fstatat(2): the flat namespace has no directories, so a relative path needs
// AT_FDCWD (a live descriptor is ENOTDIR) and an absolute path ignores dirfd.
static uint64_t sys_fstatat(int dirfd, const char *user_path,
                            posix_stat_t *user_st, int flags) {
    if (!user_st) return syscall_errno(POSIX_EFAULT);
    const int accepted = POSIX_AT_SYMLINK_NOFOLLOW | POSIX_AT_EMPTY_PATH;
    if ((flags & ~accepted) != 0) return syscall_errno(POSIX_EINVAL);

    task_t *cur = sched_current();
    if (!cur || !cur->cred) return syscall_errno(POSIX_EACCES);

    char path[128];
    int rc = copy_user_path_errno(path, user_path, sizeof(path));
    if (rc < 0) return syscall_errno(-rc);
    if (path[0] == 0) {
        if (flags & POSIX_AT_EMPTY_PATH) return sys_fstat(dirfd, user_st);
        return syscall_errno(POSIX_ENOENT);
    }
    if (path[0] != '/' && dirfd != POSIX_AT_FDCWD) {
        if (fd_io_valid(dirfd)) return syscall_errno(POSIX_ENOTDIR);
        return syscall_errno(POSIX_EBADF);
    }
    const char *name = path;
    while (*name == '/') name++;
    if (*name == 0) {
        // "/" is the root directory of the flat namespace.
        posix_stat_t st;
        posix_stat_set(&st, POSIX_DEV_BKFS, 1, POSIX_S_IFDIR | 0555u, 2,
                       0, 0, 0);
        posix_stat_set_time(&st, (posix_time_t)rtc_epoch_seconds(), 0);
        if (copy_to_user(user_st, &st, sizeof(st)) < 0)
            return syscall_errno(POSIX_EFAULT);
        return 0;
    }
    posix_stat_t st;
    rc = stat_resolve_path(cur, name, &st);
    if (rc < 0) return syscall_errno(-rc);
    if (copy_to_user(user_st, &st, sizeof(st)) < 0)
        return syscall_errno(POSIX_EFAULT);
    return 0;
}

static uint64_t sys_uname(posix_utsname_t *user_buf) {
    if (!user_buf) return syscall_errno(POSIX_EFAULT);
    posix_utsname_t uts;
    uint8_t *raw = (uint8_t *)&uts;
    for (size_t i = 0; i < sizeof(uts); i++) raw[i] = 0;
    uts_copy_field(uts.sysname, "Brainix");
    uts_copy_field(uts.nodename, "brainix");
    uts_copy_field(uts.release, "0.4");
    uts_copy_field(uts.version, "BrainixKernel");
    uts_copy_field(uts.machine, "aarch64");
    uts_copy_field(uts.domainname, "(none)");
    if (copy_to_user(user_buf, &uts, sizeof(uts)) < 0)
        return syscall_errno(POSIX_EFAULT);
    return 0;
}

static int clock_read(int clock_id, posix_timespec_t *out) {
    if (!posix_clock_supported(clock_id)) return -POSIX_EINVAL;
    if (clock_id == POSIX_CLOCK_REALTIME) {
        out->tv_sec = (posix_time_t)rtc_epoch_seconds();
        out->tv_nsec = 0;
        return 0;
    }
    posix_timespec_from_ns(now_ns(), out);
    return 0;
}

static uint64_t sys_clock_gettime(int clock_id, posix_timespec_t *user_ts) {
    if (!user_ts) return syscall_errno(POSIX_EFAULT);
    posix_timespec_t ts;
    int rc = clock_read(clock_id, &ts);
    if (rc < 0) return syscall_errno(-rc);
    if (copy_to_user(user_ts, &ts, sizeof(ts)) < 0)
        return syscall_errno(POSIX_EFAULT);
    return 0;
}

static uint64_t sys_clock_getres(int clock_id, posix_timespec_t *user_res) {
    if (!posix_clock_supported(clock_id))
        return syscall_errno(POSIX_EINVAL);
    if (!user_res) return 0;
    posix_timespec_t res;
    if (clock_id == POSIX_CLOCK_REALTIME) {
        res.tv_sec = 1;
        res.tv_nsec = 0;
    } else {
        uint64_t freq = cpu_counter_freq_hz();
        uint64_t ns = freq == 0 ? 1 : 1000000000ULL / freq;
        if (ns == 0) ns = 1;
        res.tv_sec = 0;
        res.tv_nsec = (int64_t)ns;
    }
    if (copy_to_user(user_res, &res, sizeof(res)) < 0)
        return syscall_errno(POSIX_EFAULT);
    return 0;
}

static void fill_random_bytes(uint8_t *dst, size_t len) {
    spinlock_irq_state_t irq_state =
        spinlock_lock_irqsave(&g_getrandom_lock);
    for (size_t i = 0; i < len;) {
        uint64_t value = random_u64();
        for (int j = 0; j < 8 && i < len; j++) {
            dst[i++] = (uint8_t)(value >> (8 * j));
        }
    }
    spinlock_unlock_irqrestore(&g_getrandom_lock, irq_state);
}

static uint64_t sys_getrandom(void *user_buf, uint64_t len,
                              unsigned int flags) {
    if (!posix_getrandom_flags_valid(flags))
        return syscall_errno(POSIX_EINVAL);
    if (len == 0) return 0;
    if (!user_buf) return syscall_errno(POSIX_EFAULT);
    // Bound a single request like a read(): callers loop for more.
    if (len > 512) len = 512;
    uint8_t kbuf[512];
    fill_random_bytes(kbuf, (size_t)len);
    if (copy_to_user(user_buf, kbuf, (size_t)len) < 0)
        return syscall_errno(POSIX_EFAULT);
    return len;
}

static uint64_t sys_nanosleep(const posix_timespec_t *user_req,
                              posix_timespec_t *user_rem) {
    // `rem` is filled from the saved argument only when a signal interrupts
    // the sleep (see sleep_report_remaining); a normal wake never writes it.
    (void)user_rem;
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);

    // Retry after a wakeup: the deadline is kept in the task so spurious
    // wakeups (UART, other blocked waiters) never restart the full sleep.
    if (cur->sleep_deadline_ns != 0) {
        if (now_ns() >= cur->sleep_deadline_ns) {
            cur->sleep_deadline_ns = 0;
            return 0;
        }
        return SYSCALL_NANOSLEEP_PENDING;
    }

    if (!user_req) return syscall_errno(POSIX_EFAULT);
    posix_timespec_t req;
    if (copy_from_user(&req, user_req, sizeof(req)) < 0)
        return syscall_errno(POSIX_EFAULT);
    if (!posix_timespec_valid(&req))
        return syscall_errno(POSIX_EINVAL);
    uint64_t duration_ns = 0;
    int rc = posix_timespec_to_ns(&req, &duration_ns);
    if (rc < 0) return syscall_errno(-rc);
    if (duration_ns == 0) return 0;

    uint64_t now = now_ns();
    if (now > UINT64_MAX - duration_ns)
        return syscall_errno(POSIX_EOVERFLOW);
    uint64_t deadline = now + duration_ns;
    if (deadline == 0) return syscall_errno(POSIX_EOVERFLOW);
    cur->sleep_deadline_ns = deadline;
    return SYSCALL_NANOSLEEP_PENDING;
}

// clock_nanosleep(clockid, flags, req, rem): relative or absolute sleep on a
// POSIX clock. The scheduler still sleeps on the monotonic timescale, so an
// absolute deadline is converted to monotonic (CLOCK_REALTIME has only
// one-second resolution here, so absolute realtime sleeps are quantised).
static uint64_t sys_clock_nanosleep(int clock_id, int flags,
                                    const posix_timespec_t *user_req) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (!posix_clock_supported(clock_id)) return syscall_errno(POSIX_EINVAL);
    if (flags & ~POSIX_TIMER_ABSTIME) return syscall_errno(POSIX_EINVAL);

    // Retry after a wakeup: the absolute monotonic deadline is kept in the
    // task so spurious wakeups never restart the full sleep.
    if (cur->sleep_deadline_ns != 0) {
        if (now_ns() >= cur->sleep_deadline_ns) {
            cur->sleep_deadline_ns = 0;
            return 0;
        }
        return SYSCALL_NANOSLEEP_PENDING;
    }

    if (!user_req) return syscall_errno(POSIX_EFAULT);
    posix_timespec_t req;
    if (copy_from_user(&req, user_req, sizeof(req)) < 0)
        return syscall_errno(POSIX_EFAULT);
    if (!posix_timespec_valid(&req))
        return syscall_errno(POSIX_EINVAL);
    uint64_t req_ns = 0;
    int rc = posix_timespec_to_ns(&req, &req_ns);
    if (rc < 0) return syscall_errno(-rc);

    uint64_t now = now_ns();
    uint64_t deadline;
    if (flags & POSIX_TIMER_ABSTIME) {
        uint64_t clock_now = clock_id == POSIX_CLOCK_REALTIME
            ? rtc_epoch_seconds() * 1000000000ULL : now;
        rc = posix_abs_deadline_to_mono(clock_now, now, req_ns, &deadline);
        if (rc < 0) return syscall_errno(-rc);
        if (rc == 0) return 0;               // already expired
    } else {
        if (req_ns == 0) return 0;
        if (now > UINT64_MAX - req_ns)
            return syscall_errno(POSIX_EOVERFLOW);
        deadline = now + req_ns;
    }
    if (deadline == 0) return syscall_errno(POSIX_EOVERFLOW);
    cur->sleep_deadline_ns = deadline;
    return SYSCALL_NANOSLEEP_PENDING;
}

// ------------------------------------------------------------------
// POSIX signals (Roadmap 2.0 item 3)
// ------------------------------------------------------------------
static uint64_t sys_rt_sigaction(int signo,
                                 const posix_sigaction_t *user_act,
                                 posix_sigaction_t *user_old,
                                 uint64_t sigsetsize) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (sigsetsize != sizeof(uint64_t)) return syscall_errno(POSIX_EINVAL);
    if (!posix_signal_valid(signo)) return syscall_errno(POSIX_EINVAL);
    if (signo == POSIX_SIGKILL || signo == POSIX_SIGSTOP)
        return syscall_errno(POSIX_EINVAL);

    posix_sigaction_t act;
    const posix_sigaction_t *act_ptr = 0;
    if (user_act) {
        if (copy_from_user(&act, user_act, sizeof(act)) < 0)
            return syscall_errno(POSIX_EFAULT);
        act_ptr = &act;
    }

    posix_sigaction_t old;
    int rc = signal_action_set(&cur->sig, signo, act_ptr, &old);
    if (rc < 0) return syscall_errno(-rc);

    if (user_old && copy_to_user(user_old, &old, sizeof(old)) < 0)
        return syscall_errno(POSIX_EFAULT);
    return 0;
}

static uint64_t sys_rt_sigprocmask(int how,
                                   const posix_sigset_t *user_set,
                                   posix_sigset_t *user_old,
                                   uint64_t sigsetsize) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (sigsetsize != sizeof(uint64_t)) return syscall_errno(POSIX_EINVAL);

    posix_sigset_t set;
    set.bits = 0;
    if (user_set) {
        if (copy_from_user(&set, user_set, sizeof(set)) < 0)
            return syscall_errno(POSIX_EFAULT);
    }

    uint64_t old = 0;
    int rc = signal_mask_set(&cur->sig, how, set.bits, &old);
    if (rc < 0) return syscall_errno(-rc);

    if (user_old) {
        posix_sigset_t out;
        out.bits = old;
        if (copy_to_user(user_old, &out, sizeof(out)) < 0)
            return syscall_errno(POSIX_EFAULT);
    }
    return 0;
}

static uint64_t sys_kill(int64_t pid, int signo) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (signo != 0 && !posix_signal_valid(signo))
        return syscall_errno(POSIX_EINVAL);

    // pid > 0 names one process; 0 is the caller's process group, -1 every
    // process the caller may signal, and < -1 the process group -pid.
    if (pid > 0) {
        if (signo == 0) {
            int rc = signal_probe((uint64_t)pid);
            if (rc < 0) return syscall_errno(-rc);
            return 0;
        }
        int rc = signal_send((uint64_t)pid, signo);
        if (rc < 0) return syscall_errno(-rc);
        return 0;
    }

    int skip_self = (pid == -1);
    uint64_t pgid = (pid == -1) ? 0 : (pid == 0 ? cur->pgid : (uint64_t)(-pid));
    int rc = (signo == 0)
        ? signal_probe_group(pgid, skip_self)
        : signal_send_group(pgid, signo, skip_self);
    if (rc < 0) return syscall_errno(-rc);
    return 0;
}

// ------------------------------------------------------------------
// Small libc surface: rusage/times, groups, sigaltstack, priorities, affinity
// ------------------------------------------------------------------
// Brainix does no CPU-time accounting, so rusage is all zeros (the same shape
// wait4() reports) and times() returns the monotonic tick count.
static uint64_t sys_getrusage(int who, posix_rusage_t *user_ru) {
    if (!user_ru) return syscall_errno(POSIX_EFAULT);
    if (who != POSIX_RUSAGE_SELF && who != POSIX_RUSAGE_CHILDREN &&
        who != POSIX_RUSAGE_THREAD)
        return syscall_errno(POSIX_EINVAL);
    posix_rusage_t zero = { 0 };
    if (copy_to_user(user_ru, &zero, sizeof(zero)) < 0)
        return syscall_errno(POSIX_EFAULT);
    return 0;
}

static uint64_t sys_times(posix_tms_t *user_tms) {
    posix_timespec_t now;
    if (clock_read(POSIX_CLOCK_MONOTONIC, &now) < 0)
        return syscall_errno(POSIX_EIO);
    int64_t ticks = now.tv_sec * POSIX_TICKS_PER_SECOND +
                    now.tv_nsec / (1000000000 / POSIX_TICKS_PER_SECOND);
    if (user_tms) {
        posix_tms_t tms = { 0 };
        if (copy_to_user(user_tms, &tms, sizeof(tms)) < 0)
            return syscall_errno(POSIX_EFAULT);
    }
    return (uint64_t)ticks;
}

// No supplementary groups: the count is always 0.
static uint64_t sys_posix_getgroups(int size, uint32_t *user_list) {
    if (size < 0) return syscall_errno(POSIX_EINVAL);
    // Nothing is ever written (the list is empty), so only a missing list for a
    // positive size is rejected.
    if (size > 0 && !user_list) return syscall_errno(POSIX_EFAULT);
    return 0;
}

// An alternate signal stack is accepted and validated, but SA_ONSTACK frames
// are not delivered yet, so a query always reports SS_DISABLE.
static uint64_t sys_sigaltstack(const posix_stack_t *user_ss,
                                posix_stack_t *user_old) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);

    posix_stack_t old = { 0 };
    old.ss_flags = POSIX_SS_DISABLE;
    if (user_old && copy_to_user(user_old, &old, sizeof(old)) < 0)
        return syscall_errno(POSIX_EFAULT);
    if (!user_ss) return 0;

    posix_stack_t ss;
    if (copy_from_user(&ss, user_ss, sizeof(ss)) < 0)
        return syscall_errno(POSIX_EFAULT);
    uint32_t flags = (uint32_t)ss.ss_flags;
    if ((flags & ~(uint32_t)(POSIX_SS_DISABLE | POSIX_SS_AUTODISARM)) != 0)
        return syscall_errno(POSIX_EINVAL);
    if (!(flags & POSIX_SS_DISABLE)) {
        if (!ss.ss_sp || ss.ss_size < POSIX_MINSIGSTKSZ)
            return syscall_errno(POSIX_EINVAL);
    }
    return 0;
}

// Priorities are not scheduled on: getpriority reports nice 0 the way Linux
// encodes it (20 - nice) and setpriority accepts a valid nice value.
static uint64_t sys_getpriority(int which, int who) {
    if (which != POSIX_PRIO_PROCESS && which != POSIX_PRIO_PGRP &&
        which != POSIX_PRIO_USER)
        return syscall_errno(POSIX_EINVAL);
    (void)who;
    return 20;
}

static uint64_t sys_setpriority(int which, int who, int prio) {
    if (which != POSIX_PRIO_PROCESS && which != POSIX_PRIO_PGRP &&
        which != POSIX_PRIO_USER)
        return syscall_errno(POSIX_EINVAL);
    if (prio < -20) prio = -20;
    if (prio > 19) prio = 19;
    (void)who;
    return 0;
}

static uint64_t cpu_affinity_mask(void) {
    uint32_t cpus = cpu_count();
    if (cpus == 0) cpus = 1;
    if (cpus >= 64) return ~0ULL;
    return (1ULL << cpus) - 1;
}

static uint64_t sys_sched_getaffinity(int pid, uint64_t size,
                                      uint64_t *user_mask) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (pid != 0 && (uint64_t)pid != cur->id)
        return syscall_errno(POSIX_ESRCH);
    if (!user_mask) return syscall_errno(POSIX_EFAULT);
    if (size < sizeof(uint64_t)) return syscall_errno(POSIX_EINVAL);
    uint64_t mask = cpu_affinity_mask();
    if (copy_to_user(user_mask, &mask, sizeof(mask)) < 0)
        return syscall_errno(POSIX_EFAULT);
    return sizeof(uint64_t);
}

static uint64_t sys_sched_setaffinity(int pid, uint64_t size,
                                      const uint64_t *user_mask) {
    task_t *cur = sched_current();
    if (!cur) return syscall_errno(POSIX_ESRCH);
    if (pid != 0 && (uint64_t)pid != cur->id)
        return syscall_errno(POSIX_ESRCH);
    if (!user_mask) return syscall_errno(POSIX_EFAULT);
    if (size < sizeof(uint64_t)) return syscall_errno(POSIX_EINVAL);
    uint64_t mask = 0;
    if (copy_from_user(&mask, user_mask, sizeof(mask)) < 0)
        return syscall_errno(POSIX_EFAULT);
    if ((mask & cpu_affinity_mask()) == 0) return syscall_errno(POSIX_EINVAL);
    return 0;
}

// Private mmap arena. Mappings live between USER_MMAP_BASE and USER_MMAP_MAX
// and are bump-allocated; munmap frees the pages but does not reuse the VA
// range yet. Anonymous mappings are zero pages; a file-backed MAP_PRIVATE
// mapping snapshots the file into private pages, so writes stay local and
// MAP_SHARED/fixed mappings are rejected.
static int mmap_region_ok(uint64_t va, uint64_t len) {
    if (va < USER_MMAP_BASE || va >= USER_MMAP_MAX || len == 0)
        return 0;
    return len <= USER_MMAP_MAX - va;
}

// Fill one page of a file-backed mapping. The page is already zeroed, so the
// region past EOF (and the tail of the last partial page) reads as zeros.
static int mmap_file_page(const task_fd_t *f, uint64_t file_offset,
                          uint8_t *pg) {
    if (f->src == TFD_BKFS) {
        int n = bkfs_read_at(f->bkfs_inode, (uint32_t)file_offset, pg,
                             (uint32_t)PAGE_SIZE);
        return n < 0 ? -POSIX_EIO : 0;
    }
    if (f->src == TFD_INITRD) {
        const initrd_file_t *file = (const initrd_file_t *)f->file;
        if (!file) return -POSIX_EIO;
        if (file_offset < file->size) {
            uint32_t avail = (uint32_t)(file->size - file_offset);
            if (avail > (uint32_t)PAGE_SIZE) avail = (uint32_t)PAGE_SIZE;
            for (uint32_t i = 0; i < avail; i++) pg[i] = file->data[i + file_offset];
        }
        return 0;
    }
    return -POSIX_ENODEV;
}

static uint64_t sys_mmap_locked(void *addr, uint64_t len, int prot,
                               int flags, int fd, int64_t offset) {
    task_t *cur = sched_current();
    if (!cur || !task_ttbr0(cur)) return syscall_errno(POSIX_ESRCH);
    if (!posix_mmap_prot_valid(prot)) return syscall_errno(POSIX_EINVAL);
    if (addr && ((uintptr_t)addr & (PAGE_SIZE - 1)) != 0)
        return syscall_errno(POSIX_EINVAL);

    task_fd_t *file_fd = 0;
    if (flags & POSIX_MAP_ANONYMOUS) {
        if (!posix_mmap_flags_supported(flags))
            return syscall_errno(POSIX_EINVAL);
        if (fd != -1 || offset != 0) return syscall_errno(POSIX_ENODEV);
    } else {
        if (!posix_mmap_file_flags_supported(flags))
            return syscall_errno(POSIX_EINVAL);
        if (offset < 0 || ((uint64_t)offset & (PAGE_SIZE - 1)) != 0)
            return syscall_errno(POSIX_EINVAL);
        file_fd = fd_used(fd);
        if (!file_fd) return syscall_errno(POSIX_EBADF);
        if (file_fd->src != TFD_BKFS && file_fd->src != TFD_INITRD)
            return syscall_errno(POSIX_ENODEV);
        if (!task_fd_rights_cap_ok(cur, fd, file_fd))
            return syscall_errno(POSIX_EBADF);
        int accmode = fd_status_flags(file_fd) & POSIX_O_ACCMODE;
        if (accmode == POSIX_O_WRONLY) return syscall_errno(POSIX_EACCES);
    }

    uint64_t rounded = 0;
    int rc = posix_page_round_up(len, PAGE_SIZE, &rounded);
    if (rc < 0) return syscall_errno(-rc);
    if (rounded == 0) return syscall_errno(POSIX_EINVAL);

    uint64_t va = cur->mm->mmap_base ? cur->mm->mmap_base : USER_MMAP_BASE;
    va = (va + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (!mmap_region_ok(va, rounded)) return syscall_errno(POSIX_ENOMEM);

    uint64_t end = va + rounded;
    uint64_t mapped = va;
    for (; mapped < end; mapped += PAGE_SIZE) {
        uint8_t *pg = (uint8_t *)phys_alloc_page();
        if (!pg) goto rollback;
        for (uint64_t j = 0; j < PAGE_SIZE; j++) pg[j] = 0;
        if (file_fd) {
            int fill = mmap_file_page(file_fd, (uint64_t)offset + (mapped - va),
                                      pg);
            if (fill < 0) {
                phys_free_page(pg);
                for (uint64_t undo = va; undo < mapped; undo += PAGE_SIZE)
                    (void)mmu_unmap_user_page(task_ttbr0(cur), undo, task_asid(cur));
                return syscall_errno(-fill);
            }
        }
        if (!mmu_map_user_page_prot(task_ttbr0(cur), mapped, KVA_TO_PA(pg),
                                    (uint32_t)prot, task_asid(cur))) {
            phys_free_page(pg);
            goto rollback;
        }
    }
    cur->mm->mmap_base = end;
    return va;

rollback:
    for (uint64_t undo = va; undo < mapped; undo += PAGE_SIZE)
        (void)mmu_unmap_user_page(task_ttbr0(cur), undo, task_asid(cur));
    return syscall_errno(POSIX_ENOMEM);
}

// Serialise mmap/munmap/mprotect between threads of one address space. The
// lock covers only the page-table and VA-cursor mutations; the fd/capability
// checks happen before it is taken.
static uint64_t sys_mmap(void *addr, uint64_t len, int prot, int flags,
                         int fd, int64_t offset) {
    task_t *cur = sched_current();
    if (!cur || !task_ttbr0(cur)) return syscall_errno(POSIX_ESRCH);
    spinlock_irq_state_t irq = spinlock_lock_irqsave(&cur->mm->lock);
    uint64_t result = sys_mmap_locked(addr, len, prot, flags, fd, offset);
    spinlock_unlock_irqrestore(&cur->mm->lock, irq);
    return result;
}

static uint64_t sys_munmap_locked(void *addr, uint64_t len) {
    task_t *cur = sched_current();
    uintptr_t start = (uintptr_t)addr;
    if (!cur || !task_ttbr0(cur)) return syscall_errno(POSIX_ESRCH);
    if (start == 0 || (start & (PAGE_SIZE - 1)) != 0)
        return syscall_errno(POSIX_EINVAL);

    uint64_t rounded = 0;
    int rc = posix_page_round_up(len, PAGE_SIZE, &rounded);
    if (rc < 0) return syscall_errno(-rc);
    if (rounded == 0 || !mmap_region_ok((uint64_t)start, rounded))
        return syscall_errno(POSIX_EINVAL);

    uint64_t end = (uint64_t)start + rounded;
    for (uint64_t va = (uint64_t)start; va < end; va += PAGE_SIZE)
        (void)mmu_unmap_user_page(task_ttbr0(cur), va, task_asid(cur));
    return 0;
}

static uint64_t sys_munmap(void *addr, uint64_t len) {
    task_t *cur = sched_current();
    if (!cur || !task_ttbr0(cur)) return syscall_errno(POSIX_ESRCH);
    spinlock_irq_state_t irq = spinlock_lock_irqsave(&cur->mm->lock);
    uint64_t result = sys_munmap_locked(addr, len);
    spinlock_unlock_irqrestore(&cur->mm->lock, irq);
    return result;
}

static uint64_t sys_mprotect_locked(void *addr, uint64_t len, int prot) {
    task_t *cur = sched_current();
    uintptr_t start = (uintptr_t)addr;
    if (!cur || !task_ttbr0(cur)) return syscall_errno(POSIX_ESRCH);
    if (start == 0 || (start & (PAGE_SIZE - 1)) != 0 ||
        !posix_mmap_prot_valid(prot))
        return syscall_errno(POSIX_EINVAL);

    uint64_t rounded = 0;
    int rc = posix_page_round_up(len, PAGE_SIZE, &rounded);
    if (rc < 0) return syscall_errno(-rc);
    if (rounded == 0 || !mmap_region_ok((uint64_t)start, rounded))
        return syscall_errno(POSIX_EINVAL);

    uint64_t end = (uint64_t)start + rounded;
    for (uint64_t va = (uint64_t)start; va < end; va += PAGE_SIZE) {
        // Break COW first when the new protection is writable; this is a
        // no-op for private (non-COW) pages.
        if (prot & POSIX_PROT_WRITE)
            (void)mmu_cow_fault(task_ttbr0(cur), task_asid(cur), va);
        if (!mmu_protect_user_page(task_ttbr0(cur), va, (uint32_t)prot,
                                   task_asid(cur)))
            return syscall_errno(POSIX_ENOMEM);
    }
    return 0;
}

static uint64_t sys_mprotect(void *addr, uint64_t len, int prot) {
    task_t *cur = sched_current();
    if (!cur || !task_ttbr0(cur)) return syscall_errno(POSIX_ESRCH);
    spinlock_irq_state_t irq = spinlock_lock_irqsave(&cur->mm->lock);
    uint64_t result = sys_mprotect_locked(addr, len, prot);
    spinlock_unlock_irqrestore(&cur->mm->lock, irq);
    return result;
}

static int copy_user_path(char *dst, const char *user_path, size_t capacity) {
    return copy_user_string(dst, user_path, capacity) && dst[0] != 0;
}

static uint64_t sys_chmod(const char *user_path, uint64_t mode) {
    task_t *cur = sched_current();
    char path[128];
    if (!cur || !cur->cred || mode > 07777u ||
        !copy_user_path(path, user_path, sizeof(path))) {
        return (uint64_t)-1;
    }
    return bkfs_chmod_for(path, (uint32_t)mode, cur->cred) == BKFS_OK
        ? 0 : (uint64_t)-1;
}

static int normalize_chown_id(uint64_t value, uint32_t *id) {
    if (value == UINT64_MAX || value == UINT32_MAX) {
        *id = UINT32_MAX;
        return 1;
    }
    if (value > BKFS_MAX_ID) return 0;
    *id = (uint32_t)value;
    return 1;
}

static uint64_t sys_chown(const char *user_path, uint64_t raw_uid,
                          uint64_t raw_gid) {
    task_t *cur = sched_current();
    char path[128];
    uint32_t uid, gid;
    if (!cur || !cur->cred ||
        !normalize_chown_id(raw_uid, &uid) ||
        !normalize_chown_id(raw_gid, &gid) ||
        (uid == UINT32_MAX && gid == UINT32_MAX) ||
        !copy_user_path(path, user_path, sizeof(path))) {
        return (uint64_t)-1;
    }
    return bkfs_chown_for(path, uid, gid, cur->cred) == BKFS_OK
        ? 0 : (uint64_t)-1;
}

static uint64_t sys_getgroups(int size, gid_t *user_groups) {
    task_t *cur = sched_current();
    if (!cur || !cur->cred || size < 0 ||
        cur->cred->supplementary_group_count > CRED_MAX_GROUPS) {
        return (uint64_t)-1;
    }
    uint32_t count = cur->cred->supplementary_group_count;
    if (size == 0) return count;
    if (!user_groups || (uint32_t)size < count) return (uint64_t)-1;
    if (count != 0 &&
        copy_to_user(user_groups, cur->cred->supplementary_groups,
                     count * sizeof(gid_t)) < 0) {
        return (uint64_t)-1;
    }
    return count;
}

static uint64_t sys_setgroups(int count, const gid_t *user_groups) {
    task_t *cur = sched_current();
    if (!cur || !cur->cred ||
        count < 0 || count > CRED_MAX_GROUPS ||
        (count != 0 && !user_groups)) {
        return (uint64_t)-1;
    }

    gid_t groups[CRED_MAX_GROUPS];
    if (count != 0 &&
        copy_from_user(groups, user_groups, (size_t)count * sizeof(gid_t)) < 0) {
        return (uint64_t)-1;
    }
    return cred_set_supplementary_groups(cur->cred, groups,
                                         (uint32_t)count)
        ? 0 : (uint64_t)-1;
}

// ---- Capability (CSpace) operations --------------------------------------
//
// Capability operations run against the calling task's own CSpace. The task
// can only derive attenuated children (child rights must be a subset of the
// parent's rights and the parent must grant CAP_RIGHT_DERIVE) and can only
// revoke/delete capabilities it holds CAP_RIGHT_REVOKE for. There is no path
// that mints new capabilities or widens rights, so a task can never exceed the
// rights of the capabilities the kernel handed it.

static uint64_t sys_cap_derive(uint64_t src, uint64_t rights) {
    task_t *cur = sched_current();
    // Reject out-of-range indexes on the full width before truncation so a
    // large user value cannot wrap into a valid slot. Rights are validated as
    // a full 64-bit value so a value with high bits set is rejected rather
    // than silently truncated to a different (still valid) rights set.
    if (!cur || !cur->cspace || src >= CSPACE_SIZE) return (uint64_t)-1;
    if ((rights & ~(uint64_t)CAP_RIGHT_ALL) != 0) return (uint64_t)-1;
    uint32_t out = 0;
    if (cap_derive(cur->cspace, (uint32_t)src, (uint32_t)rights, &out) != 0)
        return (uint64_t)-1;
    return (uint64_t)out;
}

static uint64_t sys_cap_revoke(uint64_t idx) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || idx >= CSPACE_SIZE) return (uint64_t)-1;
    // Capture the capability's type/object before revoking it, so a
    // CAP_TYPE_CRYPTO_KEY revoke can wipe exactly the key slot it owned and a
    // CAP_TYPE_SBUF revoke can tear down the buffer's mappings.
    cap_t c;
    if (cap_lookup(cur->cspace, (uint32_t)idx, &c) != 0) return (uint64_t)-1;
    int rc = cap_revoke(cur->cspace, (uint32_t)idx, CAP_RIGHT_REVOKE);
    if (rc != 0) return (uint64_t)-1;
    if (c.type == CAP_TYPE_CRYPTO_KEY)
        crypto_vault_purge_slot(cur->cspace, (uint32_t)c.object_ptr,
                                (uint32_t)idx, c.generation);
    if (c.type == CAP_TYPE_SBUF)
        sbuf_purge_slot(cur->cspace, c.object_ptr);
    if (c.type == CAP_TYPE_IPC_RING) {
        int role = ipc_ring_role_from_rights(c.rights);
        if (role >= 0 &&
            ipc_ring_purge_slot(cur->cspace, c.object_ptr,
                                (uint32_t)role) > 0)
            sched_wake_blocked();
    }
    return 0;
}

static uint64_t sys_cap_delete(uint64_t idx) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || idx >= CSPACE_SIZE) return (uint64_t)-1;
    cap_t c;
    if (cap_lookup(cur->cspace, (uint32_t)idx, &c) != 0) return (uint64_t)-1;
    int rc = cap_delete(cur->cspace, (uint32_t)idx, CAP_RIGHT_REVOKE);
    if (rc != 0) return (uint64_t)-1;
    if (c.type == CAP_TYPE_CRYPTO_KEY)
        crypto_vault_purge_slot(cur->cspace, (uint32_t)c.object_ptr,
                                (uint32_t)idx, c.generation);
    if (c.type == CAP_TYPE_SBUF)
        sbuf_purge_slot(cur->cspace, c.object_ptr);
    if (c.type == CAP_TYPE_IPC_RING) {
        int role = ipc_ring_role_from_rights(c.rights);
        if (role >= 0 &&
            ipc_ring_purge_slot(cur->cspace, c.object_ptr,
                                (uint32_t)role) > 0)
            sched_wake_blocked();
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Telemetry and read-only introspection (BKOS System Monitor / Crypto Vault).
// The summary is safe for any task; the process table is a copy of scheduler
// state; capability introspection is limited to the caller's own CSpace, so a
// task can never enumerate another task's authority. New calls return -errno.
// ---------------------------------------------------------------------------
static uint64_t sys_sysinfo(uint64_t ubuf, uint64_t len) {
    if (!ubuf || len < sizeof(brainix_sysinfo_t)) return -POSIX_EINVAL;
    task_t *cur = sched_current();
    brainix_sysinfo_t info;
    sysinfo_collect(&info, cur ? cur->cspace : 0);
    if (copy_to_user((void *)(uintptr_t)ubuf, &info, sizeof(info)) < 0)
        return -POSIX_EFAULT;
    return 0;
}

static uint64_t sys_procinfo(uint64_t index, uint64_t ubuf, uint64_t len) {
    if (!ubuf || len < sizeof(brainix_proc_t)) return -POSIX_EINVAL;
    if (index > 0xFFFFu) return -POSIX_ENOENT;
    brainix_proc_t p;
    if (sysinfo_proc((uint32_t)index, &p) != 0) return -POSIX_ENOENT;
    if (copy_to_user((void *)(uintptr_t)ubuf, &p, sizeof(p)) < 0)
        return -POSIX_EFAULT;
    return 0;
}

static uint64_t sys_capinfo(uint64_t slot, uint64_t ubuf, uint64_t len) {
    if (!ubuf || len < sizeof(brainix_capinfo_t)) return -POSIX_EINVAL;
    if (slot >= CSPACE_SIZE) return -POSIX_EINVAL;
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return -POSIX_EINVAL;
    brainix_capinfo_t c;
    if (sysinfo_cap(cur->cspace, (uint32_t)slot, &c) != 0)
        return -POSIX_ENOENT;
    if (copy_to_user((void *)(uintptr_t)ubuf, &c, sizeof(c)) < 0)
        return -POSIX_EFAULT;
    return 0;
}

static uint64_t sys_cap_rights(uint64_t idx) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || idx >= CSPACE_SIZE) return (uint64_t)-1;
    cap_t c;
    if (cap_lookup(cur->cspace, (uint32_t)idx, &c) != 0) return (uint64_t)-1;
    return (uint64_t)c.rights;
}

// Validate a device-resource access against the calling task's CSpace. The
// capability must be a live MMIO/DMA_BUF capability that grants `access_right`
// and whose bounded range covers [offset, offset+len); the returned physical
// address is what the driver uses. This is the MMIO/DMA capability gate: a
// driver can only touch the device bytes its capability covers, with only the
// rights it was granted.
static uint64_t sys_dev_access(uint64_t cap_idx, uint64_t offset, uint64_t len,
                               uint64_t access_right) {
    task_t *cur = sched_current();
    // Reject out-of-range index and non-READ/WRITE rights on the full width
    // before truncation so a large user value cannot wrap into a valid slot or
    // silently change the requested rights.
    if (!cur || !cur->cspace || cap_idx >= CSPACE_SIZE) return (uint64_t)-1;
    if (access_right == 0 ||
        (access_right & ~(uint64_t)(CAP_RIGHT_READ | CAP_RIGHT_WRITE)) != 0)
        return (uint64_t)-1;
    return cap_resource_access(cur->cspace, (uint32_t)cap_idx, offset, len,
                               (uint32_t)access_right);
}

// ---------------------------------------------------------------------------
// Crypto Vault syscalls. The vault is gated by a CAP_TYPE_CRYPTO_KEY
// capability in the calling task's CSpace; each operation validates the
// handle (capability index + generation) and the required right inside the
// vault. Key material never crosses the user boundary.
// ---------------------------------------------------------------------------

static uint64_t sys_crypto_gen(uint64_t key_type, uint32_t *out_index,
                               uint64_t *out_gen) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || !out_index || !out_gen)
        return (uint64_t)-1;
    crypto_handle_t h;
    if (crypto_vault_generate(cur->cspace, (uint32_t)key_type, &h) != CRYPTO_OK)
        return (uint64_t)-1;
    if (copy_to_user(out_index, &h.index, sizeof(h.index)) < 0 ||
        copy_to_user(out_gen, &h.generation, sizeof(h.generation)) < 0) {
        // The handle could not be delivered, so the caller cannot use the key.
        // Destroy it rather than leaking a key + capability the task can never
        // reach (it would otherwise linger until task death).
        crypto_vault_destroy(cur->cspace, &h);
        return (uint64_t)-1;
    }
    return 0;
}

static uint64_t sys_crypto_mac(uint32_t index, uint64_t gen,
                               const uint8_t *msg, uint64_t msglen,
                               uint8_t *out) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || !msg || !out || msglen == 0 ||
        msglen > CRYPTO_MAX_DATA)
        return (uint64_t)-1;
    uint8_t kmsg[CRYPTO_MAX_DATA];
    uint8_t kmac[CRYPTO_MAC_SIZE];
    if (copy_from_user(kmsg, msg, (uint32_t)msglen) < 0)
        return (uint64_t)-1;
    crypto_handle_t h = { index, gen };
    if (crypto_vault_mac(cur->cspace, &h, kmsg, (uint32_t)msglen, kmac)
            != CRYPTO_OK)
        return (uint64_t)-1;
    if (copy_to_user(out, kmac, CRYPTO_MAC_SIZE) < 0)
        return (uint64_t)-1;
    return 0;
}

static uint64_t sys_crypto_verify(uint32_t index, uint64_t gen,
                                  const uint8_t *msg, uint64_t msglen,
                                  const uint8_t *mac, uint64_t maclen) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || !msg || !mac || msglen == 0 ||
        msglen > CRYPTO_MAX_DATA || maclen != CRYPTO_MAC_SIZE)
        return (uint64_t)-1;
    uint8_t kmsg[CRYPTO_MAX_DATA];
    uint8_t kmac[CRYPTO_MAC_SIZE];
    if (copy_from_user(kmsg, msg, (uint32_t)msglen) < 0 ||
        copy_from_user(kmac, mac, CRYPTO_MAC_SIZE) < 0)
        return (uint64_t)-1;
    crypto_handle_t h = { index, gen };
    return crypto_vault_verify(cur->cspace, &h, kmsg, (uint32_t)msglen,
                               kmac, CRYPTO_MAC_SIZE) == CRYPTO_OK ? 0
                                                                  : (uint64_t)-1;
}

static uint64_t sys_crypto_encdec(uint64_t op, uint32_t index, uint64_t gen,
                                  const uint8_t *nonce, const uint8_t *in,
                                  uint64_t len, uint8_t *out) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || !nonce || !in || !out || len == 0 ||
        len > CRYPTO_MAX_DATA)
        return (uint64_t)-1;
    uint8_t knonce[CRYPTO_NONCE_SIZE];
    uint8_t kin[CRYPTO_MAX_DATA];
    uint8_t kout[CRYPTO_MAX_DATA];
    if (copy_from_user(knonce, nonce, CRYPTO_NONCE_SIZE) < 0 ||
        copy_from_user(kin, in, (uint32_t)len) < 0)
        return (uint64_t)-1;
    crypto_handle_t h = { index, gen };
    int rc;
    if (op == SYS_CRYPTO_ENCRYPT)
        rc = crypto_vault_encrypt(cur->cspace, &h, knonce, kin,
                                  (uint32_t)len, kout);
    else
        rc = crypto_vault_decrypt(cur->cspace, &h, knonce, kin,
                                  (uint32_t)len, kout);
    if (rc != CRYPTO_OK) return (uint64_t)-1;
    if (copy_to_user(out, kout, (uint32_t)len) < 0)
        return (uint64_t)-1;
    return 0;
}

static uint64_t sys_crypto_destroy(uint32_t index, uint64_t gen) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    crypto_handle_t h = { index, gen };
    return crypto_vault_destroy(cur->cspace, &h) == CRYPTO_OK ? 0
                                                              : (uint64_t)-1;
}

// ---------------------------------------------------------------------------
// Shared zero-copy buffer syscalls. Each operation is gated on a live
// CAP_TYPE_SBUF capability in the calling task's CSpace (see sbuf.h). Mapping
// hands the task a window of the pinned buffer in its own address space, so
// user-space reads/writes go directly to the buffer with no kernel copy.
// ---------------------------------------------------------------------------

static uint64_t sys_sbuf_create(uint64_t len, uint64_t rights,
                                uint32_t *out_cap_idx) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || !out_cap_idx) return (uint64_t)-1;
    uint32_t cap_idx = 0;
    int rc = sbuf_create(cur->cspace, len, (uint32_t)rights, &cap_idx);
    if (rc != SBUF_OK) return (uint64_t)-1;
    if (copy_to_user(out_cap_idx, &cap_idx, sizeof(cap_idx)) < 0) {
        sbuf_destroy(cur->cspace, cap_idx);   // roll back the minted buffer
        return (uint64_t)-1;
    }
    return 0;
}

static uint64_t sys_sbuf_map(uint64_t cap_idx, uint64_t va, uint64_t offset,
                             uint64_t len, uint64_t access_right) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || !task_ttbr0(cur)) return (uint64_t)-1;
    uint64_t out_va = 0;
    int rc = sbuf_map(cur->cspace, (uint32_t)cap_idx, va, offset, len,
                      (uint32_t)access_right, task_ttbr0(cur), task_asid(cur),
                      &out_va);
    return rc == SBUF_OK ? 0 : (uint64_t)-1;
}

static uint64_t sys_sbuf_unmap(uint64_t va) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    return sbuf_unmap(cur->cspace, va) == SBUF_OK ? 0 : (uint64_t)-1;
}

static uint64_t sys_sbuf_access(uint64_t cap_idx, uint64_t offset,
                                uint64_t len, uint64_t access_right) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    int64_t base = sbuf_access(cur->cspace, (uint32_t)cap_idx, offset, len,
                               (uint32_t)access_right);
    return base < 0 ? (uint64_t)-1 : (uint64_t)base;
}

// Resolve the physical address of a live CAP_TYPE_MMIO / CAP_TYPE_DMA_BUF
// capability for the calling task (SYS_CAP_PA). The capability is the only
// authority: the kernel validates it is live, grants the requested right, and
// that [offset, offset+len) lies inside its bounded range, then returns
// object_ptr + offset. This lets an EL0 driver (gpud) derive the physical
// address of a kernel-owned DMA buffer it holds a capability for, so buffer
// access is capability-mediated rather than a raw address in a control block.
static uint64_t sys_cap_pa(uint64_t cap_idx, uint64_t offset,
                           uint64_t len, uint64_t access_right) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    uint64_t pa = cap_resource_access(cur->cspace, (uint32_t)cap_idx, offset,
                                      len, (uint32_t)access_right);
    return pa == UINT64_MAX ? (uint64_t)-1 : pa;
}

static uint64_t sys_sbuf_destroy(uint64_t cap_idx) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    return sbuf_destroy(cur->cspace, (uint32_t)cap_idx) == SBUF_OK ? 0
                                                                   : (uint64_t)-1;
}

// ---------------------------------------------------------------------------
// Zero-copy IPC ring syscalls (Roadmap 2.0 item 1). A ring is shared memory
// bound to two endpoint capabilities (producer: WRITE|REVOKE; consumer:
// READ|REVOKE) in the calling task's CSpace. The kernel never copies ring
// payload bytes: user space maps the shared pages directly and uses the
// lock-free SPSC protocol from include/ipc_ring_proto.h. SYS_IPC_RING_NOTIFY
// rings the doorbell and wakes any peer blocked in SYS_IPC_RING_WAIT; the
// wait syscall blocks via the scheduler wait generation (no lost wakeups) and
// reports IPC_RING_ECLOSED once the peer endpoint is gone.
// ---------------------------------------------------------------------------
static uint64_t sys_ipc_ring_create(uint64_t entries, uint64_t slot_size,
                                    uint32_t *out_caps) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || !out_caps) return (uint64_t)-1;
    // Reject values that would truncate before the module's validation.
    if (entries > UINT32_MAX || slot_size > UINT32_MAX) return (uint64_t)-1;
    uint32_t prod = 0, cons = 0;
    int rc = ipc_ring_create(cur->cspace, cur->cspace, (uint32_t)entries,
                             (uint32_t)slot_size, &prod, &cons);
    if (rc != IPC_RING_OK) return (uint64_t)-1;
    uint32_t caps[2] = { prod, cons };
    if (copy_to_user(out_caps, caps, sizeof(caps)) < 0) {
        // Roll back both endpoints so a failed copy never leaks pages/caps.
        (void)ipc_ring_destroy(cur->cspace, prod);
        (void)ipc_ring_destroy(cur->cspace, cons);
        return (uint64_t)-1;
    }
    return 0;
}

static uint64_t sys_ipc_ring_map(uint64_t cap_idx, uint64_t va) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || !task_ttbr0(cur) ||
        cap_idx >= CSPACE_SIZE)
        return (uint64_t)-1;
    uint64_t out_va = 0;
    int rc = ipc_ring_map(cur->cspace, (uint32_t)cap_idx, va,
                          task_ttbr0(cur), task_asid(cur), &out_va);
    return rc == IPC_RING_OK ? 0 : (uint64_t)-1;
}

static uint64_t sys_ipc_ring_unmap(uint64_t va) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    return ipc_ring_unmap(cur->cspace, va) == IPC_RING_OK ? 0
                                                          : (uint64_t)-1;
}

static uint64_t sys_ipc_ring_info(uint64_t cap_idx, void *user_info) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || !user_info || cap_idx >= CSPACE_SIZE)
        return (uint64_t)-1;
    ipc_ring_info_t info;
    int rc = ipc_ring_info(cur->cspace, (uint32_t)cap_idx, &info);
    if (rc != IPC_RING_OK) return (uint64_t)-1;
    if (copy_to_user(user_info, &info, sizeof(info)) < 0)
        return (uint64_t)-1;
    return 0;
}

static uint64_t sys_ipc_ring_notify(uint64_t cap_idx) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || cap_idx >= CSPACE_SIZE)
        return (uint64_t)-1;
    int rc = ipc_ring_notify(cur->cspace, (uint32_t)cap_idx);
    if (rc != IPC_RING_OK) return (uint64_t)-1;
    sched_wake_blocked();
    return 0;
}

static uint64_t sys_ipc_ring_wait(uint64_t cap_idx) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || cap_idx >= CSPACE_SIZE)
        return (uint64_t)-1;
    int rc = ipc_ring_wait_probe(cur->cspace, (uint32_t)cap_idx);
    return (uint64_t)(int64_t)rc;
}

static uint64_t sys_ipc_ring_destroy(uint64_t cap_idx) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || cap_idx >= CSPACE_SIZE)
        return (uint64_t)-1;
    int rc = ipc_ring_destroy(cur->cspace, (uint32_t)cap_idx);
    if (rc != IPC_RING_OK) return (uint64_t)-1;
    sched_wake_blocked();
    return 0;
}

// Return the logical CPU id this task is currently executing on. Used by the
// SMP multi-core stress harness to prove tasks actually run on APs.
static uint64_t sys_getcpu(void) {
    return (uint64_t)cpu_id();
}

// ---------------------------------------------------------------------------
// EL0 driver framework syscalls. A user-space driver maps a device MMIO window
// it holds a bounded CAP_TYPE_MMIO capability for (SYS_DEV_MAP), registers as
// the device IRQ handler (SYS_DEV_IRQ_REGISTER), and polls the IRQ counter
// (SYS_DEV_IRQ_COUNT) while touching the device registers through the mapped
// window. SYS_CAP_FIND lets the driver discover its device capability, and
// SYS_SERVICE_GEN lets it tell a first start from a supervisor restart.
// ---------------------------------------------------------------------------

// PL011 UART physical base. The IRQ-registration gate requires the caller to
// hold a live CAP_TYPE_MMIO whose bounded range covers this base.
#define DEV_UART_PA 0x09000000ULL

static uint64_t sys_dev_map(uint64_t cap_idx, uint64_t va, uint64_t offset,
                            uint64_t len, uint64_t access_right) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || !task_ttbr0(cur)) return (uint64_t)-1;
    if (!va || (va & 0xFFF) || (offset & 0xFFF) || (len & 0xFFF) || len == 0)
        return (uint64_t)-1;
    // Capability gate: live MMIO cap, required right, overflow-safe bounds;
    // returns the authorized device physical address (base + offset).
    uint64_t pa = cap_resource_access(cur->cspace, (uint32_t)cap_idx, offset,
                                      len, (uint32_t)access_right);
    if (pa == UINT64_MAX) return (uint64_t)-1;
    if (!mmu_map_user_device(task_ttbr0(cur), va, pa, len, task_asid(cur)))
        return (uint64_t)-1;
    return 0;
}

static uint64_t sys_dev_unmap(uint64_t va, uint64_t len) {
    task_t *cur = sched_current();
    if (!cur || !task_ttbr0(cur) || !va || (va & 0xFFF) ||
        len == 0 || (len & 0xFFF))
        return (uint64_t)-1;
    uint32_t pages = (uint32_t)(len >> 12);
    for (uint32_t i = 0; i < pages; i++) {
        if (!mmu_unmap_user_page(task_ttbr0(cur), va + (uint64_t)i * 0x1000,
                                 task_asid(cur)))
            return (uint64_t)-1;
    }
    return 0;
}

static uint64_t sys_dev_irq_register(uint64_t cap_idx) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    // Gate: the caller must hold a live CAP_TYPE_MMIO whose bounded range
    // covers the UART, so only the task the kernel granted the device to may
    // observe its interrupts.
    cap_t c;
    if (cap_lookup(cur->cspace, (uint32_t)cap_idx, &c) != 0) return (uint64_t)-1;
    if (c.type != CAP_TYPE_MMIO) return (uint64_t)-1;
    if (c.object_ptr > DEV_UART_PA || DEV_UART_PA >= c.object_ptr + c.range_len)
        return (uint64_t)-1;
    dev_irq_register_uart(cur);
    return 0;
}

// Write `len` bytes of a driver log message directly to the UART (bypassing the
// user console service, whose queue may be full while an unrelated task floods
// it). Gated on the caller holding ANY CAP_TYPE_MMIO capability (a device
// driver), so only an authorized driver — uartd with the UART window or netd
// with the virtio-net BAR — can write the serial log this way.
static uint64_t sys_dev_log(uint64_t user_buf, uint64_t len) {
    task_t *cur = sched_current();
    if (!cur || !user_buf || len == 0 || len > 256) return (uint64_t)-1;
    if (!cur->cspace || cap_find_by_type(cur->cspace, CAP_TYPE_MMIO) < 0)
        return (uint64_t)-1;
    char kbuf[256];
    if (copy_from_user(kbuf, (const void *)user_buf, len) < 0) return (uint64_t)-1;
    // Write the whole message as one atomic UART transaction: dev_log lines must
    // never interleave with a concurrent kernel uart_puts (they would corrupt
    // the exact marker substrings the smoke test greps for, e.g. uartd's
    // BRAINIX_DEVDRIVER_RUNNING / netd's BRAINIX_NETD_RUNNING).
    uart_write(kbuf, len);
    return len;
}

// Register the netd frame channel with the kernel. The caller must hold a
// CAP_TYPE_MMIO (the virtio-net BAR the kernel granted to netd), so only the
// device driver can attach a channel; `ring_pa` is the physical address of the
// netd_ring_t the driver allocated (a CAP_TYPE_SBUF it owns), `mac` is the MAC
// the driver read from the device config. The kernel reaches the ring through
// its high-half mapping (PA_TO_KVA). Called by netd on every start (including
// reincarnation), so a restarted instance re-attaches a fresh ring.
static uint64_t sys_net_ring_register(uint64_t ring_pa, uint64_t mac_ptr) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    if (cap_find_by_type(cur->cspace, CAP_TYPE_MMIO) < 0) return (uint64_t)-1;
    if (!ring_pa || (ring_pa & 0xFFF)) return (uint64_t)-1;
    uint8_t mac[VNET_MAC_LEN];
    for (int i = 0; i < VNET_MAC_LEN; i++) mac[i] = 0;
    if (mac_ptr && copy_from_user(mac, (const void *)mac_ptr,
                                  VNET_MAC_LEN) < 0)
        return (uint64_t)-1;
    vnet_ring_register(ring_pa, mac);
    return 0;
}

// Copy the write-once netd device control block (BAR physical base + virtio
// region offsets) to the caller. Gated on the caller holding a CAP_TYPE_MMIO,
// so only the device driver netd can fetch it; called by netd on every start
// (including reincarnation), so a restarted instance re-learns the device
// geometry without a persistent kernel-mapped control page.
static uint64_t sys_net_ctrl_get(uint64_t user_buf, uint64_t len) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    if (cap_find_by_type(cur->cspace, CAP_TYPE_MMIO) < 0) return (uint64_t)-1;
    if (!user_buf || len < sizeof(netd_ctrl_t)) return (uint64_t)-1;
    if (copy_to_user((void *)user_buf, &g_netd_ctrl,
                     sizeof(netd_ctrl_t)) < 0)
        return (uint64_t)-1;
    return sizeof(netd_ctrl_t);
}

// Register the blkd request/response channel with the kernel. The caller must
// hold a CAP_TYPE_MMIO (the virtio-blk BAR the kernel granted to blkd), so only
// the device driver can attach a channel; `ring_pa` is the physical address of
// the blkd_ring_t the driver allocated (a CAP_TYPE_SBUF it owns), `capacity` is
// the device capacity (in 512-byte sectors) the driver read from the device
// config. The kernel reaches the ring through its high-half mapping (PA_TO_KVA).
// Called by blkd on every start (including reincarnation), so a restarted
// instance re-attaches a fresh ring.
static uint64_t sys_blk_ring_register(uint64_t ring_pa, uint64_t capacity) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    if (cap_find_by_type(cur->cspace, CAP_TYPE_MMIO) < 0) return (uint64_t)-1;
    if (!ring_pa || (ring_pa & 0xFFF)) return (uint64_t)-1;
    blkd_ring_register(ring_pa, capacity, cur->id);
    return 0;
}

// Block until the block ring's req_idx differs from `expected`, or the
// timeout expires. Only the registered blkd task may call this. The syscall
// returns SYSCALL_NANOSLEEP_PENDING; the dispatcher blocks on the wake
// generation and rewinds ELR, so the check is repeated after every doorbell.
static uint64_t sys_blk_wait(uint64_t expected, uint64_t timeout_ns) {
    task_t *cur = sched_current();
    if (!cur) return -POSIX_ESRCH;
    if (cur->id != blk_owner_id()) return -POSIX_EPERM;
    uint64_t req = 0;
    if (blk_peek_req(&req) != 0) return -POSIX_ENODEV;
    if (req != expected) { cur->sleep_deadline_ns = 0; return 0; }
    if (cur->sleep_deadline_ns == 0 && timeout_ns)
        cur->sleep_deadline_ns = now_ns() + timeout_ns;
    if (cur->sleep_deadline_ns && now_ns() >= cur->sleep_deadline_ns) {
        cur->sleep_deadline_ns = 0;
        return -POSIX_ETIMEDOUT;
    }
    return SYSCALL_NANOSLEEP_PENDING;
}

static uint64_t sys_input_ring_register(uint64_t ring_pa) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    if (cap_find_by_type(cur->cspace, CAP_TYPE_MMIO) < 0) return (uint64_t)-1;
    if (!ring_pa || (ring_pa & 0xFFF)) return (uint64_t)-1;
    inputd_ring_register(ring_pa);
    return 0;
}

static uint64_t sys_input_ctrl_get(uint64_t user_buf, uint64_t len) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    if (cap_find_by_type(cur->cspace, CAP_TYPE_MMIO) < 0) return (uint64_t)-1;
    if (!user_buf || len < sizeof(inputd_ctrl_t)) return (uint64_t)-1;
    if (copy_to_user((void *)user_buf, &g_input_ctrl,
                     sizeof(inputd_ctrl_t)) < 0)
        return (uint64_t)-1;
    return sizeof(inputd_ctrl_t);
}

static uint64_t sys_gpu_ring_register(uint64_t ring_pa) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    if (cap_find_by_type(cur->cspace, CAP_TYPE_MMIO) < 0) return (uint64_t)-1;
    if (!ring_pa || (ring_pa & 0xFFF)) return (uint64_t)-1;
    gpu_ring_register(ring_pa);
    gpu_set_driver_task(cur);
    // The cursor bitmap is a kernel buffer gpud attaches as a virtio-gpu
    // resource backing; give the device a stage-2 window for it.
    gpu_map_cursor_smmu(cur);
    return 0;
}

// True when [pa, pa+len) lies inside a live CAP_TYPE_SBUF the caller owns with
// at least `need` rights. Used by SYS_GPU_PRESENT to prove that a compositor's
// WSI image is its own buffer before the kernel maps those pages into the GPU
// device's SMMU stream.
static int sbuf_cap_covers(cspace_t *cs, uint64_t pa, uint64_t len,
                           uint32_t need) {
    if (!cs || !pa || !len) return 0;
    for (uint32_t i = 0; i < CSPACE_SIZE; i++) {
        cap_t c;
        if (cap_lookup(cs, i, &c) != 0) continue;
        if (c.type != CAP_TYPE_SBUF) continue;
        if ((c.rights & need) != need) continue;
        if (pa < c.object_ptr) continue;
        uint64_t off = pa - c.object_ptr;
        if (off > c.range_len) continue;
        if (len <= c.range_len - off) return 1;
    }
    return 0;
}

static uint64_t sys_gpu_present(uint64_t user_buf, uint64_t len) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    if (cap_find_by_type(cur->cspace, CAP_TYPE_MMIO) < 0) return (uint64_t)-1;
    if (!user_buf || len < sizeof(gpu_present_req_t)) return (uint64_t)-1;
    gpu_present_req_t req;
    if (copy_from_user((void *)&req, (void *)user_buf,
                       sizeof(gpu_present_req_t)) < 0)
        return (uint64_t)-1;
    // Validate the geometry and clamp the damage to the image.
    if (!req.w || !req.h || !req.stride || req.stride < req.w * 4 ||
        req.resource_id == 0) return (uint64_t)-1;
    int dw = req.dw, dh = req.dh;
    if (dw <= 0 || dh <= 0) { dw = (int)req.w; dh = (int)req.h; }
    int x = req.x, y = req.y;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x + dw > (int)req.w) dw = (int)req.w - x;
    if (y + dh > (int)req.h) dh = (int)req.h - y;
    if (dw <= 0 || dh <= 0) return 0;
    // The scanout image must be the caller's own zero-copy buffer. Validate it
    // against the caller's CAP_TYPE_SBUF before the GPU device is allowed to
    // DMA-read it: without this a compositor could name any physical address
    // and have gpud attach it as virtio-gpu backing.
    uint64_t img_bytes = (uint64_t)req.h * (uint64_t)req.stride;
    if (!sbuf_cap_covers(cur->cspace, req.fb_pa, img_bytes,
                         CAP_RIGHT_READ))
        return (uint64_t)-1;
    // Map the image into the GPU device's stage-2 window. gpud's stream is
    // bound; compositord owns no stream, so the GPU driver task is the target.
    task_t *gd = gpu_driver_task();
    if (gd) (void)smmu_dma_add(gd, req.fb_pa, img_bytes);
    if (!gpu_present_fb(req.fb_pa, req.w, req.h, req.stride,
                        req.resource_id, x, y, dw, dh))
        return (uint64_t)-1;   // ring busy: the present was not queued
    // The compositor now owns the scanout: the kernel records damage only.
    fb_set_external_present(1);
    return 0;
}

// Framebuffer damage/geometry for the compositor. The compositor is the
// external scanout owner: it polls this call (consume=1) and copies/presents
// only the returned damage rect. Gated on the display authority (a MMIO
// capability today; see AUD-007 for the dedicated display capability).
static uint64_t sys_fb_info(uint64_t ubuf, uint64_t len, uint64_t consume) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return -POSIX_EINVAL;
    if (cap_find_by_type(cur->cspace, CAP_TYPE_MMIO) < 0)
        return -POSIX_EPERM;
    if (!ubuf || len < sizeof(brainix_fb_info_t)) return -POSIX_EINVAL;
    brainix_fb_info_t info;
    fb_damage_take(&info, consume != 0);
    if (copy_to_user((void *)(uintptr_t)ubuf, &info, sizeof(info)) < 0)
        return -POSIX_EFAULT;
    return 0;
}

// Map the kernel-owned framebuffer read-only into the caller. The compositor
// uses this to composite the GUI's desktop (the root surface) into its WSI
// image. The mapping is Normal-WB cacheable (DESC_PAGE_USER_RO, MAIR idx 0),
// the same attributes as the fb VMO, so reads are coherent with the GUI's
// writes. Gated on CAP_TYPE_MMIO (the compositor's bounded BAR authority).
static uint64_t sys_gpu_fb_map(uint64_t va, uint64_t len) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || !task_ttbr0(cur)) return (uint64_t)-1;
    if (cap_find_by_type(cur->cspace, CAP_TYPE_MMIO) < 0) return (uint64_t)-1;
    uint64_t fb_size = (uint64_t)g_gpud_ctrl.fb_pages * 4096;
    if (!g_gpud_ctrl.fb_pa || !g_gpud_ctrl.fb_pages || !fb_size)
        return (uint64_t)-1;
    if (!va || (va & 0xFFF) || len != fb_size || (len & 0xFFF))
        return (uint64_t)-1;
    uint32_t pages = g_gpud_ctrl.fb_pages;
    uint64_t fb_pa = g_gpud_ctrl.fb_pa;
    for (uint32_t i = 0; i < pages; i++) {
        if (!mmu_map_user_page_prot(task_ttbr0(cur), va + (uint64_t)i * 4096,
                                    fb_pa + (uint64_t)i * 4096,
                                    VM_READ, task_asid(cur)))
            return (uint64_t)-1;
    }
    return 0;
}

static uint64_t sys_gpu_ctrl_get(uint64_t user_buf, uint64_t len) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    if (cap_find_by_type(cur->cspace, CAP_TYPE_MMIO) < 0) return (uint64_t)-1;
    if (!user_buf || len < sizeof(gpud_ctrl_t)) return (uint64_t)-1;
    if (copy_to_user((void *)user_buf, &g_gpud_ctrl,
                     sizeof(gpud_ctrl_t)) < 0)
        return (uint64_t)-1;
    return sizeof(gpud_ctrl_t);
}

// Copy the write-once blkd device control block (BAR physical base + virtio
// region offsets) to the caller. Gated on the caller holding a CAP_TYPE_MMIO,
// so only the device driver blkd can fetch it; called by blkd on every start
// (including reincarnation), so a restarted instance re-learns the device
// geometry without a persistent kernel-mapped control page.
static uint64_t sys_blk_ctrl_get(uint64_t user_buf, uint64_t len) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace) return (uint64_t)-1;
    if (cap_find_by_type(cur->cspace, CAP_TYPE_MMIO) < 0) return (uint64_t)-1;
    if (!user_buf || len < sizeof(blkd_ctrl_t)) return (uint64_t)-1;
    if (copy_to_user((void *)user_buf, &g_blkd_ctrl,
                     sizeof(blkd_ctrl_t)) < 0)
        return (uint64_t)-1;
    return sizeof(blkd_ctrl_t);
}

static uint64_t sys_dev_irq_count(void) {
    task_t *cur = sched_current();
    if (!cur) return 0;
    return __atomic_load_n(&cur->dev_irq_count, __ATOMIC_ACQUIRE);
}

static uint64_t sys_service_gen(void) {
    task_t *cur = sched_current();
    if (!cur) return 0;
    return service_gen_for_task(cur->id);
}

static uint64_t sys_cap_find(uint64_t type) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || type == CAP_TYPE_NONE) return (uint64_t)-1;
    int idx = cap_find_by_type(cur->cspace, (cap_type_t)type);
    return idx < 0 ? (uint64_t)-1 : (uint64_t)idx;
}

// Find the nth live capability of a type. A driver handed several capabilities
// of the same type (inputd gets two CAP_TYPE_MMIO — one per BAR) addresses them
// in mint order: cap_find_n(type, 0) is the first, cap_find_n(type, 1) the
// second, and so on.
static uint64_t sys_cap_find_n(uint64_t type, uint64_t index) {
    task_t *cur = sched_current();
    if (!cur || !cur->cspace || type == CAP_TYPE_NONE ||
        index >= CSPACE_SIZE)
        return (uint64_t)-1;
    int idx = cap_find_n_by_type(cur->cspace, (cap_type_t)type,
                                 (uint32_t)index);
    return idx < 0 ? (uint64_t)-1 : (uint64_t)idx;
}

// ---------------------------------------------------------------------------
// Per-driver crash/reincarnation gate (user-visible).
//
// A drvcrash user program (run by the smoke harness after the boot-time and
// guest checks) issues SYS_DRV_CRASH_ARM to arm every EL0 driver to self-fault
// at once, then polls SYS_DRV_CRASH_POLL until each has been reincarnated by
// the supervisor with a fresh ring and an advanced generation. Arming from
// user space after boot is deterministic: the crash test can never race
// bkfs_init (blkd) or the boot-time network pings (netd) the way a boot-time
// kernel task could, because it runs only once boot is fully complete.
// ---------------------------------------------------------------------------
#define DRVCRASH_NDRV 4
static uint64_t g_drvcrash_gen[DRVCRASH_NDRV];   // before-gens per driver
static uint32_t g_drvcrash_done;                 // bitmask of reincarnated

static uint64_t sys_drv_crash_arm(void) {
    // Every driver must be registered (gen > 0) and live before we arm it, so
    // the before-gen comparison below cannot be satisfied by a driver that was
    // never started.
    if (service_gen_for_name("netd") == 0 || service_gen_for_name("blkd") == 0 ||
        service_gen_for_name("inputd") == 0 || service_gen_for_name("gpud") == 0)
        return (uint64_t)-1;
    if (!vnet_ready() || !blkd_ready() || !inputd_ready() || !gpu_ready())
        return (uint64_t)-1;

    g_drvcrash_done = 0;
    g_drvcrash_gen[0] = service_gen_for_name("netd");
    g_drvcrash_gen[1] = service_gen_for_name("blkd");
    g_drvcrash_gen[2] = service_gen_for_name("inputd");
    g_drvcrash_gen[3] = service_gen_for_name("gpud");

    int ok = vnet_crash_test() + blkd_crash_test() +
             inputd_crash_test() + gpud_crash_test();
    return ok == DRVCRASH_NDRV ? 0 : (uint64_t)-1;
}

static uint64_t sys_drv_crash_poll(void) {
    // A driver is "reincarnated" when its generation advanced past the
    // before-gen AND it has registered a fresh ring (so it re-fetched its
    // control block, re-mapped the BAR and re-allocated a ring — a runtime
    // proof of the same bounded MMIO/SBUF authority). The old ring is detached
    // in service_on_task_exit *before* the supervisor advances the generation,
    // so gen > before implies the old ring is gone and ready() only turns true
    // once the new instance re-registers.
    if (service_gen_for_name("netd") > g_drvcrash_gen[0] && vnet_ready())
        g_drvcrash_done |= 1u;
    if (service_gen_for_name("blkd") > g_drvcrash_gen[1] && blkd_ready())
        g_drvcrash_done |= 2u;
    if (service_gen_for_name("inputd") > g_drvcrash_gen[2] && inputd_ready())
        g_drvcrash_done |= 4u;
    if (service_gen_for_name("gpud") > g_drvcrash_gen[3] && gpu_ready())
        g_drvcrash_done |= 8u;
    return g_drvcrash_done;
}

// ---------------------------------------------------------------------------
// SMMU hardware fault-injection gate. The kernel queues a KMS present whose
// backing PA is deliberately outside the GPU stream's stage-2 windows; gpud
// programs the device with it, the SMMU rejects the transfer, and the fault
// path kills/reincarnates gpud. A pass requires BOTH an advanced gpud
// generation and a non-zero SMMU fault counter, so a driver that merely
// crashed for another reason cannot satisfy it.
// ---------------------------------------------------------------------------
static uint64_t g_smmu_fault_gen;
static int      g_smmu_fault_before;

static uint64_t sys_smmu_fault_arm(void) {
    if (!smmu_present() || !gpu_ready()) return (uint64_t)-19;  // -ENODEV
    uint64_t gen = service_gen_for_name("gpud");
    if (gen == 0) return (uint64_t)-19;
    g_smmu_fault_gen = gen;
    g_smmu_fault_before = smmu_fault_count();
    if (!gpu_smmu_fault_test()) return (uint64_t)-16;           // -EBUSY
    return 0;
}

static uint64_t sys_smmu_fault_poll(void) {
    if (service_gen_for_name("gpud") > g_smmu_fault_gen &&
        gpu_ready() && smmu_fault_count() > g_smmu_fault_before)
        return 1;
    return 0;
}

// Suspend a vfork parent inside clone(): block until the child execs or exits
// and rewind ELR so the SVC is retried, which is where clone() then reports
// the child id. Linux never interrupts a vfork parent, so a pending signal is
// left queued (its request flag is dropped) and the wait continues.
static uint64_t syscall_blk_block(uint64_t sp, uint64_t *f, task_t *cur,
                                  uint64_t wait_generation) {
    uint64_t saved_elr = f[0x100 / 8];
    uint64_t next_sp = sched_block_retry_gen(sp, wait_generation);
    if (next_sp == sp && f[0x100 / 8] == saved_elr) {
        if (cur) cur->sleep_deadline_ns = 0;
        f[0x100 / 8] -= 4;   // retry the wait
    }
    return next_sp;
}

static uint64_t syscall_vfork_block(uint64_t sp, uint64_t *f, task_t *cur,
                                    uint64_t wait_generation) {
    uint64_t saved_elr = f[0x100 / 8];
    uint64_t next_sp = sched_block_retry_gen(sp, wait_generation);
    if (next_sp == sp && f[0x100 / 8] == saved_elr) {
        if (cur) __atomic_store_n(&cur->sig.interrupt, 0, __ATOMIC_RELEASE);
        f[0x100 / 8] -= 4;
    }
    return next_sp;
}

uint64_t syscall_dispatch(uint64_t sp) {
    uint64_t *f  = (uint64_t *)sp;
    uint64_t nr  = f[8];
    uint64_t a0  = f[0];
    uint64_t a1  = f[1];
    uint64_t a2  = f[2];
    uint64_t a3  = f[3];
    uint64_t a4  = f[4];
    uint64_t a5  = f[5];
    uint64_t wait_generation = sched_wait_generation();
    task_t *cur = sched_current();
    if (syscall_take_interrupt(cur, f, nr)) return sp;
    if (nr == SYS_EXIT)    return do_exit(a0, sp);
    if (nr == SYS_EXIT_GROUP) return do_exit_group(a0, sp);
    if (nr == SYS_YIELD) {
        // Unlike blocking syscalls, yield resumes after the SVC instruction.
        // Clear in_syscall now so the task is preemptible as soon as it
        // returns to EL0, and supply the POSIX return value.
        f[0] = 0;
        task_t *cur = sched_current();
        if (cur) cur->in_syscall = 0;
        return sched_yield_from_frame(sp);
    }
    if (nr == SYS_FORK)    return sys_fork(sp);
    if (nr == SYS_CLONE) {
        uint64_t clone_sp = sys_clone((int)a0, (void *)a1, (int *)a2,
                                      (void *)a3, (int *)a4, sp);
        if (clone_sp == SYSCALL_NANOSLEEP_PENDING)
            return syscall_vfork_block(sp, f, cur, wait_generation);
        return clone_sp;
    }
    if (nr == SYS_EXEC) {
        uint64_t exec_result = sys_exec(sp, (const char *)a0,
                                        (const char *const *)a1);
        if (exec_result == (uint64_t)-1) {
            f[0] = exec_result;
            return sp;
        }
        return exec_result;
    }
    if (nr == SYS_EXECVE) {
        uint64_t exec_result = sys_execve(sp, (const char *)a0,
                                          (const char *const *)a1,
                                          (const char *const *)a2);
        // Success returns the saved frame pointer itself, which has the top
        // bit set on AArch64; compare against sp instead of testing the sign.
        if (exec_result != sp) {
            f[0] = exec_result;
            return sp;
        }
        return exec_result;
    }
    if (nr == SYS_WAIT)    return sys_wait(sp, (int)a0);

    // Legacy (< 89) syscalls keep the bare -1 sentinel their callers
    // test for; the POSIX block reports a real -ENOSYS for unknown
    // numbers so a stock libc can fall back or set errno.
    uint64_t ret = (nr >= 89) ? syscall_errno(POSIX_ENOSYS)
                               : (uint64_t)-1;
    if (nr == SYS_WRITE)    ret = sys_write((int)a0, (const void *)a1, (size_t)a2);
    if (nr == SYS_READ)     ret = sys_read((int)a0, (void *)a1, (size_t)a2);
    if (nr == SYS_OPEN_BACKEND) {
        task_t *current = sched_current();
        if (current && current->vfs_backend)
            ret = sys_open((const char *)a0, (int)a1);
    }
    if (nr == SYS_VFS_FD) ret = sys_vfs_fd((int)a0, (int)a1);
    if (nr == SYS_CLOSE)    ret = sys_close((int)a0);
    if (nr == SYS_FD_RESTRICT) ret = sys_fd_restrict((int)a0, a1);
    if (nr == SYS_BRK)      ret = sys_brk(a0);
    if (nr == SYS_READDIR)  ret = sys_readdir(sp, a0, (const char *)a1, a2);
    if (nr == SYS_PIPE)     ret = sys_pipe((const int *)a0);
    if (nr == SYS_IPC_PAIR)
        ret = sys_ipc_pair((int *)a0, IPC_RIGHT_ALL, IPC_RIGHT_ALL);
    if (nr == SYS_IPC_PAIR_RIGHTS)
        ret = sys_ipc_pair((int *)a0, a1, a2);
    if (nr == SYS_IPC_SEND) ret = sys_ipc_send((int)a0, (const void *)a1, a2);
    if (nr == SYS_IPC_RECV) ret = sys_ipc_recv((int)a0, (void *)a1, a2);
    if (nr == SYS_IPC_SEND_WAIT) ret = sys_ipc_send((int)a0, (const void *)a1, a2);
    if (nr == SYS_IPC_RECV_WAIT) ret = sys_ipc_recv((int)a0, (void *)a1, a2);
    if (nr == SYS_IPC_SEND_ENDPOINT)
        ret = sys_ipc_send_endpoint((int)a0, (const void *)a1, a2,
                                    (int)a3, a4);
    if (nr == SYS_IPC_RECV_ENDPOINT)
        ret = sys_ipc_recv_endpoint((int)a0, (void *)a1, a2,
                                    (int *)a3, (uint32_t *)a4);
    if (nr == SYS_IPC_SEND_FILE)
        ret = sys_ipc_send_file((int)a0, (const void *)a1, a2,
                                (int)a3, a4);
    if (nr == SYS_IPC_RECV_FILE)
        ret = sys_ipc_recv_file((int)a0, (void *)a1, a2,
                                (int *)a3, (uint32_t *)a4);
    if (nr == SYS_IPC_SEND_VFS)
        ret = sys_ipc_send_vfs((int)a0, (const void *)a1, a2,
                               (int)a3, a4);
    if (nr == SYS_IPC_RECV_VFS)
        ret = sys_ipc_recv_vfs((int)a0, (void *)a1, a2,
                               (int *)a3, (uint32_t *)a4);
    if (nr == SYS_DUP2)     ret = sys_dup2((int)a0, (int)a1);
    if (nr == SYS_SOCKET)   ret = sys_socket((int)a0, (int)a1, (int)a2);
    if (nr == SYS_BIND)     ret = sys_bind((int)a0, (uint16_t)a1);
    if (nr == SYS_SENDTO)   ret = sys_sendto((int)a0, (const void *)a1,
                                              a2, a3, (const uint8_t *)a4);
    if (nr == SYS_RECVFROM) ret = sys_recvfrom((int)a0, (void *)a1, a2,
                                               (uint16_t *)a3, (uint8_t *)a4);
    if (nr == SYS_CONNECT)  ret = sys_connect((int)a0, (const uint8_t *)a1,
                                              (uint16_t)a2);
    if (nr == SYS_SEND)     ret = sys_send((int)a0, (const void *)a1, (size_t)a2);
    if (nr == SYS_RECV)     ret = sys_recv((int)a0, (void *)a1, (size_t)a2);
    if (nr == SYS_GETUID)   ret = sys_getuid();
    if (nr == SYS_GETEUID)  ret = sys_geteuid();
    if (nr == SYS_GETGID)   ret = sys_getgid();
    if (nr == SYS_GETEGID)  ret = sys_getegid();
    if (nr == SYS_GETGROUPS) ret = sys_getgroups((int)a0, (gid_t *)a1);
    if (nr == SYS_SETGROUPS) ret = sys_setgroups((int)a0, (const gid_t *)a1);
    if (nr == SYS_CHMOD)    ret = sys_chmod((const char *)a0, a1);
    if (nr == SYS_CHOWN)    ret = sys_chown((const char *)a0, a1, a2);
    if (nr == SYS_IPC_MAP)  ret = sys_ipc_map((int)a0, a1);
    if (nr == SYS_CAP_DERIVE) ret = sys_cap_derive(a0, a1);
    if (nr == SYS_CAP_REVOKE) ret = sys_cap_revoke(a0);
    if (nr == SYS_CAP_DELETE) ret = sys_cap_delete(a0);
    if (nr == SYS_CAP_RIGHTS) ret = sys_cap_rights(a0);
    if (nr == SYS_DEV_ACCESS) ret = sys_dev_access(a0, a1, a2, a3);
    if (nr == SYS_CRYPTO_GEN) ret = sys_crypto_gen(a0, (uint32_t *)a1, (uint64_t *)a2);
    if (nr == SYS_CRYPTO_MAC) ret = sys_crypto_mac((uint32_t)a0, a1, (const uint8_t *)a2, a3, (uint8_t *)a4);
    if (nr == SYS_CRYPTO_VERIFY) ret = sys_crypto_verify((uint32_t)a0, a1, (const uint8_t *)a2, a3, (const uint8_t *)a4, f[5]);
    if (nr == SYS_CRYPTO_ENCRYPT) ret = sys_crypto_encdec(SYS_CRYPTO_ENCRYPT, (uint32_t)a0, a1, (const uint8_t *)a2, (const uint8_t *)a3, a4, (uint8_t *)f[5]);
    if (nr == SYS_CRYPTO_DECRYPT) ret = sys_crypto_encdec(SYS_CRYPTO_DECRYPT, (uint32_t)a0, a1, (const uint8_t *)a2, (const uint8_t *)a3, a4, (uint8_t *)f[5]);
    if (nr == SYS_CRYPTO_DESTROY) ret = sys_crypto_destroy((uint32_t)a0, a1);
    if (nr == SYS_SBUF_CREATE) ret = sys_sbuf_create(a0, a1, (uint32_t *)a2);
    if (nr == SYS_SBUF_MAP) ret = sys_sbuf_map(a0, a1, a2, a3, a4);
    if (nr == SYS_SBUF_UNMAP) ret = sys_sbuf_unmap(a0);
    if (nr == SYS_SBUF_ACCESS) ret = sys_sbuf_access(a0, a1, a2, a3);
    if (nr == SYS_SBUF_DESTROY) ret = sys_sbuf_destroy(a0);
    if (nr == SYS_GETCPU) ret = sys_getcpu();
    if (nr == SYS_DEV_MAP) ret = sys_dev_map(a0, a1, a2, a3, a4);
    if (nr == SYS_DEV_UNMAP) ret = sys_dev_unmap(a0, a1);
    if (nr == SYS_DEV_IRQ_REGISTER) ret = sys_dev_irq_register(a0);
    if (nr == SYS_DEV_IRQ_COUNT) ret = sys_dev_irq_count();
    if (nr == SYS_SERVICE_GEN) ret = sys_service_gen();
    if (nr == SYS_CAP_FIND) ret = sys_cap_find(a0);
    if (nr == SYS_DEV_LOG) ret = sys_dev_log(a0, a1);
    if (nr == SYS_NET_RING_REGISTER) ret = sys_net_ring_register(a0, a1);
    if (nr == SYS_NET_CTRL_GET) ret = sys_net_ctrl_get(a0, a1);
    if (nr == SYS_BLK_RING_REGISTER) ret = sys_blk_ring_register(a0, a1);
    if (nr == SYS_BLK_CTRL_GET) ret = sys_blk_ctrl_get(a0, a1);
    if (nr == SYS_CAP_FIND_N) ret = sys_cap_find_n(a0, a1);
    if (nr == SYS_INPUT_CTRL_GET) ret = sys_input_ctrl_get(a0, a1);
    if (nr == SYS_INPUT_RING_REGISTER) ret = sys_input_ring_register(a0);
    if (nr == SYS_GPU_CTRL_GET) ret = sys_gpu_ctrl_get(a0, a1);
    if (nr == SYS_GPU_RING_REGISTER) ret = sys_gpu_ring_register(a0);
    if (nr == SYS_GPU_PRESENT) ret = sys_gpu_present(a0, a1);
    if (nr == SYS_GPU_FB_MAP) ret = sys_gpu_fb_map(a0, a1);
    if (nr == SYS_DRV_CRASH_ARM) {
        ret = sys_drv_crash_arm();
        (void)sched_wake_blocked();
    }
    if (nr == SYS_DRV_CRASH_POLL) ret = sys_drv_crash_poll();
    if (nr == SYS_SMMU_FAULT_ARM) ret = sys_smmu_fault_arm();
    if (nr == SYS_SMMU_FAULT_POLL) ret = sys_smmu_fault_poll();
    if (nr == SYS_SYSINFO) ret = sys_sysinfo(a0, a1);
    if (nr == SYS_PROCINFO) ret = sys_procinfo(a0, a1, a2);
    if (nr == SYS_CAPINFO) ret = sys_capinfo(a0, a1, a2);
    if (nr == SYS_FB_INFO) ret = sys_fb_info(a0, a1, a2);
    if (nr == SYS_BLK_WAIT) {
        ret = sys_blk_wait(a0, a1);
        if (ret == SYSCALL_NANOSLEEP_PENDING)
            return syscall_blk_block(sp, f, cur, wait_generation);
    }
    if (nr == SYS_CAP_PA) ret = sys_cap_pa(a0, a1, a2, a3);
    if (nr == SYS_IPC_RING_CREATE)
        ret = sys_ipc_ring_create(a0, a1, (uint32_t *)a2);
    if (nr == SYS_IPC_RING_MAP) ret = sys_ipc_ring_map(a0, a1);
    if (nr == SYS_IPC_RING_UNMAP) ret = sys_ipc_ring_unmap(a0);
    if (nr == SYS_IPC_RING_INFO)
        ret = sys_ipc_ring_info(a0, (void *)a1);
    if (nr == SYS_IPC_RING_NOTIFY) ret = sys_ipc_ring_notify(a0);
    if (nr == SYS_IPC_RING_WAIT) ret = sys_ipc_ring_wait(a0);
    if (nr == SYS_IPC_RING_DESTROY) ret = sys_ipc_ring_destroy(a0);
    if (nr == SYS_GETPID) ret = sys_getpid();
    if (nr == SYS_GETPPID) ret = sys_getppid();
    if (nr == SYS_LSEEK) ret = sys_lseek((int)a0, (int64_t)a1, (int)a2);
    if (nr == SYS_STAT) ret = sys_stat((const char *)a0, (posix_stat_t *)a1);
    if (nr == SYS_FSTAT) ret = sys_fstat((int)a0, (posix_stat_t *)a1);
    if (nr == SYS_UNAME) ret = sys_uname((posix_utsname_t *)a0);
    if (nr == SYS_CLOCK_GETTIME)
        ret = sys_clock_gettime((int)a0, (posix_timespec_t *)a1);
    if (nr == SYS_CLOCK_GETRES)
        ret = sys_clock_getres((int)a0, (posix_timespec_t *)a1);
    if (nr == SYS_GETRANDOM)
        ret = sys_getrandom((void *)a0, a1, (unsigned int)a2);
    if (nr == SYS_NANOSLEEP)
        ret = sys_nanosleep((const posix_timespec_t *)a0,
                            (posix_timespec_t *)a1);
    if (nr == SYS_CLOCK_NANOSLEEP)
        ret = sys_clock_nanosleep((int)a0, (int)a1,
                                  (const posix_timespec_t *)a2);
    if (nr == SYS_MMAP)
        ret = sys_mmap((void *)a0, a1, (int)a2, (int)a3, (int)a4,
                       (int64_t)a5); // a5 = file offset
    if (nr == SYS_MUNMAP)
        ret = sys_munmap((void *)a0, a1);
    if (nr == SYS_MPROTECT)
        ret = sys_mprotect((void *)a0, a1, (int)a2);
    if (nr == SYS_RT_SIGACTION)
        ret = sys_rt_sigaction((int)a0, (const posix_sigaction_t *)a1,
                               (posix_sigaction_t *)a2, a3);
    if (nr == SYS_RT_SIGPROCMASK)
        ret = sys_rt_sigprocmask((int)a0, (const posix_sigset_t *)a1,
                                 (posix_sigset_t *)a2, a3);
    if (nr == SYS_KILL)
        ret = sys_kill((int64_t)a0, (int)a1);
    if (nr == SYS_FCNTL)  ret = sys_fcntl((int)a0, (int)a1, a2);
    if (nr == SYS_IOCTL)  ret = sys_ioctl((int)a0, a1, a2);
    if (nr == SYS_GETCWD) ret = sys_getcwd((char *)a0, (size_t)a1);
    if (nr == SYS_ACCESS) ret = sys_access((const char *)a0, (int)a1);
    if (nr == SYS_FACCESSAT) ret = sys_faccessat((int)a0, (const char *)a1,
                                                 (int)a2, (int)a3);
    if (nr == SYS_OPENAT) ret = sys_openat((int)a0, (const char *)a1,
                                           (int)a2, a3);
    if (nr == SYS_GETDENTS64)
        ret = sys_getdents64((int)a0, (void *)a1, (size_t)a2);
    if (nr == SYS_UNLINKAT) ret = sys_unlinkat((int)a0, (const char *)a1,
                                               (int)a2);
    if (nr == SYS_POLL) ret = sys_poll((posix_pollfd_t *)a0,
                                       (unsigned long)a1, (int)a2);
    if (nr == SYS_PPOLL) ret = sys_ppoll((posix_pollfd_t *)a0,
                                         (unsigned long)a1,
                                         (const posix_timespec_t *)a2,
                                         (const void *)a3);
    if (nr == SYS_WAIT4) ret = sys_wait4((int)a0, (int *)a1, (int)a2,
                                         (posix_rusage_t *)a3);
    if (nr == SYS_POSIX_GETUID) ret = sys_posix_getid(0);
    if (nr == SYS_POSIX_GETEUID) ret = sys_posix_getid(1);
    if (nr == SYS_POSIX_GETGID) ret = sys_posix_getid(2);
    if (nr == SYS_POSIX_GETEGID) ret = sys_posix_getid(3);
    if (nr == SYS_GETTID) ret = sys_gettid();
    if (nr == SYS_GETPGID) ret = sys_getpgid((int)a0);
    if (nr == SYS_SETPGID) ret = sys_setpgid((int)a0, (int)a1);
    if (nr == SYS_SETSID) ret = sys_setsid();
    if (nr == SYS_GETSID) ret = sys_getsid((int)a0);
    if (nr == SYS_GETRLIMIT)
        ret = sys_getrlimit((int)a0, (posix_rlimit_t *)a1);
    if (nr == SYS_SETRLIMIT)
        ret = sys_setrlimit((int)a0, (const posix_rlimit_t *)a1);
    if (nr == SYS_PRLIMIT64)
        ret = sys_prlimit64((int)a0, (int)a1, (const posix_rlimit_t *)a2,
                            (posix_rlimit_t *)a3);
    if (nr == SYS_UMASK) ret = sys_umask((int)a0);
    if (nr == SYS_FTRUNCATE) ret = sys_ftruncate((int)a0, (int64_t)a1);
    if (nr == SYS_TRUNCATE) ret = sys_truncate((const char *)a0, (int64_t)a1);
    if (nr == SYS_FSYNC || nr == SYS_FDATASYNC) ret = sys_fsync((int)a0);
    if (nr == SYS_SYNC) ret = 0;
    if (nr == SYS_RENAMEAT)
        ret = sys_renameat((int)a0, (const char *)a1, (int)a2,
                           (const char *)a3);
    if (nr == SYS_RENAMEAT2)
        ret = sys_renameat2((int)a0, (const char *)a1, (int)a2,
                            (const char *)a3, (int)a4);
    if (nr == SYS_FCHMOD) ret = sys_fchmod((int)a0, (uint32_t)a1);
    if (nr == SYS_FCHMODAT)
        ret = sys_fchmodat((int)a0, (const char *)a1, (uint32_t)a2, (int)a3);
    if (nr == SYS_FCHOWN)
        ret = sys_fchown((int)a0, (uint32_t)a1, (uint32_t)a2);
    if (nr == SYS_FCHOWNAT)
        ret = sys_fchownat((int)a0, (const char *)a1, (uint32_t)a2,
                           (uint32_t)a3, (int)a4);
    if (nr == SYS_UTIMENSAT)
        ret = sys_utimensat((int)a0, (const char *)a1,
                            (const posix_timespec_t *)a2, (int)a3);
    if (nr == SYS_STATFS)
        ret = sys_statfs((const char *)a0, (posix_statfs_t *)a1);
    if (nr == SYS_FSTATFS)
        ret = sys_fstatfs((int)a0, (posix_statfs_t *)a1);
    if (nr == SYS_MKDIRAT)
        ret = sys_mkdirat((int)a0, (const char *)a1, (uint32_t)a2);
    if (nr == SYS_LINKAT)
        ret = sys_linkat((int)a0, (const char *)a1, (int)a2,
                         (const char *)a3, (int)a4);
    if (nr == SYS_SYMLINKAT)
        ret = sys_symlinkat((const char *)a0, (int)a1, (const char *)a2);
    if (nr == SYS_READLINKAT)
        ret = sys_readlinkat((int)a0, (const char *)a1, (char *)a2, (int)a3);
    if (nr == SYS_CHDIR) ret = sys_chdir((const char *)a0);
    if (nr == SYS_FCHDIR) ret = sys_fchdir((int)a0);
    if (nr == SYS_GETRUSAGE)
        ret = sys_getrusage((int)a0, (posix_rusage_t *)a1);
    if (nr == SYS_TIMES) ret = sys_times((posix_tms_t *)a0);
    if (nr == SYS_POSIX_GETGROUPS)
        ret = sys_posix_getgroups((int)a0, (uint32_t *)a1);
    if (nr == SYS_SIGALTSTACK)
        ret = sys_sigaltstack((const posix_stack_t *)a0,
                              (posix_stack_t *)a1);
    if (nr == SYS_GETPRIORITY) ret = sys_getpriority((int)a0, (int)a1);
    if (nr == SYS_SETPRIORITY)
        ret = sys_setpriority((int)a0, (int)a1, (int)a2);
    if (nr == SYS_SCHED_GETAFFINITY)
        ret = sys_sched_getaffinity((int)a0, a1, (uint64_t *)a2);
    if (nr == SYS_SCHED_SETAFFINITY)
        ret = sys_sched_setaffinity((int)a0, a1, (const uint64_t *)a2);
    if (nr == SYS_WAITID) ret = sys_waitid((int)a0, (int)a1,
                                           (posix_siginfo_t *)a2, (int)a3,
                                           (posix_rusage_t *)a4);
    if (nr == SYS_POSIX_READ)
        ret = sys_posix_read((int)a0, (void *)a1, (size_t)a2);
    if (nr == SYS_POSIX_WRITE)
        ret = sys_posix_write((int)a0, (const void *)a1, (size_t)a2);
    if (nr == SYS_POSIX_CLOSE) ret = sys_posix_close((int)a0);
    if (nr == SYS_FSTATAT)
        ret = sys_fstatat((int)a0, (const char *)a1, (posix_stat_t *)a2,
                          (int)a3);
    if (nr == SYS_SET_TID_ADDRESS) ret = sys_set_tid_address((void *)a0);
    if (nr == SYS_DUP3) ret = sys_dup3((int)a0, (int)a1, (int)a2);
    if (nr == SYS_PIPE2) ret = sys_pipe2((int *)a0, (int)a1);
    if (nr == SYS_DUP) ret = sys_dup((int)a0);
    if (nr == SYS_TKILL) ret = sys_tkill((int)a0, (int)a1);
    if (nr == SYS_FUTEX)
        ret = sys_futex((void *)a0, (int)a1, (uint32_t)a2,
                        (const posix_timespec_t *)a3, (void *)a4,
                        (uint32_t)a5);
    // Only a blocking futex call keeps its deadline: the dispatcher retries the
    // SVC and must reuse it so a spurious wakeup cannot extend the timeout.
    // Every other return completes the call, so the deadline (and any waiter
    // registration) must be dropped. A stale deadline made the next futex call
    // on the same task believe its own timeout had already expired, which
    // turned a fresh 1 s FUTEX_WAIT into an immediate ETIMEDOUT.
    if (nr == SYS_FUTEX && ret != SYSCALL_NANOSLEEP_PENDING && cur) {
        cur->futex_deadline_ns = 0;
        __atomic_store_n(&cur->futex_waiting, 0, __ATOMIC_RELEASE);
    }
    if (nr == SYS_SET_ROBUST_LIST) ret = sys_set_robust_list((void *)a0, a1);
    if (nr == SYS_GET_ROBUST_LIST)
        ret = sys_get_robust_list((int)a0, (uint64_t *)a1, (size_t *)a2);
    if (nr == SYS_GETITIMER || nr == SYS_SETITIMER ||
        nr == SYS_SCHED_SETSCHEDULER || nr == SYS_SCHED_GETSCHEDULER ||
        nr == SYS_SCHED_GETPARAM || nr == SYS_RT_SIGQUEUEINFO)
        ret = syscall_errno(POSIX_ENOSYS);
    if (nr == SYS_READV)  ret = sys_readv((int)a0,
                                          (const posix_iovec_t *)a1, (int)a2);
    if (nr == SYS_WRITEV) ret = sys_writev((int)a0,
                                           (const posix_iovec_t *)a1, (int)a2);

    // nanosleep/clock_nanosleep store a per-task monotonic deadline and must
    // block until the timer IRQ advances it past that deadline; on wake the
    // SVC is retried (ELR rewound by sched_block_retry_gen), so no wakeup is
    // lost.
    if (ret == SYSCALL_NANOSLEEP_PENDING) {
        uint64_t saved_elr = f[0x100 / 8];
        uint64_t next_sp = sched_block_retry_gen(sp, wait_generation);
        if (next_sp == sp && f[0x100 / 8] == saved_elr) {
            if (syscall_take_interrupt(cur, f, nr)) {
                // An interrupted futex wait must not leave a deadline (or a
                // registration) behind for a later, unrelated futex call.
                if (nr == SYS_FUTEX && cur) {
                    cur->futex_deadline_ns = 0;
                    __atomic_store_n(&cur->futex_waiting, 0,
                                     __ATOMIC_RELEASE);
                }
                return sp;
            }
            if (nr == SYS_WAIT4 || nr == SYS_WAITID) {
                // A child's exit raced the decision to block (it posted
                // SIGCHLD, so the interrupt flag is set, but its default
                // action is to be ignored). Re-run the syscall instead of
                // reporting a spurious EINTR.
                f[0x100 / 8] -= 4;
                return sp;
            }
            sleep_report_remaining(cur, f, nr);
            f[0] = syscall_errno(POSIX_EINTR);
            return sp;
        }
        return next_sp;
    }

    // A blocking read of an empty pipe must sleep until a writer appends data
    // or closes its end. sys_read reports the empty state as EAGAIN; without
    // this the retry never happens and a stock libc (which treats EAGAIN as a
    // hard error) sees EOF/exec handshakes fail spuriously.
    int block_pipe_read = 0;
    if (cur && (int)a0 >= 0 &&
        ((nr == SYS_READ && (int64_t)ret == IPC_EAGAIN) ||
         ((nr == SYS_READV || nr == SYS_POSIX_READ) &&
          (int64_t)ret == -POSIX_EAGAIN))) {
        task_fd_t *pf = fd_used((int)a0);
        block_pipe_read = pf && pf->src == TFD_PIPE_READ &&
                          !fd_nonblocking((int)a0);
    }
    int block_ipc = (nr == SYS_IPC_SEND_WAIT ||
                     nr == SYS_IPC_RECV_WAIT) &&
                    (int64_t)ret == IPC_EAGAIN;
    // readv/writev return the POSIX -EAGAIN for the same condition, and a
    // retry re-issues the whole vector only when nothing was transferred.
    int block_console_read = ((nr == SYS_READ && (int64_t)ret == IPC_EAGAIN) ||
                              (nr == SYS_READV &&
                               (int64_t)ret == -POSIX_EAGAIN) ||
                              (nr == SYS_POSIX_READ &&
                               (int64_t)ret == -POSIX_EAGAIN)) &&
                             (int)a0 == 0 &&
                             g_console_ipc_idx >= 0 && cur &&
                             !cur->console_server && !cur->to_window &&
                             !fd_nonblocking((int)a0);
    int block_console_write = ((nr == SYS_WRITE && (int64_t)ret == IPC_EAGAIN) ||
                               (nr == SYS_WRITEV &&
                                (int64_t)ret == -POSIX_EAGAIN) ||
                               (nr == SYS_POSIX_WRITE &&
                                (int64_t)ret == -POSIX_EAGAIN)) &&
                              ((int)a0 == 1 || (int)a0 == 2) &&
                              g_console_ipc_idx >= 0 && cur &&
                              !cur->to_window &&
                              !fd_used((int)a0) &&
                              !fd_nonblocking((int)a0);
    int block_console_uart_read = nr == SYS_READ && (int)a0 == 0 &&
                                  a2 != 0 && ret == 0 && cur &&
                                  cur->console_server;
    // A ring wait that cannot make progress blocks until a doorbell notify or
    // peer close bumps the scheduler wake generation; the syscall is retried
    // on wake (sched_block_retry_gen rewinds ELR), so no wakeup is lost.
    int block_ring_wait = nr == SYS_IPC_RING_WAIT &&
                          (int64_t)ret == IPC_RING_AGAIN;
    if (block_ipc || block_console_read || block_console_write ||
        block_console_uart_read || block_ring_wait || block_pipe_read) {
        uint64_t saved_elr = f[0x100 / 8];
        uint64_t next_sp = sched_block_retry_gen(sp, wait_generation);
        // A signal may have arrived after the syscall returned EAGAIN but
        // before the task actually blocked. sched_block_retry_gen declines to
        // block in that case, so turn it into EINTR/restart now.
        if (next_sp == sp && f[0x100 / 8] == saved_elr &&
            syscall_take_interrupt(cur, f, nr))
            return sp;
        // If the scheduler rewound ELR to re-run the syscall after a wake
        // race, leave x0 (the first argument) untouched. Writing the EAGAIN
        // result there would make the retry use the return value as fd.
        if (next_sp == sp && f[0x100 / 8] == saved_elr) f[0] = ret;
        return next_sp;
    }
    f[0] = ret;
    return sp;
}
