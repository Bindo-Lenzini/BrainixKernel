# Syscall authorization matrix

This matrix records the authorization boundary implemented at each syscall.
“Capability” includes both explicit IPC/file descriptor rights and the
credential checks applied to BKFS objects. It describes current code, not a
claim of complete POSIX or object-capability semantics.

User pointers are separately checked by the `copy_{from,to}_user` helpers or
the relevant VM operation. These checks are not a substitute for authorization.
Unknown syscall numbers and number 4 are rejected by the dispatcher default.

| Number | Syscall | Resource / authorization required | Enforcement and regression evidence |
|---:|---|---|---|
| 0 | `SYS_WRITE` | Writable file/pipe descriptor, console IPC `SEND` right, or kernel-assigned window output context | Per-resource checks in `sys_write`; console capability regression in QEMU smoke |
| 1 | `SYS_EXIT` | Current task only | Exits the calling thread: a non-leader dies alone, a group leader with live threads parks in `TASK_EXITING`, and the last thread turns the group dead and reports it once to the parent. `CLONE_CHILD_CLEARTID`/`set_tid_address` words are zeroed and their futex woken |
| 2 | `SYS_YIELD` | Current task scheduler state | Scheduler yield |
| 3 | `SYS_READ` | Readable file/pipe descriptor, console IPC `RECEIVE` right, or kernel-assigned console-server role for UART input | Per-resource checks in `sys_read`; console capability regression in QEMU smoke |
| 4 | Reserved | None | Not dispatched |
| 5 | `SYS_CLOSE` | Descriptor present in current task's fd table | `fd_used` and `task_fd_release` |
| 6 | `SYS_BRK` | Current user address space | Requires current user task; maps only within user heap range |
| 7 | `SYS_EXEC` | Current task and an available, valid executable image | Image lookup, ELF validation, new address space; credentials retained and backend role cleared. The new initial stack is the Linux layout (argc/argv/envp/auxv with `AT_PHDR` pointing at a kernel copy of the program headers, `AT_RANDOM` from the kernel RNG, and the caller's real/effective ids); the old address space, stack and mmap arena are torn down only after the new image and stack are fully built |
| 8 | `SYS_FORK` | Current user task/address space | COW clone; credentials and descriptors inherited |
| 9 | `SYS_WAIT` | Child relationship to current task | Matches `parent_id`; only parent can reap child |
| 10 | `SYS_READDIR` | BKFS read permission for the selected visible entry | `bkfs_list_for` with current credentials |
| 11 | `SYS_PIPE` | Creation of a private pipe pair | New read/write descriptors installed in caller |
| 12 | `SYS_DUP2` | Existing source descriptor in caller | Retains source resource before replacing caller's target; rights copied, not increased |
| 13 | `SYS_SOCKET` | Supported socket protocol | Creates a caller-owned socket descriptor; no per-user network policy exists |
| 14 | `SYS_SENDTO` | Socket descriptor and valid destination/buffer | Descriptor type and user-copy checks |
| 15 | `SYS_RECVFROM` | Socket descriptor and valid output buffers | Descriptor type and transactional receive/copy checks |
| 16 | `SYS_BIND` | Socket descriptor | Descriptor type; privileged-port policy is not implemented |
| 17 | `SYS_CONNECT` | TCP descriptor and valid destination | Descriptor type and user-copy checks |
| 18 | `SYS_SEND` | TCP descriptor | Descriptor type and bounded user copy |
| 19 | `SYS_RECV` | TCP descriptor | Descriptor type; receive data consumed only after successful copy |
| 20 | `SYS_IPC_PAIR` | Creation of a private channel; both endpoints start with all IPC rights | `sys_ipc_pair` |
| 21, 32 | `SYS_IPC_SEND`, `SYS_IPC_SEND_WAIT` | IPC endpoint `SEND` right | `sys_ipc_send`; VFS proxies additionally validate operation and file rights |
| 22, 33 | `SYS_IPC_RECV`, `SYS_IPC_RECV_WAIT` | IPC endpoint `RECEIVE` right | `sys_ipc_recv`; output copied before message consumption |
| 23–26 | `SYS_GETUID`, `SYS_GETEUID`, `SYS_GETGID`, `SYS_GETEGID` | Current task's own credentials | Reads current task credential fields |
| 27 | `SYS_GETGROUPS` | Current task's own credential data | Validates size/count; copies only the caller's supplementary groups |
| 28 | `SYS_SETGROUPS` | `CAP_SETGID` | Checked by `cred_set_supplementary_groups`; range/count and complete input validated |
| 29 | `SYS_CHMOD` | File owner or `CAP_FOWNER`; setgid behavior also depends on group membership / `CAP_FSETID` | `bkfs_chmod_for`; BKFS credential tests and user smoke |
| 30 | `SYS_CHOWN` | Owner-limited UID/GID changes or `CAP_CHOWN` | `bkfs_chown_for`; invalid IDs and unprivileged ownership changes tested |
| 31 | `SYS_IPC_MAP` | Endpoint `MAP` right and valid user mapping | `sys_ipc_map`; mapping/refcount and user VA validation |
| 34 | `SYS_IPC_SEND_ENDPOINT` | Transport `SEND|DELEGATE`, transferred endpoint `DELEGATE`, requested rights a subset | `sys_ipc_send_endpoint`; IPC capability tests |
| 35 | `SYS_IPC_RECV_ENDPOINT` | Transport `RECEIVE`; a free descriptor slot for the received endpoint | `sys_ipc_recv_endpoint`; received rights remain those delegated |
| 36 | `SYS_IPC_PAIR_RIGHTS` | Caller chooses nonempty supported subsets for the two newly created endpoints | `sys_ipc_pair` validates both masks |
| 37 | `SYS_FD_RESTRICT` | Supported file/VFS descriptor and rights subset of current rights | `sys_fd_restrict`; attenuation is monotonic |
| 38 | `SYS_IPC_SEND_FILE` | Transport `SEND|DELEGATE`; file `DELEGATE`; requested file rights a subset | `sys_ipc_send_file`; initrd write delegation is rejected |
| 39 | `SYS_IPC_RECV_FILE` | Transport `RECEIVE`; valid transferred file capability and free descriptor slot | `sys_ipc_recv_file`; transferred rights are preserved, not expanded |
| 40 | `SYS_OPEN_BACKEND` | Kernel-assigned VFS backend role | Dispatcher checks `vfs_backend`; `sys_open` applies BKFS credentials and descriptor rights |
| 41 | `SYS_VFS_FD` | Backend role to register proxy rights; otherwise a registered channel and a subset of its rights | `sys_vfs_fd`; VFS smoke tests reject unregistered escalation |
| 42 | `SYS_IPC_SEND_VFS` | Transport `SEND|DELEGATE`; registered VFS proxy `DELEGATE`; transfer rights subset | `sys_ipc_send_vfs`; VFS proxy transfer/attenuation smoke tests |
| 43 | `SYS_IPC_RECV_VFS` | Transport `RECEIVE`; valid registered proxy transfer and free descriptor slot | `sys_ipc_recv_vfs`; VFS proxy transfer/attenuation smoke tests |
| 89 | `SYS_GETPID` | Current task identity | `sys_getpid` returns `sched_current()->id`; `-ESRCH` without a task |
| 90 | `SYS_GETPPID` | Current task parent identity | `sys_getppid` returns `sched_current()->parent_id`; `-ESRCH` without a task |
| 91 | `SYS_LSEEK` | Open descriptor with a live capability token and read/write right; seekable kernel file (initrd/BKFS) | `sys_lseek`; rejects missing descriptors with `EBADF`, pipes/sockets/IPC/console with `ESPIPE`, invalid whence/negative offsets with `EINVAL`, and offsets beyond the descriptor's 32-bit range with `EOVERFLOW`. VFS proxies are brokered through `vfsd`: the kernel `VFS_OP_SEEK` gate validates message shape, file read/write rights, and the live VFS-node capability token |
| 92 | `SYS_STAT` | Current task credentials; BKFS (when mounted) or initrd path lookup | `sys_stat`; path bounded to 128 bytes (`ENAMETOOLONG`), null/faulting pointers rejected (`EFAULT`), missing names `ENOENT`. BKFS metadata is returned by name lookup; there is no directory search-permission model yet |
| 93 | `SYS_FSTAT` | Open descriptor (or unallocated standard fd 0–2); live read/write capability token for kernel-backed files | `sys_fstat`; invalid/attenuated descriptors and unknown descriptor types return `EBADF`; reports files, console, pipes, sockets, and IPC channels. VFS proxies use the brokered `VFS_OP_FSTAT` gate with the same message-shape, file-rights, and capability-token checks |
| 94 | `SYS_UNAME` | Current user address space for the 390-byte output | `sys_uname`; validates via `copy_to_user` (`EFAULT`) |
| 95, 96 | `SYS_CLOCK_GETTIME`, `SYS_CLOCK_GETRES` | Read-only time sources; validated clock id and output pointer | `sys_clock_gettime`/`sys_clock_getres`; support `CLOCK_REALTIME`, `CLOCK_MONOTONIC`, `CLOCK_MONOTONIC_RAW`, `CLOCK_BOOTTIME`; unsupported ids `EINVAL`, bad output pointers `EFAULT` |
| 97 | `SYS_GETRANDOM` | Caller output buffer with bounded per-call length (512 bytes) and validated flags | `sys_getrandom`; rejects unknown flag bits (`EINVAL`), null/bad buffers (`EFAULT`), serializes kernel PRNG draws under an IRQ-safe lock. Returns a short count above 512 bytes; flags do not alter the entropy source |
| 98 | `SYS_NANOSLEEP` | Current task; validated `timespec` request pointer | `sys_nanosleep`; blocks on a per-task monotonic deadline woken by the timer IRQ (spurious wakeups retry against the same deadline); validates input (`EFAULT`/`EINVAL`/`EOVERFLOW`). A deliverable signal interrupts with `EINTR`, clears the deadline, and (for a relative request) writes the unslept time to `rem`; `nanosleep` is never restarted by `SA_RESTART` |
| 99 | `SYS_MMAP` | Current address space; page-aligned hint; length rounded to pages; `MAP_PRIVATE` anonymous or file-backed | `sys_mmap`; arena is bounded to `[USER_MMAP_BASE, USER_MMAP_MAX)` with a 1 MB guard below the stack. Rejects `MAP_SHARED`/`MAP_FIXED`/unknown flags, writable+executable protections (W^X), zero/overflowing lengths, and arena exhaustion (`ENOMEM`). Anonymous mappings need `MAP_ANONYMOUS` and `fd == -1` with a zero offset (`ENODEV` otherwise) and get zeroed pages. A file-backed `MAP_PRIVATE` mapping needs a readable BKFS/initrd descriptor and a page-aligned offset (`EINVAL`), a dead descriptor is `EBADF`, a write-only descriptor `EACCES`, and any other descriptor type `ENODEV`; the file is snapshotted into private pages, so writes stay local, the region past EOF reads as zeros, and `MAP_SHARED` would need a page cache and is `EINVAL` |
| 100 | `SYS_MUNMAP` | Current address space; page-aligned range inside the mmap arena | `sys_munmap`; rejects null/unaligned addresses, zero or overflowing lengths, and ranges outside the arena (`EINVAL`). Unmapped holes are tolerated; the page tables and physical pages are released |
| 101 | `SYS_MPROTECT` | Current address space; page-aligned range inside the mmap arena | `sys_mprotect`; validates range and protection (`PROT_NONE`/read/write/exec, W^X), breaks COW before granting write, and copies fork-shared read-only pages before write access so a child cannot modify the parent. Fails with `ENOMEM` if a page is absent, still COW-shared after the unshare attempt, or the protection change violates W^X bookkeeping. Device mappings are never in the arena, so `mprotect` cannot rewrite MMIO attributes |
| 102 | `SYS_RT_SIGACTION` | Current task; `sigsetsize == 8`; user handler and restorer inside the user VA range | `sys_rt_sigaction`; `SIGKILL`/`SIGSTOP` rejected (`EINVAL`), invalid signal `EINVAL`, bad `act`/`oldact` pointers `EFAULT`, handler outside user space `EFAULT`, caught signal without a valid user restorer `EINVAL`. Stores the flags (`SA_RESTART`, `SA_SIGINFO`, `SA_NODEFER`, `SA_RESETHAND`) and the per-action mask. Only the calling task's own action table is modified |
| 103 | `SYS_RT_SIGPROCMASK` | Current task; `sigsetsize == 8` | `sys_rt_sigprocmask`; `how` must be `SIG_BLOCK`/`SIG_UNBLOCK`/`SIG_SETMASK` (`EINVAL`), `SIGKILL`/`SIGSTOP` are force-cleared from any requested mask, bad `set`/`oldset` pointers `EFAULT`. Affects only the caller |
| 104 | `SYS_KILL` | Target task exists and is not dead/reaped; sender is the target, the same effective uid, uid 0, or holds `CAP_KILL` | `sys_kill`; `pid > 0` names one process, `0` the caller's process group, `-1` every process the caller may signal (skipping itself), and `pid < -1` the process group `-pid`. A group with no live member is `ESRCH`, invalid signal `EINVAL`, permission failure `EPERM`. `kill(pid, 0)` is a permission-only probe. Posts to the target's pending set with `SI_USER` origin (sender pid/uid for `SA_SIGINFO`), marks a blocked/in-syscall target for `EINTR`/restart, and wakes a blocked target. `SIGCHLD` is posted by the kernel when a child exits with the child pid/uid and `CLD_EXITED`/`CLD_KILLED` |
| 105 | `SYS_RT_SIGRETURN` | Current task; frame pointer in `x0` must be readable user memory | `signal_rt_sigreturn`; validates the saved frame (readable via `copy_from_user`, non-zero `ELR`/`SP` below `USER_VA_LIMIT`), restores x0–x30/ELR/SP, forces `SPSR_EL0t`, and restores the saved blocked mask. If that exact frame was interrupted by an `SA_RESTART` syscall, restores the saved `x0–x5` and rewinds `ELR` by one instruction to re-issue the SVC. A bad frame terminates the task with `SIGSEGV` instead of returning to a privileged state |
| 106 | `SYS_CLOCK_NANOSLEEP` | Current task; validated `timespec` request pointer; supported clock id and flags | `sys_clock_nanosleep`; accepts `CLOCK_REALTIME`/`MONOTONIC`/`MONOTONIC_RAW`/`BOOTTIME` (`EINVAL` otherwise) and only the `TIMER_ABSTIME` flag (`EINVAL` for other bits), null request `EFAULT`, invalid `timespec` `EINVAL`/`EOVERFLOW`. Relative requests use the monotonic now; absolute requests are converted to a monotonic deadline (already expired returns 0 without blocking; realtime has one-second RTC resolution). Blocks through the same per-task deadline as `nanosleep`; a signal returns `EINTR` (never restarted) and fills `rem` for relative requests |
| 107 | `SYS_FCNTL` | Current task; a live descriptor in the caller's fd table (or an implicit console fd 0–2 for the flag commands) | `sys_fcntl`; `F_DUPFD`/`F_DUPFD_CLOEXEC` take the lowest free slot at or above `arg` (clamped to fd 3, negative/out-of-range `arg` is `EINVAL`, no free slot `EMFILE`), retain the underlying resource, mint an independent capability token, and set/clear `FD_CLOEXEC`. `F_GETFD`/`F_SETFD` read/write `FD_CLOEXEC`; `F_GETFL` reports the POSIX `O_*` access mode plus `O_LARGEFILE`/`O_APPEND`/`O_NONBLOCK`; `F_SETFL` stores only `O_APPEND`/`O_NONBLOCK`. No file locking or `SIGIO` owner tracking: `F_GETLK`/`F_SETLK`/`F_SETLKW`/`F_GETOWN`/`F_SETOWN` return `ENOSYS`. Unknown commands `EINVAL`, bad descriptors `EBADF`. Only the caller's descriptor table changes |
| 108 | `SYS_IOCTL` | Current task; descriptor must be the implicit console (fd 0–2 with no kernel fd slot) | `sys_ioctl`; every other descriptor returns `ENOTTY`. `TCGETS`/`TCSETS`/`TCSETSW`/`TCSETSF` exchange a 36-byte asm-generic `termios` (Linux console defaults are reported; there is no line discipline, so settings are accepted but not enforced), `TIOCGWINSZ`/`TIOCSWINSZ` read/write a per-task console geometry (default 24×80, inherited across `fork`), `FIONBIO` toggles `O_NONBLOCK` for the implicit console, `FIONREAD` reports 0 buffered bytes, `TCFLSH` is a no-op. Null arguments `EFAULT`; unknown requests `ENOTTY`. No kernel memory or other task's state is reachable |
| 109 | `SYS_READV` | Current task; live descriptor (or implicit console fd 0) and an `iovec` array inside the user VA range | `sys_readv`; `posix_iovec_validate()` rejects `iovcnt < 0`/`> IOV_MAX` (`EINVAL`), a null vector with segments (`EFAULT`), and a summed length above `SSIZE_MAX` (`EOVERFLOW`); unusable descriptors `EBADF`. Each segment is fetched with `copy_from_user` and read through the same per-descriptor path as `read` (initrd, BKFS, pipes, IPC, console), so no new access path exists. A short segment ends the transfer, bytes already moved are returned on a later fault/signal, and `-EAGAIN` is returned only when nothing was transferred |
| 110 | `SYS_WRITEV` | Same as `SYS_READV`, with write rights on each descriptor | `sys_writev`; identical validation and per-segment dispatch as `readv`. A short segment ends the transfer; partial progress is returned instead of an error. `-EAGAIN` is reported only with zero progress, so the dispatcher may block and retry the console write without duplicating data. VFS proxy descriptors are handled in userland by the libc wrapper (one broker RPC per segment) |
| 111 | `SYS_GETCWD` | Current task; writable user buffer of `size` bytes | `sys_getcwd`; the namespace is flat (only the root exists), so it writes `/` and returns the length including the terminator. Null buffer `EFAULT`, `size == 0` `EINVAL`, `size < 2` `ERANGE` |
| 112 | `SYS_ACCESS` | Current task credentials; path bounded to 128 bytes | `sys_access`; accepts only `F_OK`/`R_OK`/`W_OK`/`X_OK` (`EINVAL` otherwise), null/faulting pointers `EFAULT`, over-long paths `ENAMETOOLONG`. Resolves with the same lookup as `stat` (BKFS metadata, initrd files as `0444`) and checks the caller's real uid/gid bits with `cred_may_access()` (`EACCES` on denial, `ENOENT` when missing). There are no symlinks or subdirectories (the root itself is reachable as a directory descriptor via `SYS_OPENAT` + `O_DIRECTORY`); `SYS_FACCESSAT` (132) adds the `AT_FDCWD` form |
| 113 | `SYS_OPENAT` | Current task credentials; `dirfd` is `AT_FDCWD` or ignored for an absolute path; path bounded to 128 bytes; validated `mode` | `sys_openat`; takes the POSIX `O_*` encoding, rejects a bad access mode or unsupported bits with `EINVAL`, `O_EXCL` without `O_CREAT`/`O_TRUNC` with a read-only mode `EINVAL`, mode above `0777` `EINVAL`, null path `EFAULT`, empty path `ENOENT`. A relative path with a live descriptor is `ENOTDIR` and with an invalid one `EBADF`; `/` is `EISDIR`; the leading slashes are stripped because the namespace is flat. Honours the creation mode and `O_EXCL` (`EEXIST`), applies `O_CLOEXEC`/`O_APPEND`/`O_NONBLOCK` to the new descriptor, enforces the same BKFS/initrd rights as `open`, mints a descriptor capability token, and returns a kernel descriptor (`EMFILE` when the table is full) |
| 114 | `SYS_POSIX_READ` | Current task; live descriptor (or implicit console fd 0) and a readable user buffer | `sys_posix_read`; buffer outside the user VA range `EFAULT`, missing descriptor `EBADF`, console backpressure `EAGAIN`, other internal failures `EIO`. Same per-descriptor path as `SYS_READ` (initrd, BKFS, pipes, IPC, console), so no new access path exists |
| 115 | `SYS_POSIX_WRITE` | Same as `SYS_POSIX_READ`, with write rights | `sys_posix_write`; identical validation and dispatch as `read`, and the legacy `O_APPEND`/`O_NONBLOCK` descriptor state is honoured |
| 116 | `SYS_POSIX_CLOSE` | Current task; live descriptor | `sys_posix_close`; releases the descriptor and its capability token through the same teardown as `SYS_CLOSE`. Closing the implicit console descriptors 0–2 is a successful no-op because they own no slot; an unused descriptor is `EBADF` |
| 117 | `SYS_EXIT_GROUP` | Current thread group | `do_exit_group`; marks every other live task of the group dead, drops their `mm->live` references, then runs the normal `SYS_EXIT` path so the group is reported exactly once. A task already running on another CPU is retired at its next exception boundary |
| 118 | `SYS_FSTATAT` | Current task credentials; `dirfd` is `AT_FDCWD` or ignored for an absolute path; path bounded to 128 bytes | `sys_fstatat`; reuses the `stat` lookup and permission rules, strips leading slashes, reports `/` as a `0555` directory. Null/over-long/faulting path `EFAULT`/`ENAMETOOLONG`; `AT_EMPTY_PATH` becomes `fstat(dirfd)`, other flags `EINVAL`; a relative path with a live descriptor is `ENOTDIR` and with an invalid one `EBADF` |
| 119 | `SYS_SET_TID_ADDRESS` | Current task | `sys_set_tid_address`; stores the caller's user word as `clear_child_tid` (zeroed and woken at thread exit) and returns the per-thread tid. Only this thread's own word is ever written; it grants no authority over another task |
| 120 | `SYS_DUP3` | Current task; a live source descriptor and an in-range target slot | `sys_dup3`; `oldfd == newfd` `EINVAL`, flags other than `O_CLOEXEC` `EINVAL`, invalid slots `EBADF`. Reuses `dup2`'s retain/release and re-mints the target's capability token, then tags `FD_CLOEXEC` when requested |
| 121 | `SYS_PIPE2` | Current task; writable user pair of `int` | `sys_pipe2`; flags other than `O_CLOEXEC`/`O_NONBLOCK` `EINVAL`, null/faulting pair `EFAULT`, no free pipe or descriptor `EMFILE`. Both ends inherit the requested status/close-on-exec bits |
| 122 | `SYS_DUP` | Current task; a live descriptor (implicit console fd 0–2 excluded) | `sys_dup`; allocates the lowest free slot and shares the resource through `dup2`'s retain/release path, re-minting the capability token. The implicit console descriptors own no slot, so duplicating them is `EMFILE`; a missing descriptor is `EBADF` and a full table `EMFILE` |
| 123 | `SYS_TKILL` | Current task; target tid and a signal number | `sys_tkill`; identical to `SYS_KILL`, and the tid may name a thread (`gettid()` value) of any group. Signal delivery remains subject to the same permission rules |
| 124 | `SYS_FUTEX` | Current task and its address space; the word is read with `copy_from_user` and the wait is keyed by `(mm, uaddr)` | `sys_futex`; `WAIT`/`WAIT_BITSET` re-check the user word, register a waiter and block through the retried-syscall path (lost wakes are closed by a scheduler wake generation); `WAKE`/`WAKE_BITSET` wake up to `val` matching waiters and always bump the generation; `REQUEUE`/`CMP_REQUEUE` wake both words (spurious wakes are legal). `LOCK_PI`/`TRYLOCK_PI`/`UNLOCK_PI` implement the Linux owner-tid lock word (owner tid in `FUTEX_TID_MASK`, `FUTEX_WAITERS` while contended, `FUTEX_OWNER_DIED` after a robust death) without a priority boost; `WAIT_REQUEUE_PI`/`CMP_REQUEUE_PI` and `FUTEX_FD` are `ENOSYS`. A robust mutex is a plain futex: `SYS_EXIT` walks the thread's robust list (fault-checked, bounded, `pending` included), leaves `(word & FUTEX_WAITERS) | FUTEX_OWNER_DIED` when the tid still owns the word, and wakes one waiter |
| 125 | `SYS_GETITIMER` | Current task | `ENOSYS`; interval timers are not implemented |
| 126 | `SYS_SETITIMER` | Current task | `ENOSYS`; interval timers are not implemented |
| 127 | `SYS_SET_ROBUST_LIST` | Current task | `sys_set_robust_list`; validates the list length (24 bytes, `EINVAL` otherwise) and stores the caller's own list head (a null pointer clears it). The list is walked only when this thread exits, and only addresses inside its own address space are touched |
| 128 | `SYS_SCHED_SETSCHEDULER` | Current task | `ENOSYS`; there is no POSIX scheduler policy interface |
| 129 | `SYS_SCHED_GETSCHEDULER` | Current task | `ENOSYS`; there is no POSIX scheduler policy interface |
| 130 | `SYS_SCHED_GETPARAM` | Current task | `ENOSYS`; there is no POSIX scheduler parameter interface |
| 131 | `SYS_RT_SIGQUEUEINFO` | Current task | `ENOSYS`; queued realtime signals are not implemented |
| 132 | `SYS_FACCESSAT` | Current task credentials; `dirfd` is `AT_FDCWD` or ignored for an absolute path; path bounded to 128 bytes | `sys_faccessat`; the `faccessat` form of `access` (same real-uid permission check and lookup). Accepts `AT_EACCESS`/`AT_SYMLINK_NOFOLLOW` for compatibility, other flags `EINVAL`; a relative path resolves against `AT_FDCWD` or a live root directory descriptor, against any other live descriptor is `ENOTDIR`, and against an invalid one `EBADF`; `/` always exists |
| 133 | `SYS_GETDENTS64` | Current task; a directory descriptor from `openat("/", O_RDONLY)` and a writable user buffer (clamped to 2048 bytes) | `sys_getdents64`; emits Linux `linux_dirent64` records for `.`, `..`, the initrd files and the BKFS inodes the caller may read. `d_ino` matches `stat`/`fstat`, `d_type` is `DT_DIR` or `DT_REG`. A non-directory descriptor is `ENOTDIR`, a buffer too small for the first record `EINVAL`, and the descriptor offset advances only by the records copied; end of directory returns 0 |
| 134 | `SYS_UNLINKAT` | Current task credentials; `dirfd` is `AT_FDCWD`, a live root directory descriptor, or ignored for an absolute path | `sys_unlinkat`; removes a BKFS file through `bkfs_delete_for` (owner or `CAP_FOWNER`). Only flag 0 is accepted; `AT_REMOVEDIR` on a file is `ENOTDIR`, other bits `EINVAL`, the initrd is `EROFS`, `/` is `EISDIR`, and a missing name `ENOENT`. Directory removal is not implemented (flat namespace) |
| 135 | `SYS_POLL` | Current task; up to 32 user `pollfd` entries | `sys_poll`; reports `POLLIN`/`POLLOUT` plus `POLLHUP`/`POLLERR`/`POLLNVAL` for console descriptors, pipes, initrd/BKFS files, directory descriptors, UDP/TCP sockets and IPC endpoints. Unknown event bits `EINVAL`, a null or out-of-range array `EFAULT`. A positive timeout sleeps on the monotonic timer, a negative timeout blocks until the scheduler wake generation changes, and a signal interrupts with `EINTR` |
| 136 | `SYS_PPOLL` | Same as `SYS_POLL`; the timeout is a relative `timespec` | `sys_ppoll`; identical readiness semantics with a nanosecond timeout. The temporary signal mask is accepted but ignored (delivery uses the task's mask); a zero timeout never blocks |
| 137 | `SYS_WAIT4` | Current task; an optional writable status word and a 144-byte `rusage` | `sys_wait4`; reaps a dead child (`pid > 0` that child, `pid == 0` any child in the caller's process group, `-1` any child, `pid < -1` any child in group `-pid`) and returns its id with the encoded wait status (exit code in bits 8–15, terminating signal in the low 7 bits). `WNOHANG` returns 0 without blocking, `WUNTRACED`/`WCONTINUED` are accepted (no job control yet), other bits `EINVAL`; no child `ECHILD`, bad pointers `EFAULT`. Without `WNOHANG` it blocks on the scheduler wake generation and is retried when a child exits |
| 138 | `SYS_WAITID` | Same task, plus a writable 128-byte `siginfo_t` | `sys_waitid`; `P_ALL` waits for any child, `P_PID` for `id` (a non-child is `ECHILD`), `P_PGID` for any child in group `id` (`0` means the caller's group); `P_PIDFD` is `EINVAL`. Requires at least one of `WEXITED`/`WSTOPPED`/`WCONTINUED`; `WNOWAIT` reports the child without reaping it, `WNOHANG` zeroes the siginfo and returns 0 when nothing has exited. Fills `SIGCHLD` with `CLD_EXITED`/`CLD_KILLED`, `si_pid`, `si_uid` and `si_status` |
| 139 | `SYS_CLONE` | Current task; the child inherits credentials, and a thread additionally shares the parent's address space, fd table, fs state and CSpace with refcounts | `sys_clone`; without `CLONE_VM` it is a plain process fork (COW address space, copied descriptors, child returns 0 and the parent its id, `fork_process()`). With `CLONE_VM|CLONE_THREAD` it creates a thread on the caller-provided stack with its own TLS (`CLONE_SETTLS`), optionally writing the tid (`*SETTID`), registering `CLONE_CHILD_CLEARTID`, and accepting `CLONE_DETACHED`; the child shares `mm`/fd table/fs/CSpace and `mm->live` counts the group. `CLONE_VM|CLONE_VFORK` (the `vfork()`/`posix_spawn()` shape) creates a separate process that shares the caller's `mm` without `CLONE_THREAD`; the parent is suspended until the child calls `execve` or exits, and the retried `clone` SVC then reports the child id. The parent is never interrupted, so a pending signal is left queued. `CLONE_VM` without `CLONE_THREAD`/`CLONE_SIGHAND`/`CLONE_VFORK` is `EINVAL`; `CLONE_PTRACE`/`CLONE_NEWNS`/`CLONE_PARENT`/`CLONE_UNTRACED` are `ENOSYS`; an exit signal other than 0 or `SIGCHLD` is `EINVAL`; a misaligned stack or a null `*SETTID` target is `EINVAL`/`EFAULT` |
| 140–143 | `SYS_POSIX_GETUID`/`GETEUID`/`GETGID`/`GETEGID` | Current task's credentials | `sys_posix_getid`; return the real/effective uid and gid as a non-negative value (`ESRCH` only when the task has no credentials). Distinct from the legacy 23–26 numbers, which keep the bare `-1` sentinel |
| 144 | `SYS_GETTID` | Current task | `sys_gettid`; the per-thread task id (`getpid` returns the thread-group id, which differs once `CLONE_THREAD` is used) |
| 145 | `SYS_GETPGID` | `pid` is 0, the caller's own id or a live task | `sys_getpgid`; returns the process-group id shared by the task's threads (`ESRCH` for an unknown pid, `EINVAL` for a negative one) |
| 146 | `SYS_SETPGID` | `pid` is 0/the caller, or a direct child that has not exec'd; `pgid` is 0, the caller or a group in the same session | `sys_setpgid`; moves the process to `pgid` (0 means its own id). A session leader is `EPERM` (POSIX), a child that already exec'd is `EACCES`, a foreign task `EPERM`, an unknown pid `ESRCH`, a group in another session `EPERM` |
| 147 | `SYS_SETSID` | Current task, unless it is already a process-group leader | `sys_setsid`; starts a new session and process group led by the caller and returns its id; a group leader is `EPERM` |
| 148 | `SYS_GETSID` | `pid` is 0, the caller's own id or a live task | `sys_getsid`; returns the session id of the task's process (`ESRCH` for an unknown pid, `EINVAL` for a negative one) |
| 149 | `SYS_GETRLIMIT` | Current task; a writable 16-byte `rlimit` | `sys_getrlimit`; resource 0–15 only (`EINVAL`), bad pointer `EFAULT`. `RLIMIT_NOFILE` reports `TASK_MAX_FDS`, `RLIMIT_STACK` the 16 KB user stack, `RLIMIT_NPROC` 256, the rest `RLIM_INFINITY` |
| 150 | `SYS_SETRLIMIT` | Same, a readable `rlimit` | `sys_setrlimit`; validates the resource and the pointer, then accepts the request. Limits are not enforced yet |
| 151 | `SYS_PRLIMIT64` | `pid` is 0 or the caller's own id | `sys_prlimit64`; `new`/`old` are optional and behave like `setrlimit`/`getrlimit`; another pid is `EPERM` |
| 152 | `SYS_UMASK` | Current task | `sys_umask`; stores `mask & 0777` and returns the previous mask (default `022`, inherited across fork/exec). BKFS modes are fixed, so it is reported but not applied |
| 153 | `SYS_FTRUNCATE` | `fd` is a writable BKFS descriptor owned by the caller | `sys_ftruncate`; resizes the inode to an exact length (`bkfs_truncate_to_for`). Negative length `EINVAL`, bad fd `EBADF`, initrd `EROFS`, read-only or non-BKFS descriptors `EINVAL`, length past `BKFS_MAX_FILE_SIZE` `EINVAL` |
| 154 | `SYS_TRUNCATE` | A BKFS path and the caller's write access | `sys_truncate`; same resize by path, opening the inode for the check. Missing file `ENOENT`, initrd `EROFS`, root `EISDIR`, no write access `EINVAL` |
| 155 | `SYS_FSYNC` | A live BKFS or initrd descriptor | `sys_fsync`; BKFS writes go straight to the block device, so this only validates the descriptor and returns 0. Bad fd `EBADF`, pipes/sockets/console/directories `EINVAL` |
| 156 | `SYS_FDATASYNC` | Same as `SYS_FSYNC` | `sys_fsync`; identical validation-only flush |
| 157 | `SYS_SYNC` | No arguments | `0`; nothing is buffered in the kernel |
| 158 | `SYS_RENAMEAT` | A writable BKFS source the caller owns; `newdirfd`/`olddirfd` are the root | `sys_renameat`; rewrites the inode name and replaces an existing target (same ownership rule as unlink). Missing source `ENOENT`, initrd `EROFS`, root target `EBUSY`, no ownership `EACCES` |
| 159 | `SYS_RENAMEAT2` | Same as `SYS_RENAMEAT` | `sys_renameat2`; any flag other than 0 is `EINVAL` |
| 160 | `SYS_FCHMOD` | A live BKFS descriptor the caller owns (or `CAP_FOWNER`) | `sys_fchmod`; sets the mode through `bkfs_chmod_inode_for`. Mode > `07777` `EINVAL`, bad fd `EBADF`, console/pipe/socket/directory `EINVAL`, initrd `EROFS`, not the owner `EACCES` |
| 161 | `SYS_FCHMODAT` | A BKFS path the caller owns | `sys_fchmodat`; same rules by path; flags other than `AT_SYMLINK_NOFOLLOW` `EINVAL`, missing file `ENOENT` |
| 162 | `SYS_FCHOWN` | A live BKFS descriptor | `sys_fchown`; changes UID/GID through `bkfs_chown_inode_for` (unprivileged only selects member groups), clearing the setuid/setgid bits |
| 163 | `SYS_FCHOWNAT` | A BKFS path | `sys_fchownat`; the same ownership rules by path, `AT_SYMLINK_NOFOLLOW` accepted |
| 164 | `SYS_UTIMENSAT` | An existing BKFS path or a descriptor with `AT_EMPTY_PATH` | `sys_utimensat`; BKFS stores no timestamps, so the request is validated and accepted without a change. Missing file `ENOENT`, root `EISDIR`, unreadable `times` `EFAULT`, unknown flags `EINVAL` |
| 165 | `SYS_STATFS` | Any path the caller can name | `sys_statfs`; fills the Linux `struct statfs`. The root and BKFS files report 512-byte blocks, usable/free data blocks and the 256 inode slots; initrd files report their packed size and entry count; missing path `ENOENT` |
| 166 | `SYS_FSTATFS` | A live descriptor | `sys_fstatfs`; same report by descriptor. The console, pipes, sockets and IPC endpoints report a pseudo filesystem with no space; dead fd `EBADF` |
| 167 | `SYS_MKDIRAT` | A free name in the flat root | `sys_mkdirat`; BKFS has no directory inodes, so a taken name is `EEXIST` and anything else `EOPNOTSUPP`. Mode > `07777` `EINVAL`, bad dirfd `ENOTDIR`/`EBADF` |
| 168 | `SYS_LINKAT` | An existing BKFS source and a free target name | `sys_linkat`; one name per inode, so `EOPNOTSUPP`. Flags other than `AT_EMPTY_PATH` `EINVAL`, missing source `ENOENT`, initrd source `EROFS`, taken target `EEXIST` |
| 169 | `SYS_SYMLINKAT` | A free target name | `sys_symlinkat`; symlinks are not representable, so `EOPNOTSUPP` (taken name `EEXIST`, bad target pointer `EFAULT`) |
| 170 | `SYS_READLINKAT` | Any existing path | `sys_readlinkat`; no symlinks exist, so a regular file is `EINVAL` (what `realpath()` expects) and a missing path `ENOENT`. Null buffer or zero size `EINVAL` |
| 171 | `SYS_CHDIR` | A path | `sys_chdir`; the flat root is the only directory, so `/` succeeds, a file is `ENOTDIR` and a missing path `ENOENT` |
| 172 | `SYS_FCHDIR` | A root directory descriptor | `sys_fchdir`; a `TFD_DIR` descriptor succeeds, any other live descriptor is `ENOTDIR`, dead fd `EBADF` |
| 173 | `SYS_GETRUSAGE` | `who` is `RUSAGE_SELF`/`CHILDREN`/`THREAD` | `sys_getrusage`; no CPU-time accounting, so the 144-byte `struct rusage` is all zeros (like `wait4`). Unknown `who` `EINVAL`, bad pointer `EFAULT` |
| 174 | `SYS_TIMES` | Optional `struct tms` buffer | `sys_times`; returns the monotonic tick count (100 Hz) and writes a zeroed `struct tms` |
| 175 | `SYS_POSIX_GETGROUPS` | A size and an optional list | `sys_posix_getgroups`; no supplementary groups, so the count is 0 and nothing is written. Negative size `EINVAL`, missing list for a positive size `EFAULT`. Distinct from the legacy `SYS_GETGROUPS` (27) |
| 176 | `SYS_SIGALTSTACK` | An optional `stack_t` to install and an optional old one | `sys_sigaltstack`; validates the flags (`SS_DISABLE`/`SS_AUTODISARM`) and requires `ss_sp` plus `ss_size >= MINSIGSTKSZ` for a real stack. `SA_ONSTACK` delivery is not implemented, so the query reports `SS_DISABLE` |
| 177 | `SYS_GETPRIORITY` | `which` is `PRIO_PROCESS`/`PGRP`/`USER` | `sys_getpriority`; every task is nice 0, reported as Linux does (`20 - nice`). Unknown `which` `EINVAL` |
| 178 | `SYS_SETPRIORITY` | A valid `which` and nice value | `sys_setpriority`; clamps to `[-20, 19]`, accepts and does not schedule on the value |
| 179 | `SYS_SCHED_GETAFFINITY` | `pid` 0 or the caller; buffer of at least 8 bytes | `sys_sched_getaffinity`; writes the online-CPU mask and returns the 8 bytes written. Unknown pid `ESRCH`, short buffer `EINVAL`, bad pointer `EFAULT` |
| 180 | `SYS_SCHED_SETAFFINITY` | `pid` 0 or the caller; an 8-byte mask | `sys_sched_setaffinity`; accepts a mask that intersects the online CPUs (the mask is reported, not enforced). Empty/unknown mask `EINVAL` |
| 181 | `SYS_EXECVE` | Caller's own readable path/argv/envp; the new image must be a known initrd/BKFS ELF | `sys_execve`; copies the path and both NULL-terminated string vectors with `copy_from_user` into kernel buffers (16 args, 16 env entries, 128 bytes each; `E2BIG`/`EFAULT` otherwise), loads the ELF into a fresh address space and ASID, builds the Linux-compatible stack (argc/argv/envp/auxv), detaches a `vfork` parent, closes `FD_CLOEXEC` descriptors and delivers `SIGCHLD`-style exec state reset. On success it returns the new user `SP`, so the dispatcher resumes at the new entry point; failure is `-errno` and leaves the old image running |
| 274 | `SYS_GET_ROBUST_LIST` | Current task (`pid` 0 or the caller's own tid) | `sys_get_robust_list`; writes the caller's own `robust_list` head and the 24-byte entry size. A foreign pid is `ESRCH`, a missing pointer `EFAULT`; no other task's list is exposed |

POSIX ABI syscalls 89–181 and 274 return negative `-errno` on failure; legacy syscalls
(0–43) retain their historical `(uint64_t)-1` / `-2` conventions. VFS proxy
requests for READ/WRITE/SEEK/FSTAT are checked by `vfs_proxy_request_allowed`
before the message enters the broker channel; direct raw IPC API calls are
subject to the same gate. The `mmap`/`munmap`/`mprotect` arena is entirely
per-task and is not reachable by `brk`, device mappings, shared buffers, or IPC
ring windows. Signal delivery rewrites the EL0 exception frame in the kernel
stack: the user frame is copied in/out with the uaccess helpers, the handler
runs at EL0 with `SPSR_EL0t`, and `rt_sigreturn` cannot raise the privilege
level because the saved `SPSR` is discarded. A signal that arrives while a task
is blocked in a syscall produces `EINTR`; `SA_RESTART` restarts the syscall by
restoring the saved `x0–x5` and rewinding `ELR` to the SVC, but only for the
exact signal frame that armed the restart (`nanosleep`/`clock_nanosleep` are
never restarted). An
`SA_SIGINFO` action additionally receives a 128-byte `siginfo_t` and a compact
`ucontext_t` built from the interrupted frame; both are written above the signal
frame with the uaccess helpers, so an unreadable user stack still terminates the
task with `SIGSEGV` instead of leaking a kernel copy. `clock_nanosleep` is the
one POSIX call whose libc wrapper returns the error number itself rather than
`-1`/`errno`, so its kernel result is translated without touching `errno`.
`fcntl`/`ioctl` add no new capability surface: they only read or update the
caller's own descriptor flags and console metadata, and `F_DUPFD` re-mints a
descriptor token for the retained resource instead of sharing the source
token. `readv`/`writev` are pure scatter-gather wrappers over the existing
read/write descriptor paths: every segment is bounded by the user VA check and
copied with the uaccess helpers, and a vector can never transfer more than
`SSIZE_MAX` bytes. The `getcwd`/`access`/`openat` layer adds no new namespace:
`getcwd` always reports the flat root, `access` reuses the `stat` lookup with
real-uid permission bits, and `openat` reuses the same BKFS/initrd open rights
as `open` while accepting POSIX flag values and a creation mode. The
errno-returning `read`/`write`/`close` variants are the same descriptor paths as
the legacy calls (only the error encoding and buffer validation differ), and
`fstatat`/`dup3`/`pipe2` reuse the existing stat, dup and pipe machinery.

## Confirmed gap closed in this audit

Before the console change, `SYS_READ` on fd 0 and `SYS_WRITE` on fd 1/2 could
use the globally configured console channel based only on the current task's
flags. They did not require the task to hold the channel endpoint in its own
descriptor table. A user task without the console endpoint could therefore
read queued console input or send output through that shared route.

The syscall paths now require the current user task to hold the configured
console endpoint with `IPC_RIGHT_RECEIVE` for stdin or `IPC_RIGHT_SEND` for
stdout/stderr. Window-context tasks may route output to the window manager but
do not bypass stdin authorization; UART access remains restricted to the
kernel-assigned console-server role. Console-server and VFS-backend roles are
cleared on fork and exec. The QEMU smoke regression forks a child, closes its
inherited console descriptor, and checks that both operations fail; the
parent's descriptor remains intact. A host regression verifies service-role
clearing preserves window output context.

## Known limitations and audit follow-up

- `SYS_IPC_PAIR` deliberately creates a channel whose creator initially has
  both endpoints and all rights. Isolation begins when the creator retains,
  restricts, or delegates endpoints; channel creation is not a global resource
  access check.
- All user tasks currently use the same default UID/GID. VFS broker requests
  execute with the broker task's credentials; client-credential forwarding is
  not implemented.
- `vfs_backend`, `console_server`, and `to_window` are kernel-assigned task
  roles, not user-mutable credentials. Service roles are cleared on fork/exec;
  the window-output context intentionally remains inherited for UI-launched
  programs.
- The matrix is manually maintained. Any syscall addition or authorization
  change must update this table and add a negative test for denied access.

## Network policy boundary

`SYS_SOCKET` through `SYS_RECV` (numbers 13–19) authorize operations by
ownership of the corresponding socket/TCP descriptor and validate applicable
buffer pointers and lengths. There is currently **no per-task network
capability policy**. In particular, the kernel does not enforce a privileged
port boundary, per-task local-port ownership, destination allowlist, outbound
connection policy, inbound firewall policy, or per-task traffic quota. UDP
delivery is matched to an allocated local socket port; this is protocol
routing, not an authorization policy. No such restrictions are introduced by
this audit without an explicit network threat model and policy requirement.
