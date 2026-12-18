# Threads and futex — ownership audit and design invariants

Date: 2026-12-17
Scope: `src/task.c`, `src/task.h`, `src/sched.c`, `src/sched.h`,
`src/syscall.c`, `src/exception.c`, `src/vma.c`, `src/mmu.c`, `src/mmu.h`,
`include/cap.h`, `src/cap.c`, `tests/task_refcount_test.c`,
`tests/thread_futex_test.c`, `user/test.c`, `user/posix.c`,
`third_party/musl-brainix/*`.

Roadmap 2.0 item 3 follow-up: real threads (`clone(CLONE_VM|CLONE_THREAD)`)
and futex, sufficient for musl `pthread_create`/`pthread_join`, mutexes,
condition variables, robust mutexes, priority-inheritance mutexes,
`vfork()`/`posix_spawn()` and `execve()`. The PI locks use the Linux
owner-tid lock word without a priority boost, and the robust-futex list is
walked on thread exit (section 6).

## 1. What `task_t` owned before the split

The monolithic task was the sole owner of every process-level resource:

| Resource | Fields / sites | Process or thread scope |
| --- | --- | --- |
| Page tables | `ttbr0_pa` (`sched.c` switch, `exception.c` COW fault, `syscall.c` `mmap`/`munmap`/`mprotect`/`brk`/`exec`/device maps, `vma.c`, `sbuf.c`) | process |
| ASID | `asid` (same sites plus `mmu_alloc_asid`/`mmu_release_asid`) | process |
| Anonymous `mmap` arena | `mmap_base` (`sys_mmap`, `sys_exec`) | process |
| Program break | `heap_end` (`sys_brk`, ELF loader) | process |
| fd table | `fds[TASK_MAX_FDS]` (`fd_slot`, `task_fd_cap_ok`, `task_fd_*`, fork, destroy) | process (`CLONE_FILES`) |
| umask / cwd / root | `umask`; cwd is implicit (`/`, the namespace is flat) | process (`CLONE_FS`) |
| Signal dispositions/mask/pending | `sig` (`signal.c`, `syscall.c`) | thread (mask/pending), process (handlers) |
| Credentials | `cred` (copied at fork) | process (copy is a safe approximation) |
| Capability space | `cspace` (fd tokens, IPC endpoints, device caps) | process (`CLONE_FILES` shares it) |

Everything else (kernel stack, saved frame, `TPIDR_EL0`, FP state, scheduler
link, `in_syscall`, sleep/futex wait state) is genuinely per-thread and stays
in `task_t`.

## 2. New structures

```c
typedef struct task_mm {        // shared address space
    uint32_t   refs;            // task_t owners (fork copies, thread shares)
    uint32_t   live;            // threads of the group that have not exited
    uint64_t   ttbr0_pa;        // L0 table PA (0 = kernel-only task)
    uint16_t   asid;            // owned by the mm, never by a task
    uint64_t   mmap_base;       // anonymous mmap arena cursor
    uint64_t   heap_end;        // program break
    spinlock_t lock;            // page-table/region mutations
} task_mm_t;

typedef struct task_fdtable {   // shared descriptor table
    uint32_t   refs;
    task_fd_t  fds[TASK_MAX_FDS];
} task_fdtable_t;

typedef struct task_fs {        // CLONE_FS state
    uint32_t   refs;
    uint32_t   umask;
} task_fs_t;
```

`cspace_t` gains a `refs` counter: threads share one CSpace (fd capability
tokens are per-fd-table, not per-thread), `fork` still copies it.

### Invariants

1. `mm->refs` is the number of `task_t` objects that reference the address
   space. It is incremented by `task_fork_clone` (new mm, `refs = 1`) and by
   `task_clone_thread` (`refs++`). Only the last `task_destroy` may destroy the
   page tables and release the ASID.
2. The ASID belongs to the mm. Every thread of a group runs on the same
   `ttbr0_pa`/`asid` pair, so a TLB invalidate by ASID is valid for all of
   them and a switch between two threads of one group does not need a flush.
3. `fdtab->refs` counts tasks sharing the table. `fork` builds a fresh table
   (refs 1) with retained descriptors; `CLONE_FILES`/`CLONE_THREAD` bumps the
   counter. A descriptor is released (and its capability token revoked) only
   when the last reference goes away.
4. `fs->refs` behaves like `fdtab->refs` for `umask` (the only mutable
   `CLONE_FS` state in a flat namespace).
5. `cspace->refs` follows the fd table for threads. Teardown side effects
   (`ipc_ring_purge_cspace`, `crypto_vault_purge_cspace`, `sbuf_purge_cspace`,
   device IRQ unregistration, `cspace_destroy`) run only at the last reference,
   while the page tables are still alive.
6. `mm->live` is decremented exactly once per thread exit (including the
   group leader). The group is reported to the parent only when it reaches
   zero: `wait4`/`waitid` never observe a thread, only the group leader.
7. A task with `tgid != id` is a thread. Threads never appear in
   `wait_child_common`, and dead threads are reaped as orphans by
   `reap_dead_orphans_unlocked`.
8. `robust_list` belongs to the thread that registered it. It is walked once,
   at that thread's exit, before `clear_child_tid`: each entry's futex word is
   read with `copy_from_user`, and when it is still owned by the exiting tid
   the kernel writes `(word & FUTEX_WAITERS) | FUTEX_OWNER_DIED` and wakes one
   waiter. The walk is bounded and tolerates a malicious list.

### ASID allocator

ASIDs are owned by the mm and refcounted. At boot `mmu_init` reads
`ID_AA64MMFR0_EL1.ASIDBits`; when the CPU supports 16-bit ASIDs it sets
`TCR_EL1.AS = 1` (bit 36) and programs the value saved in `g_tcr_value` on
every CPU (`mmu_init_secondary` never re-detects). The bitmap covers
`1..g_asid_limit` (`0xFFFF` with AS=1, `0xFF` otherwise).

Exhaustion **fails closed**: `mmu_alloc_asid` returns 0 instead of reissuing a
live address space's ASID, and the caller reports `ENOMEM`. There is no
global rollover/flush, because reusing a tag that is still live on another CPU
is exactly how a stale translation aliases a live one. `mmu_release_asid`
invalidates the tag (`tlbi aside1is`) before clearing the bit, so a released
ASID can be reused safely. Host tests drive the allocator with an artificial
limit: it hands out the whole pool, refuses the next request, reuses a
released ASID only after invalidation, and stays unique under concurrency.

The earlier 8-bit rollover was removed after it produced a rare spurious
permission fault: a `vfork` bug (below) leaked live ASIDs until the pool
wrapped, and the rollover then reissued a tag that another CPU was still
using. The allocator now never reissues a live tag.

## 3. Lock ordering

Acyclic, outermost first:

1. `mm->lock` — page tables, `mmap_base`, `heap_end`. Taken by `sys_mmap`,
   `sys_munmap`, `sys_mprotect`, `sys_brk`, the COW fault path and `exec`.
   Inside it the allocator (heap/physmem) locks are leaves.
2. `sched_lock` — task lists, states, futex wait registration. Never taken
   while holding `mm->lock`; `task_destroy` (which touches the mm) is always
   called after the scheduler lock is dropped (`destroy_reaped_tasks`).
3. `cspace->lock` — leaf for capability lookups; never taken with `sched_lock`.
4. `g_asid_lock` — leaf for the allocator bitmap.

Futex wait/wake use the wake-generation retry protocol instead of holding a
bucket lock while sleeping, so no futex lock nests with the scheduler lock.

## 4. Lost-wakeup protocol

`FUTEX_WAIT` is a retried syscall:

1. The dispatcher captures `g_wake_generation` before the syscall runs.
2. `sys_futex` reads `*uaddr`; a value mismatch returns `EAGAIN`.
3. It registers `(mm, uaddr, bits, deadline)` in the task and returns the
   "pending" sentinel; `sched_block_retry_gen` blocks only if the generation
   did not change and no signal is pending, otherwise it rewinds `ELR` and
   re-runs the syscall.
4. `FUTEX_WAKE` bumps the generation *unconditionally*, then marks up to N
   registered, blocked tasks `READY`. The unconditional bump closes the
   check-then-block window even when the waker saw no registered waiter.

Timeouts reuse the timer IRQ: `sched_wake_sleepers` also wakes a futex waiter
whose monotonic deadline elapsed; the retried syscall then returns `ETIMEDOUT`.

`CLONE_CHILD_CLEARTID` is handled before the exiting thread is marked dead:
the kernel stores 0 at the user address (the mm is still mapped) and wakes the
futex at that address.

## 5. Exit semantics

* Thread exit (`SYS_exit` from `tgid != id`): clear-tid, `mm->live--`; the
  thread is marked `TASK_DEAD` and reaped as an orphan. The parent is not
  notified.
* Group leader exit while other threads live: the leader's exit code is saved
  and the leader moves to `TASK_EXITING`, a state the scheduler never picks.
  The parent sees nothing yet.
* Last thread exit: the leader is marked `TASK_DEAD` (or the exiting thread
  itself if it is the leader) and `SIGCHLD`/`wait4` report the group with the
  exit code of the last exiting thread.
* `exit_group` exits every thread of the group: the caller takes the group
  exit path and the remaining threads are marked dead.

## 6. Robust futexes

A robust mutex is an ordinary futex word (owner tid in the low 30 bits) plus a
per-thread list registered with `SYS_SET_ROBUST_LIST`. The head is
`{next, futex_offset, pending}` (24 bytes) and each entry starts with its own
`next` pointer; the futex word is at `entry + futex_offset`.

On `SYS_exit` (before `clear_child_tid`, while the mm is still mapped) the
kernel:

1. reads the head and `next` with `copy_from_user`;
2. walks the list up to 1024 entries, rejecting wrapped offsets, misaligned
   words and addresses outside the user range;
3. for each word still owned by `cur->id`, writes
   `(word & FUTEX_WAITERS) | FUTEX_OWNER_DIED` and wakes one futex waiter on
   `(mm, uaddr)`;
4. processes `pending` as well, so a thread that died between its user-space
   CAS and clearing `pending` is still covered (re-processing is harmless).

`pthread_mutex_lock` sees the owner-died bit, takes the lock and returns
`EOWNERDEAD`; `pthread_mutex_consistent` clears the bit. `SYS_GET_ROBUST_LIST`
(274) reports the caller's own head and the 24-byte size, which is what musl
probes before enabling `PTHREAD_MUTEX_ROBUST`.

Because the whole group shares one mm, `exit_group` does not need to walk the
other threads' lists: the group is gone and nothing can observe those words
afterwards. A thread's own exit always walks its list.

## 7. Priority-inheritance futexes

`FUTEX_LOCK_PI`, `FUTEX_TRYLOCK_PI` and `FUTEX_UNLOCK_PI` implement the Linux
owner-tid protocol, not real priority inheritance: the kernel does not
schedule by priority, so there is no boost and no owner chain. The lock word
is `owner_tid | FUTEX_WAITERS | FUTEX_OWNER_DIED`:

* `LOCK_PI` acquires a free word (even with `WAITERS` set, which only reports
  contention), keeps `OWNER_DIED` so musl's follow-up trylock returns
  `EOWNERDEAD`, returns `EDEADLK` when the caller already owns it, and blocks
  on a contended word by publishing `WAITERS` and returning the pending
  sentinel (the dispatcher retries the SVC after a wake).
* `TRYLOCK_PI` returns `EBUSY` instead of blocking.
* `UNLOCK_PI` CASes the word to `word & FUTEX_WAITERS` and wakes one waiter;
  the wake also bumps the wake generation, so a locker that lost the CAS race
  retries instead of sleeping on a free word.
* The kernel-side CAS bypasses the user fault handler, so the target page is
  first made writable (`mmu_cow_fault` + `mmu_user_page_writable`); a
  read-only mapping is `EFAULT`.
* `WAIT_REQUEUE_PI`/`CMP_REQUEUE_PI` remain `ENOSYS` (no waiter moving).

## 8. `vfork`, `execve` and the ASID leak that is now fixed

`clone(CLONE_VM|CLONE_VFORK)` (what musl's `posix_spawn()` and `vfork()` use)
creates a separate process that shares the caller's mm but is not a thread.
The parent is suspended until the child calls `execve` or exits: the retried
`clone` SVC returns the pending sentinel, the parent blocks, and
`sched_vfork_complete()` wakes it. `exec_common()` then gives the child a
fresh mm/ASID (detaching it from the parent's address space), applies
`FD_CLOEXEC`, and returns the new user `SP`; the dispatcher compares it with
the old `sp` to know that `execve` succeeded.

The parent's `vfork_child_id` must stay set until the parent consumes it. An
earlier version cleared it in `sched_vfork_complete()`, so every retry of the
parent's clone SVC created *another* child: each child exec'd, allocated an
ASID and became an unreaped zombie. Live ASIDs grew monotonically, the 8-bit
pool wrapped every 255 allocations, and the old rollover reissued a tag still
in use on another CPU, which surfaced as a rare permission fault in an
unrelated process. The fix keeps the id until the parent's retried clone
reports `vfork_result`; a guest regression test checks that one `vfork`
creates exactly one child and that ASID use does not grow.

## 9. Deferred

* `FUTEX_WAIT_REQUEUE_PI`/`FUTEX_CMP_REQUEUE_PI` → `ENOSYS`.
* `get_robust_list` exposes only the caller's list (no ptrace access).
* Per-thread signal *handler* sharing (`CLONE_SIGHAND` is accepted, but each
  thread keeps its own dispositions for now); the thread mask is per-thread.
* `CLONE_PTRACE`/`CLONE_NEWNS`/`CLONE_PARENT`/`CLONE_UNTRACED` remain
  `ENOSYS`.
