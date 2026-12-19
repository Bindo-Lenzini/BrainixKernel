// BrainixKernel — task.c

#include <stdint.h>
#include <stddef.h>
#include "task.h"
#include "heap.h"
#include "physmem.h"
#include "mmu.h"
#include "elf.h"
#include "pipe.h"
#include "socket.h"
#include "tcp.h"
#include "ipc.h"
#include "bkfs.h"
#include "sched.h"
#include "fp.h"
#include "cryptovault.h"
#include "sbuf.h"
#include "ipc_ring.h"
#include "dev.h"
#include "smmu.h"
#include "random.h"
#include "pac.h"
#include "cpu.h"
#include <posix_abi.h>

#define FRAME_SIZE 0x120

static uint64_t g_next_id = 1;

extern void uart_puts(const char *s);

static void copy_name(task_t *t, const char *name) {
    int i = 0;
    if (name) {
        while (name[i] && i < TASK_NAME_MAX - 1) {
            t->name[i] = name[i];
            i++;
        }
    }
    t->name[i] = '\0';
}

static void fds_init(task_fd_t *fds) {
    for (int i = 0; i < TASK_MAX_FDS; i++) {
        fds[i].used       = 0;
        fds[i].src        = TFD_UNUSED;
        fds[i].flags      = 0;
        fds[i].offset     = 0;
        fds[i].fd_flags   = 0;
        fds[i].status_flags = 0;
        fds[i].file       = 0;
        fds[i].bkfs_inode = -1;
        fds[i].pipe_idx   = -1;
        fds[i].sock_idx   = -1;
        fds[i].tcp_idx    = -1;
        fds[i].ipc_idx    = -1;
        fds[i].ipc_endpoint = 0;
        fds[i].ipc_rights = 0;
        fds[i].file_rights = 0;
        fds[i].vfs_proxy = 0;
        fds[i].cap_idx = -1;
        fds[i].cap_gen = 0;
    }
}

static task_t *alloc_task(const char *name,
                          uint8_t **kstack_out,
                          uint64_t *frame_sp_out) {
    task_t *t = (task_t *)kmalloc(sizeof(task_t));
    if (!t) return 0;
    for (uint64_t i = 0; i < sizeof(task_t); i++) ((uint8_t *)t)[i] = 0;

    // Every task gets its own EL0 pointer-authentication key. The kernel key
    // (src/pac.S) is only installed while executing at EL1.
    t->pac_lo = random_u64();
    t->pac_hi = random_u64();

    t->cred = cred_alloc_unprivileged();
    if (!t->cred) { kfree(t); return 0; }

    t->cspace = (cspace_t *)kmalloc(sizeof(cspace_t));
    if (!t->cspace) { cred_free(t->cred); kfree(t); return 0; }
    cspace_init(t->cspace);

    // Process-level resources. A kernel task gets an mm too (ttbr0_pa == 0) so
    // the refcounted fields exist uniformly.
    t->mm = (task_mm_t *)kmalloc(sizeof(task_mm_t));
    t->fdtab = (task_fdtable_t *)kmalloc(sizeof(task_fdtable_t));
    t->fs = (task_fs_t *)kmalloc(sizeof(task_fs_t));
    if (!t->mm || !t->fdtab || !t->fs) {
        if (t->mm) kfree(t->mm);
        if (t->fdtab) kfree(t->fdtab);
        if (t->fs) kfree(t->fs);
        cred_free(t->cred);
        cspace_destroy(t->cspace);
        kfree(t->cspace);
        kfree(t);
        return 0;
    }
    {
        uint8_t *p = (uint8_t *)t->mm;
        for (uint64_t i = 0; i < sizeof(task_mm_t); i++) p[i] = 0;
        p = (uint8_t *)t->fdtab;
        for (uint64_t i = 0; i < sizeof(task_fdtable_t); i++) p[i] = 0;
        p = (uint8_t *)t->fs;
        for (uint64_t i = 0; i < sizeof(task_fs_t); i++) p[i] = 0;
    }
    t->mm->refs = 1;
    t->mm->live = 1;
    spinlock_init(&t->mm->lock);
    t->fdtab->refs = 1;
    fds_init(t->fdtab->fds);
    t->fs->refs = 1;
    t->fs->umask = 022;

    uint64_t kpages = (TASK_STACK_SIZE + PAGE_SIZE - 1) / PAGE_SIZE;
    uint8_t *kstack_kva = (uint8_t *)phys_alloc_pages(kpages);
    if (!kstack_kva) {
        cred_free(t->cred);
        cspace_destroy(t->cspace);
        kfree(t->cspace);
        kfree(t->mm);
        kfree(t->fdtab);
        kfree(t->fs);
        kfree(t);
        return 0;
    }

    copy_name(t, name);
    t->id         = __atomic_add_fetch(&g_next_id, 1, __ATOMIC_RELAXED);
#ifndef CPU_HOST_TEST
    t->start_ms   = now_ms();
#endif
    t->tgid       = t->id;
    // A freshly created task starts as the leader of its own process group
    // and session; fork/thread clone inherit these from the parent.
    t->pgid       = t->id;
    t->sid        = t->id;
    // Bootstrap the CSpace with a root authority capability for this task (the
    // task itself). User tasks may only derive attenuated capabilities from it
    // or revoke their own; they cannot mint arbitrary capabilities.
    {
        uint32_t self_idx = 0;
        if (cspace_insert(t->cspace, CAP_TYPE_SERVICE, t->id, CAP_RIGHT_ALL,
                          &self_idx) != 0) {
            // Degenerate but safe: an empty CSpace simply denies all capability
            // operations for this task.
        }
    }
    t->state      = TASK_READY;
    t->next       = 0;
    t->to_window  = 0;
    t->console_server = 0;
    t->vfs_backend = 0;
    t->kstack_base = (uint64_t)kstack_kva;
    t->parent_id  = 0;
    t->exit_code  = 0;
    t->exit_signal = 0;
    t->in_syscall = 0;
    t->switched_out = 0;
    t->dev_irq_count = 0;
    t->sleep_deadline_ns = 0;
    t->console_status = 0;
    t->console_rows = 24;
    t->console_cols = 80;
    signal_task_init(&t->sig);

    uint64_t kstack_top = (uint64_t)(kstack_kva + kpages * PAGE_SIZE);
    uint64_t frame_sp   = (kstack_top - FRAME_SIZE) & ~0xFull;

    uint64_t *f = (uint64_t *)frame_sp;
    for (int k = 0; k < (int)(FRAME_SIZE / 8); k++) f[k] = 0;

    *kstack_out   = kstack_kva;
    *frame_sp_out = frame_sp;
    return t;
}

int task_fd_retain(task_fd_t *fd) {
    if (!fd || !fd->used) return 1;
    if (fd->src == TFD_BKFS &&
        bkfs_inode_retain(fd->bkfs_inode) != BKFS_OK) return 0;
    if (fd->src == TFD_PIPE_READ) pipe_ref_read(fd->pipe_idx);
    if (fd->src == TFD_PIPE_WRITE) pipe_ref_write(fd->pipe_idx);
    if (fd->src == TFD_SOCKET) sock_ref(fd->sock_idx);
    if (fd->src == TFD_TCP) tcp_ref(fd->tcp_idx);
    if (fd->src == TFD_IPC) ipc_ref(fd->ipc_idx, fd->ipc_endpoint);
    return 1;
}

static void task_set_ipc_descriptor(task_fd_t *descriptor, int ipc_idx,
                                    uint8_t endpoint) {
    descriptor->used = 1;
    descriptor->src = TFD_IPC;
    descriptor->flags = 0;
    descriptor->offset = 0;
    descriptor->file = 0;
    descriptor->bkfs_inode = -1;
    descriptor->pipe_idx = -1;
    descriptor->sock_idx = -1;
    descriptor->tcp_idx = -1;
    descriptor->ipc_idx = ipc_idx;
    descriptor->ipc_endpoint = endpoint;
    descriptor->ipc_rights = IPC_RIGHT_ALL;
    descriptor->file_rights = 0;
    descriptor->vfs_proxy = 0;
    descriptor->cap_idx = -1;
    descriptor->cap_gen = 0;
}

int task_fd_mint_token(task_t *task, int fd_idx) {
    if (!task || !task->cspace || fd_idx < 0 || fd_idx >= TASK_MAX_FDS)
        return -1;
    task_fd_t *fd = &task->fdtab->fds[fd_idx];
    if (!fd->used) return -1;
    // Revoke any existing token first: an fd that transitions from a plain IPC
    // endpoint to a VFS proxy (or whose rights are restricted) must not leave a
    // stale token behind.
    if (fd->cap_idx >= 0) {
        cap_revoke(task->cspace, (uint32_t)fd->cap_idx, 0);
        fd->cap_idx = -1;
        fd->cap_gen = 0;
    }

    cap_type_t type;
    uint64_t resource_id;
    uint32_t rights;
    if (fd->vfs_proxy || fd->src == TFD_BKFS || fd->src == TFD_INITRD) {
        // A VFS proxy is an IPC fd that forwards VFS requests, so it is a VFS
        // descriptor, not an IPC endpoint; it must be checked before TFD_IPC.
        type = CAP_TYPE_VFS_NODE;
        resource_id = (uint64_t)fd_idx;
        rights = cap_rights_from_file(fd->file_rights);
        // A VFS proxy is an IPC channel: the client must be able to send a
        // request (WRITE) and receive the reply (READ) regardless of the
        // underlying file's access mode. The file's read/write access is
        // enforced separately by vfs_proxy_request_allowed (which checks the
        // FD_RIGHT_* operation), so granting WRITE|READ to the token does not
        // let an O_RDONLY fd issue a write — the operation gate still denies it.
        if (fd->vfs_proxy)
            rights |= CAP_RIGHT_WRITE | CAP_RIGHT_READ;
    } else if (fd->src == TFD_IPC) {
        type = CAP_TYPE_IPC_END;
        resource_id = ((uint64_t)(uint32_t)fd->ipc_idx << 8) | fd->ipc_endpoint;
        rights = cap_rights_from_ipc(fd->ipc_rights);
    } else {
        return -1;   // not a descriptor-capability resource
    }
    if (rights == 0) return -1;
    uint32_t cap_idx = 0;
    if (cap_mint_descriptor(task->cspace, type, resource_id, rights,
                            &cap_idx) != 0)
        return -1;
    // Capture the token generation so a stale descriptor (token revoked and the
    // slot reused) is denied even if the new occupant matches type/resource.
    cap_t cap;
    if (cap_lookup(task->cspace, cap_idx, &cap) != 0) {
        cap_revoke(task->cspace, cap_idx, 0);
        return -1;
    }
    fd->cap_idx = (int32_t)cap_idx;
    fd->cap_gen = cap.generation;
    return 0;
}

int task_install_ipc_endpoint(task_t *task, int ipc_idx, uint8_t endpoint,
                              uint8_t rights) {
    if (!task || endpoint > 1 || !ipc_shared_page(ipc_idx) ||
        rights == 0 || (rights & ~IPC_RIGHT_ALL) != 0) return -1;
    for (int fd = 3; fd < TASK_MAX_FDS; fd++) {
        if (task->fdtab->fds[fd].used) continue;
        task_set_ipc_descriptor(&task->fdtab->fds[fd], ipc_idx, endpoint);
        task->fdtab->fds[fd].ipc_rights = rights;
        // Stage 5: bind the endpoint to a CSpace capability token. The token
        // grants exactly the mapped rights, so a live token is as permissive as
        // the fd rights; revoking it (service teardown / cascade) invalidates
        // the endpoint even if the fd is still open.
        task_fd_mint_token(task, fd);
        ipc_ref(ipc_idx, endpoint);
        return fd;
    }
    return -1;
}

int task_adopt_ipc_endpoint_at(task_t *task, int fd, int ipc_idx,
                               uint8_t endpoint, uint8_t rights) {
    if (!task || fd < 3 || fd >= TASK_MAX_FDS || endpoint > 1 ||
        task->fdtab->fds[fd].used || !ipc_shared_page(ipc_idx) ||
        rights == 0 || (rights & ~IPC_RIGHT_ALL) != 0) return -1;
    task_set_ipc_descriptor(&task->fdtab->fds[fd], ipc_idx, endpoint);
    task->fdtab->fds[fd].ipc_rights = rights;
    // Stage 5: bind the endpoint to a CSpace capability token (see above).
    task_fd_mint_token(task, fd);
    return fd;
}

int task_grant_device_cap(task_t *task, cap_type_t type, uint64_t base,
                          uint64_t range_len, uint32_t rights) {
    if (!task || !task->cspace) return -1;
    uint32_t out = 0;
    if (cspace_insert_ranged(task->cspace, type, base, range_len, rights,
                             &out) != 0) {
        return -1;
    }
    return (int)out;
}

void task_fd_release(task_fd_t *fd, cspace_t *cs) {
    if (!fd || !fd->used) return;
    // Stage 5: revoke the descriptor capability token (if any). Passing a NULL
    // CSpace skips the token revoke (the CSpace is being torn down anyway, which
    // revokes every capability).
    if (cs && fd->cap_idx >= 0) cap_revoke(cs, (uint32_t)fd->cap_idx, 0);
    if (fd->src == TFD_BKFS) bkfs_inode_release(fd->bkfs_inode);
    if (fd->src == TFD_PIPE_READ) {
        pipe_close_read(fd->pipe_idx);
        // A reader may be blocked in poll(): closing an end changes EOF
        // readiness, so wake the waiters.
        sched_wake_blocked();
    }
    if (fd->src == TFD_PIPE_WRITE) {
        pipe_close_write(fd->pipe_idx);
        sched_wake_blocked();
    }
    if (fd->src == TFD_SOCKET) sock_free(fd->sock_idx);
    if (fd->src == TFD_TCP) tcp_free(fd->tcp_idx);
    if (fd->src == TFD_IPC) {
        ipc_close(fd->ipc_idx, fd->ipc_endpoint);
        sched_wake_blocked();
    }
    fd->used       = 0;
    fd->src        = TFD_UNUSED;
    fd->flags      = 0;
    fd->offset     = 0;
    fd->fd_flags   = 0;
    fd->status_flags = 0;
    fd->file       = 0;
    fd->bkfs_inode = -1;
    fd->pipe_idx   = -1;
    fd->sock_idx   = -1;
    fd->tcp_idx    = -1;
    fd->ipc_idx   = -1;
    fd->ipc_endpoint = 0;
    fd->ipc_rights = 0;
    fd->file_rights = 0;
    fd->vfs_proxy = 0;
    fd->cap_idx = -1;
    fd->cap_gen = 0;
}

void task_destroy(task_t *t) {
    if (!t) return;

    // Descriptors are shared by a thread group: close them (and revoke their
    // capability tokens) only when the last reference to the table goes away.
    task_fdtable_t *fdtab = t->fdtab;
    t->fdtab = 0;
    if (task_fdtab_put(fdtab)) {
        for (int i = 0; i < TASK_MAX_FDS; i++)
            task_fd_release(&fdtab->fds[i], t->cspace);
        kfree(fdtab);
    }

    // CSpace teardown side effects (IPC rings, Crypto Vault keys, shared
    // buffers, driver IRQ handlers) run while the page tables are still alive
    // and exactly once per thread group.
    cspace_t *cs = t->cspace;
    t->cspace = 0;
    if (cspace_put(cs)) {
        // Close every zero-copy IPC ring endpoint this task owns and unmap its
        // window, then wake any peer blocked waiting on the ring (it observes
        // EOF/closed).
        if (ipc_ring_purge_cspace(cs) > 0)
            sched_wake_blocked();
        // Wipe any Crypto Vault keys this task owns before the CSpace is torn
        // down, so a dying task's key material never survives it.
        crypto_vault_purge_cspace(cs);
        // Tear down any shared zero-copy buffers this task owns (unmap its
        // mappings and drop refs), so no mapped buffer outlives its owner.
        sbuf_purge_cspace(cs);
        // Drop any SMMU stage-2 mappings this CSpace registered.
        smmu_dma_release_task(t);
        // If this task was a registered device driver, clear its IRQ handler so
        // the kernel never delivers an interrupt to a dying task.
        dev_irq_unregister_uart(t);
        cspace_destroy(cs);
        kfree(cs);
    }

    // Return this task's SMMU streams to BYPASS and drop their stage-2
    // mappings. A restarted driver re-binds the same streams from its
    // immutable authority template before it runs.
    smmu_unbind_task(t);

    // The address space (page tables + ASID) is destroyed by the last task
    // that references it, never by a thread that merely shares it.
    task_mm_t *mm = t->mm;
    t->mm = 0;
    if (task_mm_put(mm)) {
        if (mm->ttbr0_pa) {
            mmu_destroy_user_as(mm->ttbr0_pa, mm->asid);
            mmu_release_asid(mm->asid);
        }
        kfree(mm);
    }

    cred_free(t->cred);

    task_fs_t *fs = t->fs;
    t->fs = 0;
    if (task_fs_put(fs))
        kfree(fs);

    if (t->kstack_base) {
        uint64_t kpages = (TASK_STACK_SIZE + PAGE_SIZE - 1) / PAGE_SIZE;
        for (uint64_t i = 0; i < kpages; i++) {
            phys_free_page((void *)(t->kstack_base + i * PAGE_SIZE));
        }
    }
    kfree(t);
}

task_t *task_create(const char *name, void (*fn)(void)) {
    uint8_t  *kstack;
    uint64_t  frame_sp;
    task_t *t = alloc_task(name, &kstack, &frame_sp);
    if (!t) return 0;

    uint64_t *f = (uint64_t *)frame_sp;
    f[0x100 / 8] = (uint64_t)fn;
    f[0x108 / 8] = SPSR_EL1H_UNMASKED;

    t->sp_saved = frame_sp;
    return t;
}

task_t *task_create_user(const char *name, const void *code, unsigned long code_size) {
    uint8_t  *kstack;
    uint64_t  frame_sp;
    task_t *t = alloc_task(name, &kstack, &frame_sp);
    if (!t) return 0;

    uint8_t *code_page_kva = (uint8_t *)phys_alloc_page();
    if (!code_page_kva) { task_destroy(t); return 0; }

    uint8_t *ustack_kva = (uint8_t *)phys_alloc_page();
    if (!ustack_kva) {
        phys_free_page(code_page_kva);
        task_destroy(t);
        return 0;
    }

    uint64_t code_pa   = KVA_TO_PA(code_page_kva);
    uint64_t ustack_pa = KVA_TO_PA(ustack_kva);

    if (code_size > PAGE_SIZE) code_size = PAGE_SIZE;
    for (unsigned long i = 0; i < code_size; i++) {
        code_page_kva[i] = ((const uint8_t *)code)[i];
    }

    uint64_t l0_pa = mmu_create_user_as();
    if (!l0_pa) {
        phys_free_page(code_page_kva);
        phys_free_page(ustack_kva);
        task_destroy(t);
        return 0;
    }
    t->mm->ttbr0_pa = l0_pa;

    uint16_t asid = mmu_alloc_asid();
    if (asid == 0) {
        phys_free_page(code_page_kva);
        phys_free_page(ustack_kva);
        task_destroy(t);
        return 0;
    }
    t->mm->asid = asid;

    if (!mmu_map_user_page_prot(l0_pa, USER_CODE_BASE, code_pa,
                                VM_READ | VM_EXEC, asid)) {
        phys_free_page(code_page_kva);
        phys_free_page(ustack_kva);
        task_destroy(t);
        return 0;
    }
    if (!mmu_map_user_page_prot(l0_pa, USER_STACK_TOP - PAGE_SIZE, ustack_pa,
                                VM_READ | VM_WRITE, asid)) {
        phys_free_page(ustack_kva);
        task_destroy(t);
        return 0;
    }

    t->mm->heap_end = USER_HEAP_BASE;

    uint64_t *f = (uint64_t *)frame_sp;
    f[0x100 / 8] = USER_CODE_BASE;
    f[0x108 / 8] = SPSR_EL0T_UNMASKED;
    f[0x110 / 8] = USER_STACK_TOP;

    t->sp_saved = frame_sp;
    return t;
}

static void *ustack_kva_for(const uint64_t *stack_pas, uint64_t stack_base,
                            uint64_t va)
{
    if (va < stack_base || va >= USER_STACK_TOP) return 0;
    uint64_t off = va - stack_base;
    uint64_t page_idx = off / PAGE_SIZE;
    uint64_t in_page = off % PAGE_SIZE;
    return (void *)PA_TO_KVA(stack_pas[page_idx] + in_page);
}

static void ustack_write(const uint64_t *stack_pas, uint64_t stack_base,
                         uint64_t va, const void *data, uint64_t len)
{
    const uint8_t *src = (const uint8_t *)data;
    for (uint64_t i = 0; i < len; i++) {
        void *dst = ustack_kva_for(stack_pas, stack_base, va + i);
        if (dst) *(volatile uint8_t *)dst = src[i];
    }
}

int task_load_elf_into(uint64_t l0_pa, uint16_t asid,
                       const void *elf, uint32_t elf_size,
                       elf_info_t *out_info)
{
    if (!elf_parse(elf, elf_size, out_info)) {
        uart_puts("[elf] parse failed: ");
        uart_puts(elf_last_error());
        uart_puts("\n");
        return 0;
    }

    const uint8_t *elf_bytes = (const uint8_t *)elf;

    for (int i = 0; i < out_info->num_segments; i++) {
        const elf_segment_t *s = &out_info->segments[i];
        uint32_t prot = VM_READ;
        if (s->flags & ELF_PF_W) prot |= VM_WRITE;
        if (s->flags & ELF_PF_X) prot |= VM_EXEC;

        uint64_t pages = (s->memsz + PAGE_SIZE - 1) / PAGE_SIZE;
        for (uint64_t p = 0; p < pages; p++) {
            uint8_t *pg = (uint8_t *)phys_alloc_page();
            if (!pg) return 0;

            uint64_t off_in_seg = p * PAGE_SIZE;
            uint64_t copy_len = 0;
            if (off_in_seg < s->filesz) {
                copy_len = s->filesz - off_in_seg;
                if (copy_len > PAGE_SIZE) copy_len = PAGE_SIZE;
            }
            for (uint64_t j = 0; j < copy_len; j++) {
                pg[j] = elf_bytes[s->offset + off_in_seg + j];
            }
            for (uint64_t j = copy_len; j < PAGE_SIZE; j++) pg[j] = 0;

            if (!mmu_map_user_page_prot(l0_pa, s->vaddr + off_in_seg,
                                        KVA_TO_PA(pg), prot, asid)) {
                phys_free_page(pg);
                return 0;
            }
        }
    }
    return 1;
}

// Push `len` bytes below *sp, failing if the initial stack would underflow.
static int ustack_push(const uint64_t *stack_pas, uint64_t stack_base,
                       uint64_t *sp, const void *data, uint64_t len)
{
    if (*sp < stack_base || len > *sp - stack_base) return 0;
    *sp -= len;
    ustack_write(stack_pas, stack_base, *sp, data, len);
    return 1;
}

static int ustack_push_u64(const uint64_t *stack_pas, uint64_t stack_base,
                           uint64_t *sp, uint64_t value)
{
    return ustack_push(stack_pas, stack_base, sp, &value, 8);
}

int task_setup_user_stack(uint64_t l0_pa, uint16_t asid,
                          int argc, const char *const *argv,
                          int envc, const char *const *envp,
                          const uint8_t *elf, uint32_t elf_size,
                          const elf_info_t *info,
                          uint32_t uid, uint32_t euid,
                          uint32_t gid, uint32_t egid,
                          uint64_t *out_sp, uint64_t *out_argv)
{
    uint64_t stack_pages = USER_STACK_SIZE / PAGE_SIZE;
    if (stack_pages == 0) stack_pages = 1;
    if (stack_pages > 16) stack_pages = 16;

    uint64_t stack_base = USER_STACK_TOP - stack_pages * PAGE_SIZE;
    uint64_t stack_pas[16];

    for (uint64_t p = 0; p < stack_pages; p++) {
        uint8_t *pg = (uint8_t *)phys_alloc_page();
        if (!pg) return 0;
        for (int j = 0; j < (int)PAGE_SIZE; j++) pg[j] = 0;
        stack_pas[p] = KVA_TO_PA(pg);
        if (!mmu_map_user_page_prot(l0_pa, stack_base + p * PAGE_SIZE,
                                    stack_pas[p], VM_READ | VM_WRITE, asid)) {
            phys_free_page(pg);
            return 0;
        }
    }

    if (argc < 0) argc = 0;
    if (argc > TASK_MAX_ARGC) argc = TASK_MAX_ARGC;
    if (envc < 0) envc = 0;
    if (envc > TASK_MAX_ARGC) envc = TASK_MAX_ARGC;

    uint64_t sp = USER_STACK_TOP;
    uint64_t argv_user = 0;
    uint64_t string_addrs[TASK_MAX_ARGC];
    uint64_t env_string_addrs[TASK_MAX_ARGC];

    // Linux-compatible initial stack, built high to low:
    //   argc, argv[], NULL, envp[], NULL, auxv[], phdr copy, random, strings
    // A stock libc startup (musl's _start) reads argc from the stack pointer,
    // so the layout must be exact even though Brainix's own crt0 uses the
    // x0/x1 registers.
    for (int i = envc - 1; i >= 0; i--) {
        const char *str = (envp && envp[i]) ? envp[i] : "";
        uint64_t len = 0;
        while (str[len]) len++;
        len += 1;
        if (!ustack_push(stack_pas, stack_base, &sp, str, len)) return 0;
        env_string_addrs[i] = sp;
    }
    for (int i = argc - 1; i >= 0; i--) {
        const char *str = (argv && argv[i]) ? argv[i] : "";
        uint64_t len = 0;
        while (str[len]) len++;
        len += 1;
        if (!ustack_push(stack_pas, stack_base, &sp, str, len)) return 0;
        string_addrs[i] = sp;
    }

    // 16 bytes of entropy for AT_RANDOM (musl uses it to seed the stack
    // protector); harmless for programs that ignore it.
    uint64_t random_va = 0;
    {
        uint8_t rnd[16];
        uint64_t a = random_u64();
        uint64_t b = random_u64();
        for (int i = 0; i < 8; i++) {
            rnd[i] = (uint8_t)(a >> (8 * i));
            rnd[8 + i] = (uint8_t)(b >> (8 * i));
        }
        if (!ustack_push(stack_pas, stack_base, &sp, rnd, sizeof(rnd)))
            return 0;
        random_va = sp;
    }

    // Copy the program headers so AT_PHDR points at a readable table. The
    // loader maps segments at their link-time addresses, so a phdr copy with
    // absolute p_vaddr values still lets the libc derive a zero load base
    // (our linker script emits no PT_PHDR).
    uint64_t phdr_va = 0;
    uint64_t phnum = 0;
    uint64_t phent = 0;
    if (elf && info && info->phnum && info->phentsize &&
        info->phoff <= elf_size) {
        uint64_t bytes = (uint64_t)info->phnum * info->phentsize;
        if (bytes <= elf_size - info->phoff &&
            ustack_push(stack_pas, stack_base, &sp, elf + info->phoff,
                        bytes)) {
            phdr_va = sp;
            phnum = info->phnum;
            phent = info->phentsize;
        }
    }

    posix_auxv_t aux[16];
    int aux_count = 0;
    if (phdr_va) {
        aux[aux_count++] = (posix_auxv_t){ POSIX_AT_PHDR, phdr_va };
        aux[aux_count++] = (posix_auxv_t){ POSIX_AT_PHNUM, phnum };
        aux[aux_count++] = (posix_auxv_t){ POSIX_AT_PHENT, phent };
    }
    aux[aux_count++] = (posix_auxv_t){ POSIX_AT_PAGESZ, PAGE_SIZE };
    if (info)
        aux[aux_count++] = (posix_auxv_t){ POSIX_AT_ENTRY, info->entry };
    if (argc > 0)
        aux[aux_count++] = (posix_auxv_t){ POSIX_AT_EXECFN, string_addrs[0] };
    aux[aux_count++] = (posix_auxv_t){ POSIX_AT_UID, uid };
    aux[aux_count++] = (posix_auxv_t){ POSIX_AT_EUID, euid };
    aux[aux_count++] = (posix_auxv_t){ POSIX_AT_GID, gid };
    aux[aux_count++] = (posix_auxv_t){ POSIX_AT_EGID, egid };
    aux[aux_count++] = (posix_auxv_t){ POSIX_AT_SECURE, 0 };
    // HWCAP advertises pointer authentication (HWCAP_PACA/PACG) when the CPU
    // implements FEAT_PAuth and the kernel enabled it; HWCAP2 advertises MTE.
    aux[aux_count++] = (posix_auxv_t){ POSIX_AT_HWCAP, pac_hwcap() };
    aux[aux_count++] = (posix_auxv_t){ POSIX_AT_HWCAP2, mte_hwcap2() };
    aux[aux_count++] = (posix_auxv_t){ POSIX_AT_CLKTCK, 100 };
    aux[aux_count++] = (posix_auxv_t){ POSIX_AT_RANDOM, random_va };
    aux[aux_count++] = (posix_auxv_t){ POSIX_AT_NULL, 0 };

    // Pad so the final stack pointer (which points at argc) is 16-byte
    // aligned, matching the Linux process-entry ABI.
    sp &= ~7ULL;
    uint64_t rest = 16 * (uint64_t)aux_count + 8 +
                    8 * (uint64_t)envc + 8 + 8 * (uint64_t)argc + 8;
    if (sp < stack_base || rest > sp - stack_base) return 0;
    if (((sp - rest) & 0xF) != 0) sp -= 8;

    for (int i = aux_count - 1; i >= 0; i--) {
        if (!ustack_push(stack_pas, stack_base, &sp, &aux[i],
                         sizeof(aux[i])))
            return 0;
    }

    if (!ustack_push_u64(stack_pas, stack_base, &sp, 0)) return 0;  // envp
    for (int i = envc - 1; i >= 0; i--) {
        if (!ustack_push_u64(stack_pas, stack_base, &sp, env_string_addrs[i]))
            return 0;
    }
    if (!ustack_push_u64(stack_pas, stack_base, &sp, 0)) return 0;  // argv[]
    for (int i = argc - 1; i >= 0; i--) {
        if (!ustack_push_u64(stack_pas, stack_base, &sp, string_addrs[i]))
            return 0;
    }
    if (!ustack_push_u64(stack_pas, stack_base, &sp, (uint64_t)argc))
        return 0;

    if (argc > 0) argv_user = sp + 8;

    *out_sp = sp;
    *out_argv = argv_user;
    return 1;
}

static task_t *create_from_elf_common(const char *name,
                                       const void *elf, uint32_t elf_size,
                                       int argc, const char *const *argv)
{
    uint8_t  *kstack;
    uint64_t  frame_sp;
    task_t *t = alloc_task(name, &kstack, &frame_sp);
    if (!t) return 0;

    uint64_t l0_pa = mmu_create_user_as();
    if (!l0_pa) { task_destroy(t); return 0; }
    t->mm->ttbr0_pa = l0_pa;

    uint16_t asid = mmu_alloc_asid();
    if (asid == 0) { task_destroy(t); return 0; }
    t->mm->asid = asid;

    elf_info_t info;
    if (!task_load_elf_into(l0_pa, asid, elf, elf_size, &info)) {
        task_destroy(t);
        return 0;
    }

    uint64_t sp, argv_user;
    if (!task_setup_user_stack(l0_pa, asid, argc, argv, 0, 0,
                               (const uint8_t *)elf, elf_size, &info,
                               0, 0, 0, 0, &sp, &argv_user)) {
        task_destroy(t);
        return 0;
    }

    t->mm->heap_end = USER_HEAP_BASE;

    uint64_t *f = (uint64_t *)frame_sp;
    f[0x000 / 8] = (uint64_t)argc;
    f[0x008 / 8] = argv_user;
    f[0x100 / 8] = info.entry;
    f[0x108 / 8] = SPSR_EL0T_UNMASKED;
    f[0x110 / 8] = sp;

    t->sp_saved = frame_sp;
    return t;
}

task_t *task_create_from_elf(const char *name, const void *elf, uint32_t elf_size) {
    return create_from_elf_common(name, elf, elf_size, 0, 0);
}

task_t *task_create_from_elf_ex(const char *name, const void *elf, uint32_t elf_size,
                                int argc, const char *const *argv)
{
    return create_from_elf_common(name, elf, elf_size, argc, argv);
}

task_t *task_fork_clone(task_t *parent, uint64_t new_l0, uint16_t new_asid,
                       uint64_t parent_frame_sp)
{
    if (!parent) return 0;

    task_t *child = (task_t *)kmalloc(sizeof(task_t));
    if (!child) return 0;

    // 1. Чистая инициализация (никаких memcpy всей структуры!)
    for (uint64_t i = 0; i < sizeof(task_t); i++) ((uint8_t *)child)[i] = 0;
    
    uint64_t kpages = (TASK_STACK_SIZE + PAGE_SIZE - 1) / PAGE_SIZE;
    uint8_t *kstack = (uint8_t *)phys_alloc_pages(kpages);
    if (!kstack) { kfree(child); return 0; }

    child->cred = cred_copy(parent->cred);
    if (!child->cred) {
        for (uint64_t i = 0; i < kpages; i++) phys_free_page(kstack + i * PAGE_SIZE);
        kfree(child);
        return 0;
    }

    child->cspace = (cspace_t *)kmalloc(sizeof(cspace_t));
    if (!child->cspace) {
        cred_free(child->cred);
        for (uint64_t i = 0; i < kpages; i++) phys_free_page(kstack + i * PAGE_SIZE);
        kfree(child);
        return 0;
    }
    cspace_init(child->cspace);

    // A fork gets fresh, unshared process-level resources: a private address
    // space (refs 1), an independent descriptor table (refs 1) and a copied
    // fs state (refs 1). Threads are created by task_clone_thread() instead.
    child->mm = (task_mm_t *)kmalloc(sizeof(task_mm_t));
    child->fdtab = (task_fdtable_t *)kmalloc(sizeof(task_fdtable_t));
    child->fs = (task_fs_t *)kmalloc(sizeof(task_fs_t));
    if (!child->mm || !child->fdtab || !child->fs) {
        if (child->mm) kfree(child->mm);
        if (child->fdtab) kfree(child->fdtab);
        if (child->fs) kfree(child->fs);
        child->mm = 0; child->fdtab = 0; child->fs = 0;
        cspace_destroy(child->cspace);
        kfree(child->cspace);
        child->cspace = 0;
        cred_free(child->cred);
        for (uint64_t i = 0; i < kpages; i++) phys_free_page(kstack + i * PAGE_SIZE);
        kfree(child);
        return 0;
    }
    {
        uint8_t *p = (uint8_t *)child->mm;
        for (uint64_t i = 0; i < sizeof(task_mm_t); i++) p[i] = 0;
        p = (uint8_t *)child->fdtab;
        for (uint64_t i = 0; i < sizeof(task_fdtable_t); i++) p[i] = 0;
        p = (uint8_t *)child->fs;
        for (uint64_t i = 0; i < sizeof(task_fs_t); i++) p[i] = 0;
    }
    child->mm->refs = 1;
    child->mm->live = 1;
    spinlock_init(&child->mm->lock);
    child->mm->ttbr0_pa = new_l0;
    child->mm->asid = new_asid;
    child->fdtab->refs = 1;
    child->fs->refs = 1;

    // 2. Явное копирование только нужных полей
    child->id         = __atomic_add_fetch(&g_next_id, 1, __ATOMIC_RELAXED);
    child->tgid       = child->id;
    child->state      = TASK_READY;
    child->next       = 0;
    child->kstack_base = (uint64_t)kstack;
    child->parent_id  = parent->tgid;
    child->exit_code  = 0;
    child->exit_signal = 0;
    child->pgid       = parent->pgid;
    child->sid        = parent->sid;
    child->pac_lo     = parent->pac_lo;
    child->pac_hi     = parent->pac_hi;
    child->start_ms   = parent->start_ms;
    child->fs->umask = parent->fs->umask;
    child->mm->heap_end = parent->mm->heap_end;
    child->mm->mmap_base = parent->mm->mmap_base;
    child->console_status = parent->console_status;
    child->console_rows = parent->console_rows;
    child->console_cols = parent->console_cols;
    signal_task_fork(&child->sig, &parent->sig);
    child->to_window  = parent->to_window;
    child->console_server = 0; // Сбрасываем роли, наследовать их опасно
    child->vfs_backend = 0;

    // Имя: parent + "c"
    int nl = 0;
    while (parent->name[nl] && nl < TASK_NAME_MAX - 2) {
        child->name[nl] = parent->name[nl];
        nl++;
    }
    child->name[nl++] = 'c';
    child->name[nl]   = 0;

    // 3. Безопасный клон дескрипторов
    fds_init(child->fdtab->fds);
    for (int i = 0; i < TASK_MAX_FDS; i++) {
        if (parent->fdtab->fds[i].used) {
            child->fdtab->fds[i] = parent->fdtab->fds[i];
            // The descriptor capability token is copied with the CSpace below
            // (cspace_copy preserves slot indices); clear it for now so the
            // retain-failure rollback cannot revoke a token the child does not
            // yet own.
            child->fdtab->fds[i].cap_idx = -1;
            child->fdtab->fds[i].cap_gen = 0;
            if (!task_fd_retain(&child->fdtab->fds[i])) {
                // Откат: освобождаем только то, что успели зарезервировать
                for (int j = 0; j < i; j++) {
                    if (child->fdtab->fds[j].used) task_fd_release(&child->fdtab->fds[j], child->cspace);
                }
                cred_free(child->cred);
                if (child->cspace) {
                    cspace_destroy(child->cspace);
                    kfree(child->cspace);
                }
                kfree(child->mm);
                kfree(child->fdtab);
                kfree(child->fs);
                for (uint64_t j = 0; j < kpages; j++) phys_free_page(kstack + j * PAGE_SIZE);
                kfree(child);
                return 0;
            }
        }
    }

    // 3b. Клон CSpace: независимая копия capabilities (никаких связей с
    //     родителем — отзыв в родителе не задевает ребёнка).
    if (parent->cspace &&
        cspace_copy(child->cspace, parent->cspace) != 0) {
        for (int j = 0; j < TASK_MAX_FDS; j++) {
            if (child->fdtab->fds[j].used) task_fd_release(&child->fdtab->fds[j], child->cspace);
        }
        cred_free(child->cred);
        cspace_destroy(child->cspace);
        kfree(child->cspace);
        kfree(child->mm);
        kfree(child->fdtab);
        kfree(child->fs);
        for (uint64_t j = 0; j < kpages; j++) phys_free_page(kstack + j * PAGE_SIZE);
        kfree(child);
        return 0;
    }

    // 3c. После успешного копирования CSpace (которое сохраняет индексы и
    //     поколения слотов) восстановите индексы и поколения capability-токенов
    //     дескрипторов: у ребёнка теперь есть собственная независимая копия
    //     токена на том же индексе, так что отзыв токена ребёнка не задевает
    //     родителя.
    for (int j = 0; j < TASK_MAX_FDS; j++) {
        if (child->fdtab->fds[j].used) {
            child->fdtab->fds[j].cap_idx = parent->fdtab->fds[j].cap_idx;
            child->fdtab->fds[j].cap_gen = parent->fdtab->fds[j].cap_gen;
        }
    }

    // 4. Копирование kernel-стека (фрейма)
    uint64_t kstack_top = (uint64_t)(kstack + kpages * PAGE_SIZE);
    uint64_t frame_sp   = (kstack_top - FRAME_SIZE) & ~0xFull;

    uint64_t *cf = (uint64_t *)frame_sp;
    uint64_t *pf = (uint64_t *)parent_frame_sp;
    for (int i = 0; i < (int)(FRAME_SIZE / 8); i++) cf[i] = pf[i];

    // Ребёнок видит fork() == 0.
    cf[0x000 / 8] = 0;
    child->sp_saved = frame_sp;
    
    return child;
}

task_t *task_clone_vfork(task_t *parent, uint64_t user_sp, uint64_t tls,
                         uint64_t parent_frame_sp)
{
    if (!parent || !parent->mm || !task_ttbr0(parent)) return 0;

    // Start from a fork-shaped child (copied fd table, fs state and CSpace)
    // but discard its private address space: a vfork child runs in the
    // parent's until it execs. Passing 0 for the page tables lets
    // task_fork_clone() build only the mm struct, which is freed here.
    task_t *child = task_fork_clone(parent, 0, 0, parent_frame_sp);
    if (!child) return 0;

    task_mm_t *private_mm = child->mm;
    child->mm = 0;
    if (task_mm_put(private_mm)) kfree(private_mm);

    child->mm = parent->mm;
    task_mm_ref(child->mm);
    __atomic_add_fetch(&child->mm->live, 1, __ATOMIC_RELAXED);

    child->is_vfork = 1;
    child->vfork_parent_id = parent->id;
    child->vfork_done = 0;

    // The copied frame returns 0 in x0. A caller-supplied stack (posix_spawn)
    // is used when present; vfork() passes none and keeps the parent's SP.
    uint64_t *cf = (uint64_t *)child->sp_saved;
    if (user_sp) cf[0x110 / 8] = user_sp;
    cf[0x118 / 8] = tls;
    return child;
}

task_t *task_clone_thread(task_t *parent, uint64_t user_sp, uint64_t tls,
                          uint64_t parent_frame_sp)
{
    if (!parent || !parent->mm || !parent->mm->ttbr0_pa) return 0;

    task_t *child = (task_t *)kmalloc(sizeof(task_t));
    if (!child) return 0;
    for (uint64_t i = 0; i < sizeof(task_t); i++) ((uint8_t *)child)[i] = 0;

    uint64_t kpages = (TASK_STACK_SIZE + PAGE_SIZE - 1) / PAGE_SIZE;
    uint8_t *kstack = (uint8_t *)phys_alloc_pages(kpages);
    if (!kstack) { kfree(child); return 0; }

    child->cred = cred_copy(parent->cred);
    if (!child->cred) {
        for (uint64_t i = 0; i < kpages; i++) phys_free_page(kstack + i * PAGE_SIZE);
        kfree(child);
        return 0;
    }

    // Share the process-level resources. Every reference is released by
    // task_destroy() and only the last holder runs the teardown.
    child->mm = parent->mm;
    child->fdtab = parent->fdtab;
    child->fs = parent->fs;
    child->cspace = parent->cspace;
    task_mm_ref(child->mm);
    task_fdtab_ref(child->fdtab);
    task_fs_ref(child->fs);
    cspace_ref(child->cspace);
    __atomic_add_fetch(&child->mm->live, 1, __ATOMIC_RELAXED);

    child->id         = __atomic_add_fetch(&g_next_id, 1, __ATOMIC_RELAXED);
    child->tgid       = parent->tgid;
    child->is_thread  = 1;
    child->state      = TASK_READY;
    child->next       = 0;
    child->kstack_base = (uint64_t)kstack;
    child->parent_id  = parent->parent_id;
    child->exit_code  = 0;
    child->exit_signal = 0;
    child->pgid       = parent->pgid;
    child->sid        = parent->sid;
    child->pac_lo     = parent->pac_lo;
    child->pac_hi     = parent->pac_hi;
    child->start_ms   = parent->start_ms;
    child->console_status = parent->console_status;
    child->console_rows = parent->console_rows;
    child->console_cols = parent->console_cols;
    signal_task_fork(&child->sig, &parent->sig);
    child->to_window  = parent->to_window;
    child->console_server = 0;
    child->vfs_backend = 0;

    int nl = 0;
    while (parent->name[nl] && nl < TASK_NAME_MAX - 2) {
        child->name[nl] = parent->name[nl];
        nl++;
    }
    child->name[nl++] = 't';
    child->name[nl]   = 0;

    // The child resumes at the instruction after the parent's SVC with x0 = 0,
    // on the caller-provided stack, with its own TPIDR_EL0.
    uint64_t kstack_top = (uint64_t)(kstack + kpages * PAGE_SIZE);
    uint64_t frame_sp   = (kstack_top - FRAME_SIZE) & ~0xFull;

    uint64_t *cf = (uint64_t *)frame_sp;
    uint64_t *pf = (uint64_t *)parent_frame_sp;
    for (int i = 0; i < (int)(FRAME_SIZE / 8); i++) cf[i] = pf[i];
    cf[0x000 / 8] = 0;
    cf[0x110 / 8] = user_sp;
    cf[0x118 / 8] = tls;
    child->sp_saved = frame_sp;
    return child;
}
