# BrainixKernel

An experimental AArch64 kernel written in C and ARM64 assembly, developed on
Apple Silicon and tested in QEMU.

[![Build](https://github.com/Bindo-Lenzini/BrainixKernel/actions/workflows/build.yml/badge.svg)](https://github.com/Bindo-Lenzini/BrainixKernel/actions/workflows/build.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](./LICENSE)

> [!WARNING]
> **BrainixKernel is an unfinished experimental kernel. It is not production
> ready and does not guarantee security, reliability, or data integrity.**
> Security mechanisms and tests are incomplete. Do not rely on this kernel to
> protect sensitive data, and do not expose it to untrusted users or networks.
> Use it for development and experimentation at your own risk.

The project is an ongoing effort to build a small, understandable kernel from
scratch and explore modern operating-system design. This page describes the
current state of development; implemented code does not necessarily mean a
feature is complete or fully validated.

## Release status

| Workstream | Status |
| --- | --- |
| Six-stage roadmap | **Target: through February 2027** — approximate planning window, not a release commitment |
| SMP | Complete. Secondary CPUs boot via PSCI, enter the scheduler, and execute tasks; validated with a multi-core QEMU AP-execution stress test |
| Capability security | Complete. Per-task CSpaces with derivation (attenuation), cascade revocation, generation-tagged slots, device-resource (MMIO/DMA) capabilities, descriptor/IPC binding revocation, and the service reincarnation supervisor are all implemented and validated. The EL0 driver framework (capability-routed MMIO map + IRQ delivery + `SYS_DEV_LOG`) is proven end to end: `uartd` (PL011), `netd` (virtio-net), `blkd` (virtio-blk), `inputd` (virtio-input keyboard+tablet) and `gpud` (virtio-gpu) all run as supervised EL0 drivers, and each independently proves start→work→crash→reincarnation→same-rights in the smoke gate; the runtime CSpace/revocation model is gated by `captest` in the smoke test |
| Zero-copy IPC | Complete (core): capability-gated shared buffers (`CAP_TYPE_SBUF`, syscalls 55–59) and zero-copy SPSC IPC ring channels (`CAP_TYPE_IPC_RING`, syscalls 82–88) with pinned shared pages, doorbell/wait wakeups, read-only consumer data mappings, peer-close EOF, and revoke/teardown unmapping; host-tested and libFuzzed. Cross-service capability delegation of ring endpoints is a documented next step |
| Roadmap 2.0 | Complete (core): item 1 (Zero-copy IPC) complete (core); item 3 (POSIX/musl) complete (syscalls 89–181, shared Linux/musl AArch64 ABI header, errno wrappers, VFS proxy `lseek`/`fstat`, `mmap`/`munmap`/`mprotect` (anonymous and file-backed `MAP_PRIVATE`), frame-based signals with `SA_SIGINFO`, `nanosleep`/`clock_nanosleep` with `rem`, descriptor `fcntl`/`FD_CLOEXEC`, console `ioctl`, `readv`/`writev`, flat-root `getcwd`/`access`/`openat`, a Linux-compatible initial stack with an ELF auxv, errno-returning `read`/`write`/`close`/`exit_group`/`fstatat`/`set_tid_address`/`dup3`/`pipe2`, the `dup`/`faccessat`/`tkill`/`futex`/`sched_*` surface musl references, the flat root as a directory descriptor with `getdents64`/`unlinkat`, `poll`/`ppoll`, `wait4`/`waitid` child-exit reporting, `clone(SIGCHLD)` as a POSIX-shaped `fork`, the identity/process-group/rlimit/`umask` calls a libc queries early, `ftruncate`/`truncate`/`fsync`/`fdatasync`/`sync` (exact BKFS resize with zero-filled growth, and the same surface through the VFS broker) plus flat-root `renameat`/`renameat2`, `fchmod`/`fchmodat`/`fchown`/`fchownat`/`utimensat` metadata calls, `statfs`/`fstatfs` capacity reporting, the `mkdirat`/`linkat`/`symlinkat`/`readlinkat`/`chdir`/`fchdir` calls that make the flat root's limits explicit (a stock musl `realpath()` now resolves absolute paths), file-backed `MAP_PRIVATE` `mmap` of BKFS/initrd files, and the small `getrusage`/`times`/`getgroups`/`sigaltstack`/`getpriority`/`setpriority`/`sched_getaffinity`/`sched_setaffinity` surface (rusage is zero, priorities are accepted but not scheduled on, affinity reports the online CPUs), per-task `TPIDR_EL0` context, real threads (`clone(CLONE_VM|CLONE_THREAD)`) with refcounted address spaces, fd tables, fs state and CSpaces, `futex` wait/wake/bitset/requeue with timeouts, priority-inheritance futexes (`LOCK_PI`/`UNLOCK_PI`/`TRYLOCK_PI` with the Linux owner-tid lock word), thread-group exit and `CLONE_CHILD_CLEARTID` joins, robust mutexes (owner-death list walk, `FUTEX_OWNER_DIED`, `get_robust_list`), `execve` (fresh address space/ASID, `argv`/`envp` stack, `FD_CLOEXEC`), `vfork`/`posix_spawn` (`CLONE_VM|CLONE_VFORK` with parent suspension and a retried-`clone` handoff), real process groups and sessions (`pgid`/`sid` inheritance, `setpgid`/`setsid`/`kill(-pgid)`/`kill(0)`/`kill(-1)`, group-filtered `wait4`/`waitid`), blocking pipe reads, 16-bit ASIDs detected at boot with fail-closed exhaustion (no tag is ever reissued while live), and a stock musl 1.2.5 static binary that lists the root, unlinks a file, polls a pipe, forks and reaps children, checks its identity, process group and limits, resizes and syncs a file, renames a file it chmods, runs joinable, detached, robust and `PTHREAD_PRIO_INHERIT` pthreads, and exercises `execve`/`posix_spawn`/`vfork` in QEMU; host + QEMU tests). Items 2/4/5/6 are complete (core): DTB-driven platform discovery with a hardware bring-up guide (`docs/PORTING.md`, validated on QEMU because no board was available), SMMUv3 stage-2 DMA isolation plus PAN-hardened uaccess and PAC with per-task keys and MTE detection (`docs/HARDENING.md`), the BKOS user environment and SDK (`include/bkos.h`, `docs/USERLAND.md`), and a frozen, CI-checked ABI (`include/brainix_abi.h`, `scripts/check-abi.sh`, `docs/ABI.md`) |

The update previously planned for December 4–5, 2026 has been moved to January
2027, and completing the six-stage roadmap may take until approximately
February 2027. These are planning estimates, not promised release dates. Work
will proceed in order, and a stage will be called complete only after its
validation gates pass.

## Project identity

**BrainixKernel is only a kernel.** It is not an operating system or a
distribution. The repository may contain experimental user-space programs and
bring-up tools used to develop and test the kernel; these do not make
BrainixKernel an OS distribution.

**LambdaNexus OS is a separate operating-system distribution based on
the BrainixKernel kernel.** LambdaNexus-specific desktop, system services,
applications, and distribution infrastructure belong to that separate
distribution. Any user-space or UI code currently in this repository is
experimental bring-up or test material, not the definition of BrainixKernel as
an OS. Work on the LambdaNexus distribution is outside the current
kernel-security focus.

## Contents

- [Release status](#release-status)
- [Project overview](#project-overview)
- [Current features](#current-features)
- [Update log](#update-log)
- [Build and run](#build-and-run)
- [Testing and CI](#testing-and-ci)
- [Security status and limitations](#security-status-and-limitations)
- [Syscall authorization matrix](./SYSCALL-AUTHORIZATION.md)
- [Roadmap](#roadmap)
- [Project layout](#project-layout)
- [License](#license)

## Project overview

BrainixKernel targets the AArch64 architecture and QEMU's `virt` machine. It
uses a freestanding toolchain and a custom linker script. The repository
contains the kernel, a small userland, build helpers, and code for virtual
devices, storage, networking, and a graphical desktop.

| Area | Current scope |
| --- | --- |
| Architecture | AArch64 / ARM64, `aarch64-elf`, QEMU `virt`, Cortex-A72, GICv2, PSCI |
| Kernel | C and ARM64 assembly, exception handling, memory management, system calls |
| Processes | User tasks, round-robin scheduling, `fork`, `exec`, and `wait`; signal support is incomplete |
| Devices and graphics | Virtio devices, framebuffer, keyboard, tablet, and window manager |
| Storage | Initrd, block-device support, and the custom BKFS filesystem |
| Networking | Experimental virtio networking and ARP, DHCP, IP, ICMP, UDP, TCP, and socket code |
| Userland | Freestanding runtime, shell, and utility programs |

Subsystems are evolving. The presence of code does not imply full standards
compliance, complete functionality, or comprehensive testing.

## Current features

- Per-task user address spaces and copy-on-write (`COW`) fork.
- ELF loading with segment bounds, permission, and entry-point validation.
- User-memory copy helpers with user-address range and overflow checks.
- Bounded message channels with paired file-descriptor endpoints, nonblocking
  calls, and blocking send/receive variants; endpoints are inherited on `fork`
  and messages are copied through validated user-memory helpers. Processes can
  explicitly delegate an IPC endpoint with a message, creating a recipient fd.
  An endpoint can also map its zeroed shared page at a caller-selected
  page-aligned address; shared writable mappings remain shared across COW `fork`.
- Zero-copy shared-memory IPC: capability-gated shared buffers (`sbuf`) and
  single-producer/single-consumer IPC ring channels (`ipc_ring`, syscalls
  82–88) bind pinned shared pages to endpoint capabilities, so the kernel never
  copies payload bytes on the data path. Producer and consumer map the ring into
  their own address spaces and exchange payloads directly through shared memory;
  `SYS_IPC_RING_NOTIFY` rings the doorbell and wakes a blocked peer, consumer
  data pages are mapped read-only, and closing/revoking an endpoint publishes
  EOF and unmaps its window, freeing the pages only when both ends are gone.
- POSIX/musl layer (Roadmap 2.0 item 3, complete): syscalls 89–181
  (`getpid`, `getppid`, `lseek`, `stat`, `fstat`, `uname`, `clock_gettime`,
  `clock_getres`, `getrandom`, `nanosleep`, `mmap`, `munmap`, `mprotect`,
  `rt_sigaction`, `rt_sigprocmask`, `kill`, `rt_sigreturn`, `clock_nanosleep`,
  `fcntl`, `ioctl`, `readv`, `writev`, `getcwd`, `access`, `openat`,
  `getdents64`, `unlinkat`, `poll`, `ppoll`, `wait4`, `waitid`,
  `clone`, `getuid`/`geteuid`/`getgid`/`getegid`/`gettid`,
  `getpgid`/`setpgid`/`setsid`/`getsid`, `getrlimit`/`setrlimit`/
  `prlimit64`, `umask`, `ftruncate`/`truncate`/`fsync`/`fdatasync`/`sync`,
  `renameat`/`renameat2`/`fchmod`/`fchmodat`/`fchown`/`fchownat`/`utimensat`,
  `statfs`/`fstatfs`, `mkdirat`/`linkat`/`symlinkat`/`readlinkat`,
  `chdir`/`fchdir`, `getrusage`/`times`/`getgroups`/`sigaltstack`,
  `getpriority`/`setpriority` and `sched_getaffinity`/`sched_setaffinity`,
  `execve` (181), and the
  errno-returning `read`/`write`/`close`/`exit_group`/`fstatat`/
  `set_tid_address`/`dup3`/`pipe2` group a stock libc needs)
  return negative POSIX errnos and have `errno`-translating wrappers in
  `user/posix.c` (`clock_nanosleep` returns the error number itself, as POSIX
  specifies). `include/posix_abi.h` defines Linux/musl AArch64-compatible
  errno values, a 128-byte `struct stat` layout, `utsname`, `timespec`, clocks,
  file modes, `PROT_*`/`MAP_*`, signals/`sigset_t`/`sigaction`/`siginfo_t`, and
  pure conversion/validation helpers.
  `nanosleep` and `clock_nanosleep` block on a per-task monotonic deadline
  woken by the timer IRQ (relative or `TIMER_ABSTIME`, with the unslept time
  reported through `rem` when a signal interrupts a relative sleep);
  VFS proxy descriptors support `lseek` and `fstat` through validated broker
  RPCs. `fcntl` implements `F_GETFD`/`F_SETFD` (`FD_CLOEXEC`, honoured by
  `exec`), `F_GETFL`/`F_SETFL` (`O_APPEND` and `O_NONBLOCK` status bits) and
  `F_DUPFD`/`F_DUPFD_CLOEXEC`; `ioctl` answers the console's `TCGETS`/`TCSETS`,
  `TIOCGWINSZ`/`TIOCSWINSZ`, `FIONBIO`, `FIONREAD`, and `TCFLSH` requests.
  `readv`/`writev` walk up to `IOV_MAX` (1024) segments through the same
  per-descriptor paths as `read`/`write` (a short segment ends the transfer, and
  a signal after partial progress returns the bytes already moved); VFS proxy
  descriptors walk the vector in userland so each segment stays a broker RPC.
  The namespace is flat (only the root directory exists), so `getcwd` reports
  `/`, `access` checks the real-uid permission bits of the resolved file, and
  `openat` accepts the POSIX `O_*` encoding, honours the creation mode and
  `O_EXCL`/`O_CLOEXEC`/`O_APPEND`/`O_NONBLOCK`, ignores `dirfd` for absolute
  paths, and returns a kernel descriptor (`AT_FDCWD` is the only relative
  base). `mmap` implements private anonymous mappings from a per-task arena with
  demand-zero pages, `munmap` frees them, and `mprotect` supports
  `PROT_NONE`/read-only/writable transitions (writable+executable is rejected by
  the kernel W^X invariant; fork COW and read-only pages are unshared before a
  writable `mprotect`). Signals are delivered by rewriting the EL0 exception
  frame to enter the user handler with the interrupted context saved on the user
  stack; the handler returns through a user-space `sigreturn` trampoline, and
  `kill` posts signals (with a same-uid/`CAP_KILL` check) including `SIGCHLD` on
  child exit. A signal that interrupts a blocking syscall returns `EINTR`, or
  re-issues the syscall after the handler when `SA_RESTART` is set (`nanosleep`
  is never restarted). Legacy syscalls keep their historical `-1`/`-2`
  sentinels (`EAGAIN` is now the POSIX value 11; the legacy channel sentinel is
  `IPC_EAGAIN`/`BK_EAGAIN`). A blocking `read` on an empty pipe sleeps until a
  writer appends data or closes its end; `O_NONBLOCK` keeps the immediate
  `EAGAIN`. Real process groups and sessions, `execve`, `vfork`/`posix_spawn`,
  priority-inheritance futexes and robust mutexes complete the layer, and a
  stock musl 1.2.5 binary exercises all of them in QEMU.
- Hardware memory protection (Roadmap 2.0 item 4, complete core): the EL0
  virtio drivers run behind SMMUv3 stage-2 translation (linear stream table,
  per-driver streams switched out of `BYPASS` on first bind, owner-aware DMA
  windows, an event-queue fault path that kills and reincarnates the service);
  the kernel enables PAN and routes every user access through
  `copy_from_user`/`copy_to_user`, builds with `-mbranch-protection=pac-ret`
  and swaps a per-task EL0 APIA key on exception entry/exit, and detects/reports
  MTE through `AT_HWCAP2` without enabling tag checking. See
  [`docs/HARDENING.md`](docs/HARDENING.md).
- Platform discovery and porting (Roadmap 2.0 item 2, complete core): RAM banks,
  CPU ids, the PSCI conduit, PCIe ECAM and the SMMUv3 are read from the device
  tree, and the boot log prints the board `model`/`compatible`.
  [`docs/PORTING.md`](docs/PORTING.md) is the bring-up guide and lists the
  fixed RAM/UART/GICv2 assumptions that a real board must change.
- BKOS user environment and SDK (Roadmap 2.0 item 5, complete core):
  [`include/bkos.h`](include/bkos.h) is one umbrella header over the frozen ABI,
  the POSIX structures, the IPC ring and the service/display protocols;
  `user/hello.c` is a buildable example, and
  [`docs/USERLAND.md`](docs/USERLAND.md) documents the shell, utilities,
  services, build flags and limits.
- Frozen, CI-checked ABI (Roadmap 2.0 item 6, complete core):
  [`include/brainix_abi.h`](include/brainix_abi.h) is the authoritative syscall
  and capability table at ABI v2.2.0, `scripts/check-abi.sh` verifies it against
  the implementation headers and the pinned `scripts/abi-frozen.txt`, and
  [`docs/ABI.md`](docs/ABI.md) records the versioning policy and release
  process.
- Graphical desktop (BKOS): a window manager with shadows/rounded corners and
  damage-tracked redraws, a top bar with a live clock plus CPU/RAM and Crypto
  Vault badges, a two-column desktop grid and a six-slot dock. The **System
  Monitor** reads real CPU/RAM/process/zero-copy telemetry (tabs: CPU & Memory,
  Task Scheduler, Zero-Copy Shared Buffers) and the **Crypto Vault &
  Capabilities** window shows vault slots, per-slot generation/owner, a
  service's CSpace table with rights chips, operation counters and the
  hardening flags. Telemetry is capability-gated (`SYS_SYSINFO` 184,
  `SYS_PROCINFO` 185, `SYS_CAPINFO` 186; a task can inspect only its own
  CSpace) and no key material is exposed. The Fedora-style image in the docs is
  a **reference mockup, not a screenshot of the current system** — see
  [`docs/DESKTOP.md`](docs/DESKTOP.md) for the implemented/deferred split.
- User tasks default to UID/GID `1000` and empty effective/permitted capability
  masks; forked tasks inherit credentials.
- Kernel-backed initrd and BKFS file capabilities carry explicit read/write
  rights and support `fd_restrict`; ordinary userland `open` currently returns
  an IPC-backed VFS proxy with independently attenuable read/write rights.
- A small userland including a shell, basic utilities, network examples, and a
  user-space console-routing service and experimental VFS open broker connected
  to clients over IPC.
- Experimental virtual-device, storage, network, and graphical desktop support.
- PSCI bring-up of secondary QEMU CPUs into private boot stacks, with local
  exception vectors, GIC, and timer setup; APs enter the scheduler and execute
  tasks (validated by `smpstress` under `-smp 4`).
- IRQ-safe locks have been added across shared scheduler, memory, IPC,
  filesystem, networking, and device paths. Host tests cover selected races,
  including scheduler ownership and ASID allocation; the multi-core `smpstress`
  confirms AP task execution and TLB invalidation is broadcast inner-shareable
  (`tlbi *1is`) on every runtime path.

The console service routes terminal input to the shell and shell output to the
UART through IPC. The kernel still owns the UART receive buffer and drains the
PL011 in its IRQ path (so the console is never dependent on a user driver), but
the `uartd` pilot is now a user-space PL011 driver: it maps the UART MMIO window
through a bounded `CAP_TYPE_MMIO` capability, registers for the UART IRQ, and is
fault-isolated and reincarnated by the supervisor with the same bounded
authority (see the 2026-12-15 changelog entry).
Console IPC descriptors follow least authority: the input service can only
send, the output service can only receive, and the shell can send and receive.
None of these descriptors can map the shared page or delegate endpoints.

### IPC API

The user runtime exposes `ipc_pair(int fds[2])` and
`ipc_pair_rights(int fds[2], first_rights, second_rights)`. The original
`ipc_pair` grants all rights to both endpoints; `ipc_pair_rights` creates
endpoints with explicit, non-empty subsets of the supported rights and rejects
unknown bits. Services can use it to create least-authority client/server
channels from the start. The runtime also exposes `ipc_send(fd, message, len)`,
`ipc_recv(fd, message, capacity)`, their blocking variants
`ipc_send_wait`/`ipc_recv_wait`, and `ipc_map(fd, address)`. Each pair creates
two bidirectional endpoint descriptors. Message queues hold up to 8 messages
per receiving endpoint, with a 256-byte maximum per message. The regular send
and receive calls are nonblocking: `IPC_EAGAIN` (`-2`) means the queue is full
or empty; blocking variants sleep and retry when queue state changes. Receive
returns `0` for EOF after the peer closes, and invalid arguments return `-1`.
`ipc_send_endpoint(fd, message, len, transfer_fd, rights)` explicitly queues a
reference to an IPC endpoint along with the message; the sender keeps its fd.
The transferred endpoint must belong to a different channel than the transport,
and queued delegation cycles are rejected. IPC endpoints carry independent
`IPC_RIGHT_SEND`, `IPC_RIGHT_RECEIVE`, `IPC_RIGHT_MAP`, and
`IPC_RIGHT_DELEGATE` rights. New pairs begin with all rights. Sending an
endpoint requires delegation authority on both the transport and transferred
endpoint, and the requested rights must be a non-empty subset of the
transferred endpoint's rights; delegation cannot increase authority.
`ipc_recv_endpoint(fd, message, capacity, &received_fd, &received_rights)`
installs the delegated endpoint as a new fd and reports its rights, or writes
`-1` and zero when the message carries no endpoint. Send, receive, and map
operations are rejected when the corresponding right is absent. Fork and
`dup2` preserve, but do not expand, endpoint rights.
Ordinary receive refuses an endpoint-bearing message without consuming it.
Queued endpoint references are released if their message is discarded with its
channel.
`ipc_send_vfs`/`ipc_recv_vfs` provide a distinct transfer type for VFS proxy
descriptors. The sender selects a subset of read, write, and delegation rights;
the receiver obtains a proxy fd, not a generic IPC endpoint or kernel-backed
file descriptor. The VFS broker registers proxy channels, so ordinary IPC
endpoints cannot be relabeled as file proxies. Queued VFS transfers retain
their channel reference, reject transfer cycles, and remain isolated from
generic endpoint/file receive APIs.
`ipc_map` maps the channel's zero-initialized 4 KiB shared page at a free,
page-aligned user address. The mapping remains writable and shared after
`fork`; closing endpoints does not unmap existing mappings.

Kernel-backed initrd and BKFS descriptors carry `FD_RIGHT_READ` and/or
`FD_RIGHT_WRITE`, plus `FD_RIGHT_DELEGATE`, constrained by the requested open
mode and file permissions. `fd_restrict(fd, rights)` can remove rights from
these file capabilities, including reducing them to no access; it rejects
unknown rights and attempts to add authority. `dup2` and `fork` preserve the
reduced rights. `ipc_send_file`/`ipc_recv_file` transfer these descriptors with
a selected subset of rights and the current file offset.
Initrd capabilities remain read-only. BKFS inodes are pinned while referenced
by an open descriptor or queued IPC capability; `fork` and `dup2` retain their
own references, and the final close releases them. Deleting a pinned inode or
formatting BKFS while any inode is pinned returns `EBUSY`, preventing a
transferred capability from aliasing a reused inode. BKFS reads and writes
continue to enforce the receiver's current file permissions.

### Capability invariants and failure behavior

The security review uses these invariants as the baseline for capability
changes:

- **Authorized creation:** user tasks cannot relabel a generic IPC endpoint as
  a VFS proxy. The VFS broker can register only its assigned endpoint, and the
  kernel records the maximum rights for the peer.
- **Monotonic authority:** restriction, duplication, inheritance, and transfer
  may preserve or reduce rights, never add rights beyond the source descriptor
  and registered maximum.
- **Type isolation:** endpoint, kernel-backed file, and VFS proxy transfers
  remain distinct; a receive API for one type cannot consume another type.
- **Lifetime safety:** queued capabilities retain their backing endpoint or
  inode until consumed or discarded; final close releases the reference.
- **Fail closed on service loss:** a client endpoint does not imply the
  service is still alive. After its peer closes, operations fail or report
  EOF; they must not fall back to a broader kernel-backed open path. There is
  no general capability-revocation mechanism yet.

Host IPC tests cover registration, attenuation, type isolation, queued
reference lifetime, and a closed VFS service endpoint. Guest tests cover
unprivileged registration denial and rights surviving VFS proxy transfer,
`dup2`, `fork`, and `exec`. These are targeted invariants, not a complete
capability-system proof.

The experimental `vfsd.elf` service accepts ordinary userland
`open(path, flags)` calls from the shell and its descendants and returns an
IPC-backed file descriptor. Userland `read`/`write` calls on that descriptor
are sent back to the service, which uses a private kernel-backed descriptor
for the actual I/O. Its kernel-backed
`open_backend` operation is restricted to the VFS service task and revoked
when that task successfully executes another image. This exercises user-space
path brokerage and request routing for initrd and BKFS files. The filesystem
and block-device backends remain kernel-backed. VFS proxies support ordinary
`read`, `write`, `lseek`, `fstat`, `close`, `dup2`, `fork`, and `exec`, but
cannot be transferred
using `ipc_send_file`; that operation is only defined for kernel-backed file
capabilities. `fd_restrict` can remove proxy read/write rights, and the kernel
checks those rights on VFS RPC requests, including requests sent directly
through the IPC API. Duplication, `fork`, and `exec` preserve attenuation.
Each proxy I/O request carries at most 240 data bytes, so reads and writes may
complete partially. `vfsd` currently supports up to six simultaneously open
files. The service runs with the default unprivileged user credentials.

## UPDATE LOG

### 2026-12-20 — blk doorbell groundwork, drvcrash sleep-wait, CI green

- `SYS_BLK_WAIT` (188, ABI v2.3.0) and the block-layer doorbell
  (`sched_wake_blocked` after `req_idx`) are implemented: only the registered
  blkd task may block on the ring, with a wake-generation retry and a timeout.
- **Not enabled**: the kernel block layer still waits for `resp_idx` with a
  bounded 20M-iteration `dsb` spin. On this host that spin finishes before the
  60 Hz tick that would schedule a blocked blkd, so the first BKFS read timed
  out ("incompatible or migration failed"). blkd therefore still polls with
  `yield()`; the wait path is documented as experimental until the block layer
  sleeps/blocks instead of spinning.
- `drvcrash` now polls with `nanosleep(10 ms)` up to 400 ticks instead of
  10,000,000 `yield()`s; the reincarnation gate is still bounded and green.
- Guest idle remains ~57–62% and host TCG ~215% at `-smp 4`: the remaining
  cost is the polling drivers (blkd) and the 60 Hz GUI, not the removed demo
  tasks. The proper next step is the blocking block-layer wait above.

### 2026-12-20 — CI fix: fresh-disk BKFS mount, driver restart timing, crash-test bound

- `make smoke` on a **fresh 16 MB disk** (as CI does) mounted BKFS with the
  idle-sleeping `blkd`: each sector I/O waited for the next 60 Hz tick, so
  formatting exceeded the 120 s smoke timeout. `blkd` is back to `yield()`;
  `netd`/`inputd`/`gpud` keep the timer sleep, `vfsd`/`uartd` too. Guest idle
  is ~57% and host TCG ~215% at `-smp 4` (better than 100%/296%, worse than
  the 27%/147% that relied on sleeping `blkd`).
- The `drvcrash` gate polled 1,000,000 `yield()`s; with sleeping drivers the
  four restarts did not all complete inside that bound. The bound is now
  10,000,000 (still finite; it fails on a real hang).
- A doorbell/wait primitive for the driver rings is the proper fix for the
  remaining idle CPU; until then `blkd` polls so block I/O stays fast.

### 2026-12-20 — graphics degradation: idle CPU, single scanout owner, damage tracking, honest CPU metric

- **Idle CPU**: removed the leftover demo task `A` (`for(;;) yield_kernel()`),
  made `netboot`/`blkboot` exit after bring-up, and replaced the idle
  `yield()` loops in `uartd`, `vfsd`, `gpud`, `netd`, `blkd` and `inputd` with
  timer sleeps. The Task Scheduler now shows all four CPUs idle; the top-bar
  sample dropped from 100% to ~30% (guest) and host TCG CPU from ~296% to
  ~147% at `-smp 4`.
- **One framebuffer owner**: the kernel's GPU flush is disabled while an
  external presenter owns the scanout, and restored when it exits. The EL0
  compositor's full-frame busy loop is gone; its damage/triple-buffer path is
  implemented over the new `SYS_FB_INFO` (ABI v2.2.0) but parked by default
  until the coherent read-back is validated (the kernel is the single
  presenter today; see `docs/AUDIT-2026-12-19.md`).
- **Damage + cache**: the kernel records the damage union for the external
  presenter and still cleans only the dirty rows before a flush; the
  compositor copies only the damaged rect.
- **CPU metric**: the top bar and System Monitor now use per-CPU busy/idle
  tick counters from the 60 Hz timer instead of an instantaneous sample, so
  the reported percentage is a true average.
- **Validation**: `make host-test` 1390 PASS / 0 FAIL; three QEMU smokes
  `SMOKE_OK` with `BRAINIX_GUEST_SECURITY_OK` and zero kernel faults; three
  screendumps differ only in the clock; KVM is blocked by the GICv2-only
  kernel (documented).

### 2026-12-19 — BKOS desktop: telemetry ABI, multi-window shell, System Monitor and Crypto Vault windows

- **Telemetry ABI (v2.1.0)**: `include/sysinfo_abi.h` defines
  `brainix_sysinfo_t`, `brainix_proc_t` and `brainix_capinfo_t`; new syscalls
  `SYS_SYSINFO` (184), `SYS_PROCINFO` (185) and `SYS_CAPINFO` (186) return
  `-errno` on failure. The summary covers CPU count, uptime, RAM, process and
  thread counts, SBUF/IPC-ring occupancy, Crypto Vault slots and operation
  counters, CSpace occupancy, a 500 ms CPU-busy sample and the PAC/PAN/MTE/SMMU
  flags. `SYS_CAPINFO` is limited to the caller's own CSpace, and the vault is
  reported without key material.
- **Kernel telemetry**: `src/sysinfo.c` snapshots the scheduler under
  `sched_lock` (new `sched_snapshot`), counts user pages with a bounded,
  fault-safe page-table walk (`mmu_user_mapped_pages`), reads the physical
  allocator, adds `sbuf_stats`/`ipc_ring_stats` and `crypto_vault_stats`/
  `crypto_vault_slots`, and samples per-CPU busy state once per 500 ms. The
  desktop window reads a service's CSpace under the scheduler lock (lock order
  scheduler -> CSpace; no CSpace path takes the scheduler lock).
- **Desktop shell**: the top bar is rebuilt with the BKOS brand, an Activities
  button, a live `HH:MM — Wed, Dec 16, 2026` clock, a CPU/RAM pill, a Crypto
  Vault badge and network/sound/user glyphs; the desktop grid now carries the
  reference shortcuts (Root Filesystem, Crypto Vault, Network Shares, Initrd
  Mount, Trash) plus the working tools, with two-line labels; the dock grew to
  six slots (System Monitor, Crypto Vault). The clock and telemetry windows
  refresh once a second even without input.
- **System Monitor** (`src/sysmon.c`): CPU & Memory (96-sample sparkline, RAM
  donut, process table with pid/size/threads/state), Task Scheduler (per-CPU
  current task and state, feature flags) and Zero-Copy Shared Buffers (SBUF and
  ring counts/bytes).
- **Crypto Vault & Capabilities** (`src/vault_ui.c`): key slots (type,
  generation, owner pid), a service's CSpace table (slot/table/generation/
  target + rights chips, switchable between compositord/gpud/netd/blkd/inputd/
  vfsd/console/sh/gui), operation counters and the encryption policy summary.
- **Honesty**: the Fedora-style image in the task description is recorded as a
  **concept/reference**, not the current state. `docs/DESKTOP.md` lists what is
  real (top bar values, process table, CSpace table, vault counters, window
  management, damage tracking, HiDPI) and what is deferred (mounts, network
  shares, trash semantics, PTY terminal, audit log, GPU acceleration, SVG icon
  assets). The UI does not display `BRAINIX_GUEST_SECURITY_OK` or a fabricated
  entropy-bits figure; it shows the real hardening flags and entropy source.
- **Validation**: `make host-test` green; `scripts/check-abi.sh` v2.1.0
  consistent (187 syscalls); three QEMU smokes with `SMOKE_OK`,
  `BRAINIX_GUEST_SECURITY_OK` and zero kernel faults; screenshots captured via
  the QEMU monitor for the desktop, both telemetry windows and all three
  System Monitor tabs.

### 2026-12-19 — SMMUv3, PAN, PAC/MTE, hardware porting, BKOS SDK and the frozen ABI complete Roadmap 2.0 items 2/4/5/6

- **SMMUv3 stage-2 DMA isolation (item 4)**: `src/smmu.c` installs a linear
  stream table with every STE in BYPASS, a command queue and an event queue.
  The first time a supervised EL0 driver is granted its MMIO capability (first
  start and every reincarnation) `smmu_bind_task_caps` resolves the BAR to its
  PCI requester ID and switches that stream to a private stage-2 table; only
  real PCI drivers bind (`svc_authority_t.smmu_bind`), so `compositord` and
  `captest` never own a stream. DMA windows are owner-aware (`task_id` dedupe,
  idempotent re-install, last-owner release), and the event queue is polled
  from CPU0's timer path (only outside a syscall, every fourth tick) so a
  stage-2 fault kills the offending service once and the supervisor
  reincarnates it with the same bounded authority. The virtio drivers
  negotiate `VIRTIO_F_ACCESS_PLATFORM`; `gpud` maps its cursor backing page
  through the SMMU. A test-only `smmufault` syscall arms an out-of-window
  present and the smoke test requires `BRAINIX_SMMU_FAULT_OK`.
- **PAN (item 4)**: `-cpu max` exposed the ARMv8.1 privileged-access-never
  class. The iovec validator now reads user memory through `copy_from_user`
  (`iovec_validate_user`), and the PI-futex compare-and-swap runs with PAN
  temporarily cleared (`user_cas_u32`) while `SCTLR_EL1.SPAN=0` re-arms PAN on
  any exception entry. `-cpu max` and `-cpu cortex-a72` are both green.
- **PAC (item 4)**: the kernel and userland build with
  `-mbranch-protection=pac-ret`. `src/pauth.S` derives a per-boot APIA key,
  enables `SCTLR_EL1.EnIA` and installs the same key on every CPU; userland
  uses a per-task key (`task_t.pac_lo/pac_hi` at offsets 0/8) that
  `SAVE_FULL_FRAME`/`RESTORE_FULL_FRAME` swap on exception entry/exit, so the
  two privilege levels never share a key. `AT_HWCAP`/`AT_HWCAP2` report
  `HWCAP_PACA|HWCAP_PACG`/`HWCAP2_MTE`, and the boot line prints
  `CPU hardening: PAC=... MTE=...`. Detection accepts either
  `ID_AA64ISAR1.APA` or `.API` (QEMU's TCG IMPDEF algorithm reports the latter).
  The smoke test runs `-cpu max,pauth=on` and requires `PAC=on`.
- **MTE (item 4)**: `ID_AA64PFR1_EL1.MTE` is detected, printed and advertised
  through `AT_HWCAP2`; tag checking is deliberately not enabled and is
  documented as deferred in `docs/HARDENING.md`.
- **Hardware porting (item 2)**: the device-tree parser now returns the root
  `model` and `compatible`, which the boot log prints before any other board
  state. `docs/PORTING.md` documents the boot contract, required DTB nodes, the
  fixed RAM base/UART/GICv2/PCIe assumptions, optional CPU features and a
  bring-up checklist. Validated on QEMU `virt`; no physical board was available.
- **BKOS SDK and user environment (item 5)**: `include/bkos.h` is a single
  umbrella header over the frozen ABI, POSIX structures, the IPC ring layout
  and the service/display protocols; `user/hello.c` is a buildable SDK example
  (`hello from BKOS (ABI v2.0, syscalls 0..274)`), and `docs/USERLAND.md`
  documents the shell, core utilities, services, build flags, syscall
  conventions and current limits.
- **Frozen ABI (item 6)**: `include/brainix_abi.h` is the authoritative
  syscall/capability table at ABI v2.0.0, `scripts/abi-frozen.txt` pins it, and
  `scripts/check-abi.sh` verifies that `src/syscall.h` and `user/user.h` agree
  with the table (and that `BRAINIX_ABI_SYS_MAX` is correct). The check is
  wired into `.github/workflows/build.yml`; `docs/ABI.md` records the
  versioning policy, syscall ranges, return conventions and the release/tag
  process.
- **Validation**: `make host-test` green; `scripts/smoke.py` defaults to
  `-cpu max,pauth=on` and now takes `--cpu`, so the same gate runs on the
  `cortex-a72` no-PAN/no-PAC NOP path (`PAC=off`, `BRAINIX_SMMU_FAULT_OK`).
  Three consecutive runs on `max,pauth=on` report `SMOKE_OK`,
  `BRAINIX_GUEST_SECURITY_OK`, `BRAINIX_SMMU_FAULT_OK`, `PAC=on` and zero
  kernel faults; `hello` prints `hello from BKOS (ABI v2.0, syscalls 0..274)`
  in the guest shell.

### 2026-12-18 — execve, vfork/posix_spawn, PI futexes and process groups complete item 3 (Roadmap 2.0 item 3)

- **`execve` (181)**: `sys_execve` copies the path and the `argv`/`envp`
  vectors with `copy_from_user` into bounded kernel buffers, loads the ELF into
  a fresh address space and ASID, builds the Linux-compatible stack
  (`argc`/`argv`/`NULL`/`envp`/`NULL`/auxv), closes `FD_CLOEXEC` descriptors
  and returns the new user `SP`. The dispatcher compares it with the old `sp`
  to tell success from `-errno`. A `vfork` child detaches from the parent's mm
  on success; `exec` is still refused while the group has more than one
  thread.
- **`vfork`/`posix_spawn`**: `clone(CLONE_VM|CLONE_VFORK)` creates a separate
  process sharing the caller's mm. The parent's retried `clone` SVC blocks
  until the child execs or exits, then reports the child id. The parent's
  `vfork_child_id` is kept until that report is consumed — clearing it early
  made every retry create another child, leak an ASID and eventually wrap the
  old 8-bit pool (the source of the rare permission-fault flake; see
  `docs/threads-futex-audit.md`).
- **Priority-inheritance futexes**: `LOCK_PI`/`UNLOCK_PI`/`TRYLOCK_PI`
  implement the Linux owner-tid lock word (`FUTEX_TID_MASK`, `WAITERS`,
  `OWNER_DIED`) without a priority boost. A contended locker publishes
  `WAITERS` and blocks through the retried-syscall path; unlock CASes the word
  to `word & WAITERS` and wakes one waiter. The kernel-side CAS breaks COW
  first (`mmu_cow_fault` + `mmu_user_page_writable`) and rejects read-only
  mappings. `WAIT_REQUEUE_PI`/`CMP_REQUEUE_PI` remain `ENOSYS`.
- **Process groups and sessions**: every task carries `pgid`/`sid`, inherited
  by fork and threads. `setpgid` moves a process inside its session (a session
  leader is `EPERM`, a child that already exec'd `EACCES`), `setsid` starts a
  new session (`EPERM` for a group leader), and `kill` accepts `0` (own
  group), `-1` (all permitted processes) and `-pgid`. `wait4(0)`/`wait4(-pgid)`
  and `waitid(P_PGID)` filter by group.
- **Blocking pipe reads**: an empty pipe reports `EAGAIN` internally, and the
  dispatcher now blocks and retries the SVC until a writer appends data or
  closes its end, which is what a stock libc expects from a blocking `read()`.
  `O_NONBLOCK` keeps the immediate `EAGAIN`.
- **ASIDs**: `mmu_init` detects 16-bit ASIDs (`ID_AA64MMFR0_EL1.ASIDBits`) and
  sets `TCR_EL1.AS=1`; secondary CPUs program the saved `g_tcr_value`.
  Exhaustion now fails closed (`ENOMEM`, never a live tag); the global
  rollover/flush is gone. `mmu_release_asid` invalidates with `tlbi aside1is`
  before freeing the bit.
- **Stale futex deadline**: the dispatcher now clears `futex_deadline_ns` and
  the waiter registration whenever a futex call completes without blocking.
  Previously a call that returned `EAGAIN`/`ETIMEDOUT` left its deadline
  behind, so a later `FUTEX_WAIT` on the same task could believe its own
  timeout had already expired and return `ETIMEDOUT` immediately (this was the
  intermittent robust-mutex failure).
- **Tests**: the guest `[posix]` suite adds exec/vfork/PI-futex/process-group
  and blocking-pipe cases; `make host-test` covers the ASID pool; the stock
  musl 1.2.5 program reports `exec=1 spawn=1 vfork=1 pi=1 pthread=1
  robust=1`, and `make smoke` is green with `BRAINIX_GUEST_SECURITY_OK`.

### 2026-12-17 — robust mutexes: the robust-futex list walk (Roadmap 2.0 item 3)

- **`SYS_exit` walks the thread's robust list**: `struct robust_list_head`
  (`{next, futex_offset, pending}`, 24 bytes) and each entry's `next` word are
  read with `copy_from_user`, the futex word is `entry + futex_offset`, and
  the walk is bounded. If the word is still owned by the exiting tid, the
  kernel writes `(word & FUTEX_WAITERS) | FUTEX_OWNER_DIED` and wakes one
  waiter, which is exactly what `pthread_mutex_lock` turns into `EOWNERDEAD`.
  `pending` is processed too, so a thread that dies in the middle of its
  user-space CAS is covered. Robust mutexes are plain futexes, so no
  priority-inheritance machinery is involved.
- **`get_robust_list` (274)**: returns the caller's own list head and the
  24-byte entry size (a foreign pid is `ESRCH`, missing pointers `EFAULT`).
  musl probes this call before it enables `PTHREAD_MUTEX_ROBUST`, so the
  syscall is what makes robust mutexes available to a stock libc.
- **Tests**: the guest `[posix]` suite links a hand-built robust list into a
  worker thread that exits holding the mutex and checks the owner-died word
  and the wakeup; the musl program adds a `PTHREAD_MUTEX_ROBUST` thread that
  dies under the lock, observes `EOWNERDEAD`, marks the mutex consistent and
  unlocks (`robust=1`).
- **Limits**: priority-inheritance futexes (`FUTEX_LOCK_PI`/`UNLOCK_PI`) and
  `FUTEX_CMP_REQUEUE_PI` remain `ENOSYS`; `get_robust_list` exposes only the
  caller's list (no ptrace).

### 2026-12-17 — real threads and futex: pthreads on a stock musl (Roadmap 2.0 item 3)

- **Process resources are refcounted** (`docs/threads-futex-audit.md`): a task
  now points at a `task_mm_t` (page tables, ASID, `mmap` cursor, heap end,
  `refs` and the live-thread count), a `task_fdtable_t` (descriptor array) and
  a `task_fs_t` (`umask`); the CSpace also carries `refs`. `fork` allocates
  fresh copies, threads share them, and `task_destroy` runs the teardown
  exactly once, for the last holder. `mm->lock` serialises `brk`/`mmap`/
  `munmap`/`mprotect` and the COW fault path between threads, and the lock
  ordering (`mm->lock` → `sched_lock` → CSpace/ASID locks) is documented.
- **Threads**: `clone` with `CLONE_VM|CLONE_THREAD` (plus `FS`, `FILES`,
  `SIGHAND`, `SYSVSEM`, `SETTLS`, `PARENT_SETTID`, `CHILD_SETTID`,
  `CHILD_CLEARTID`, `DETACHED`) creates a thread on the caller's stack with
  its own `TPIDR_EL0`; the child returns 0 while the parent receives the tid.
  `CLONE_VM` without `CLONE_THREAD`/`CLONE_SIGHAND` is `EINVAL`, and
  `CLONE_VFORK`/`CLONE_PTRACE`/`CLONE_NEWNS`/`CLONE_PARENT` remain `ENOSYS`
  (so `posix_spawn` still falls back).
- **Thread groups and exit**: tasks carry `tgid`/`is_thread`; `getpid` returns
  the group id while `gettid` is the per-thread id, and `wait4`/`waitid` see
  only the leader, once `mm->live` reaches zero. `SYS_exit` ends one thread; a
  leader that leaves first parks in `TASK_EXITING`; `exit_group` marks the
  other threads dead (reaping them at their next exception boundary or
  immediately if they are not running) and the group is reported once.
  `CLONE_CHILD_CLEARTID`/`set_tid_address` zero the user word and wake its
  futex at exit, which is how `pthread_join` and musl's thread-list lock
  work. `exec` is refused while `mm->live > 1`.
- **Futex**: `WAIT`/`WAIT_BITSET` re-check the word, register
  `(mm, uaddr, bits, deadline)` and block through the retried-syscall path;
  `WAKE`/`WAKE_BITSET` wake up to `val` matching waiters and always bump the
  scheduler wake generation, so a check-then-block race is retried instead of
  losing the wakeup. Timeouts are driven by the timer IRQ; `REQUEUE`/
  `CMP_REQUEUE` wake both words. Priority-inheritance futexes stay `ENOSYS`
  and the robust list is stored but not walked.
- **ASID rollover**: when the 8-bit pool is exhausted the allocator issues
  `tlbi vmalle1is` → `DSB ISH` → `ISB`, clears the bitmap and reuses the
  lowest ASID instead of failing.
- **Tests**: a new host `tests/task_refcount_test.c` covers last-owner
  refcounts, thread-group live counting and concurrent holders; the ASID
  host test now exercises both full-pool rollover and a small artificial
  limit. The guest `[posix]` suite creates two threads, waits on a shared
  futex, joins through CLEARTID and checks `gettid`/`getpid`, `EAGAIN`,
  `ETIMEDOUT` and alignment errors. The musl smoke program now runs two
  joinable pthreads plus a detached one (mutex, condvar, join, `__unmapself`)
  and reports `pthread=1`.
- **musl overlay**: a few aarch64 assembly files hard-code Linux syscall
  numbers; the build script rewrites `clone` 220→139, `exit` 93→1,
  `munmap` 215→100 and `rt_sigreturn` 139→105 to match Brainix's table.
- **Validation**: `make host-test` green (including the new refcount test);
  QEMU smoke `SMOKE_OK` with the guest thread/futex line; the musl binary
  prints `BRAINIX_MUSL_OK ... pthread=1` and exits 0.
- **Limits**: `CLONE_SIGHAND` copies the signal state instead of sharing it,
  so a handler installed after `pthread_create` is not seen by existing
  threads; `vfork`/`posix_spawn` and multithreaded `exec` are unsupported;
  PI futexes and robust-list walking are future work.

### 2026-12-17 — rusage, times, groups, sigaltstack, priorities and affinity (Roadmap 2.0 item 3)

- **Syscalls 173–180**: `getrusage`, `times`, `getgroups`, `sigaltstack`,
  `getpriority`, `setpriority`, `sched_getaffinity` and
  `sched_setaffinity`. These are the small calls a libc and real programs
  probe before doing anything; they now answer instead of `ENOSYS`.
- **Accounting**: Brainix keeps no CPU-time counters, so `getrusage` fills the
  144-byte Linux `struct rusage` with zeros (the same shape `wait4` reports;
  `RUSAGE_SELF`/`CHILDREN`/`THREAD` are validated) and `times` returns the
  monotonic tick count with a zeroed `struct tms`.
- **Groups and priorities**: `getgroups` reports zero supplementary groups
  (`EINVAL` for a negative size, `EFAULT` for a missing list); `getpriority`
  returns nice 0 encoded as Linux does (`20 - nice`) and `setpriority` clamps
  and accepts a value without changing scheduling.
- **sigaltstack**: the 24-byte Linux `stack_t` (shared with the compact
  `ucontext_t`) is validated — `SS_DISABLE`/`SS_AUTODISARM` only, a real stack
  needs `ss_sp` and at least `MINSIGSTKSZ` — but `SA_ONSTACK` frames are not
  delivered, so a query always reports `SS_DISABLE`.
- **Affinity**: `sched_getaffinity` writes a mask of the online CPUs (8 bytes
  of the caller's buffer) and `sched_setaffinity` accepts a mask that
  intersects them; an unknown pid is `ESRCH`, a short buffer `EINVAL`, an
  empty mask `EINVAL`.
- **musl**: the overlay maps the eight names and `hello.c` checks
  `getrusage`/`times`/`getgroups`/`sigaltstack`/`getpriority`/`setpriority`/
  `sched_getaffinity`/`sched_setaffinity`, reporting `sys=<ok>`.
- **Validation**: `make host-test` 1376 PASS / 0 FAIL (`struct tms`,
  `stack_t` and constant checks); QEMU smoke with `[posix] rusage/times,
  groups, sigaltstack, priorities and affinity behave`; the musl binary
  prints `BRAINIX_MUSL_OK ... map=1 sys=1` over repeated runs.
- **Limits**: no CPU-time accounting, no nice-level scheduling, no alternate
  signal-stack delivery and no CPU pinning (the mask is reported, not
  enforced).

### 2026-12-17 — file-backed private mmap (Roadmap 2.0 item 3)

- **`SYS_MMAP`**: a non-anonymous `MAP_PRIVATE` request now takes a readable
  BKFS or initrd descriptor and a page-aligned offset. Each page of the
  mapping is filled from the file (`bkfs_read_at`/the packed initrd image)
  into a freshly allocated private frame, so writes stay in the mapping,
  bytes past EOF read as zeros, and the file itself is never modified.
  `MAP_SHARED` would need a page cache and is `EINVAL`; a write-only
  descriptor is `EACCES`, a dead one `EBADF`, and pipes/sockets/console
  `ENODEV`. The anonymous path is unchanged (`fd == -1`, zero offset).
- **musl**: `hello.c` maps `/hello.txt` with `PROT_READ`/`MAP_PRIVATE`,
  compares it with the file contents, checks the zero tail, unmaps it and
  confirms `MAP_SHARED` fails with `EINVAL`, reporting `map=<ok>`.
- **Validation**: `make host-test` 1373 PASS / 0 FAIL (new
  `posix_mmap_file_flags_supported` checks); QEMU smoke with
  `[posix] file-backed mmap snapshots files privately and rejects shared
  mappings`; the musl binary prints `BRAINIX_MUSL_OK ... fs=1 map=1` over
  repeated runs.
- **Limits**: no shared/file-backed writable mappings, no `MAP_FIXED`, no
  page cache and no demand paging — a file mapping copies the requested
  range eagerly.

### 2026-12-17 — statfs capacity and the flat root's namespace limits (Roadmap 2.0 item 3)

- **Syscalls 165–172**: `statfs`, `fstatfs`, `mkdirat`, `linkat`,
  `symlinkat`, `readlinkat`, `chdir` and `fchdir`.
- **Capacity**: `statfs`/`fstatfs` fill the Linux/AArch64 120-byte
  `struct statfs` (`include/posix_abi.h`). The root and BKFS files report the
  new `bkfs_statfs()` counters (512-byte blocks, usable data blocks, free
  blocks from the allocation bitmap, 256 inode slots with the free count),
  initrd files report their packed size and entry count as read-only space,
  and the console, pipes and sockets report a pseudo filesystem with no
  space. A missing path is `ENOENT` and a dead descriptor `EBADF`.
- **Namespace limits**: the flat root has no directory inodes and no second
  name per inode, so `mkdirat` reports `EEXIST` for a taken name and
  `EOPNOTSUPP` otherwise, `linkat`/`symlinkat` report `EOPNOTSUPP` (initrd
  sources `EROFS`, taken targets `EEXIST`), and `readlinkat` reports `EINVAL`
  for a regular file — which is exactly what musl's `realpath()` needs to
  accept a path as final. `chdir("/")` and `fchdir()` on the root directory
  descriptor succeed; a file is `ENOTDIR` and a missing path `ENOENT`.
- **musl**: the overlay maps the eight names and `hello.c` checks `statfs`/
  `fstatfs`, `chdir`, `mkdir`/`symlink` (`EOPNOTSUPP`), `readlink`
  (`EINVAL`), `fchdir` (`ENOTDIR`) and `realpath("/hello.txt")`, reporting
  `fs=<ok>`.
- **Validation**: `make host-test` 1372 PASS / 0 FAIL (`struct statfs` layout
  and magic values, BKFS capacity and free-block accounting); QEMU smoke with
  `[posix] statfs reports capacity and the flat root rejects directories and
  links`; the musl binary prints `BRAINIX_MUSL_OK ... trunc=1 meta=1 fs=1`
  over repeated runs.
- **Limits**: `utimensat` still only validates, and there are no directories,
  hard links, symlinks or `statfs`-reported free inode enforcement.

### 2026-12-17 — rename and file metadata by path and descriptor (Roadmap 2.0 item 3)

- **Syscalls 158–164**: `renameat`, `renameat2`, `fchmod`, `fchmodat`,
  `fchown`, `fchownat` and `utimensat`. The namespace is flat, so both rename
  directories are the root (`AT_FDCWD` or a live directory descriptor for a
  relative path); `rename` rewrites the inode name in place, replaces an
  existing target (with the same ownership rule as `unlink`), and rejects
  `renameat2` flags other than 0. Renaming an initrd entry is `EROFS` and
  renaming onto the root is `EBUSY`.
- **Metadata**: `bkfs_chmod_inode_for()`/`bkfs_chown_inode_for()` back the
  descriptor calls (`fchmod`/`fchown`) and the path calls
  (`fchmodat`/`fchownat`), so both share the owner/`CAP_FOWNER` and
  `CAP_FSETID` rules. The console, pipes, sockets and directories are
  `EINVAL`; initrd files are `EROFS`; bad descriptors are `EBADF`.
- **`utimensat`**: BKFS stores no timestamps, so an existing file (or a
  descriptor with `AT_EMPTY_PATH`) is accepted and left unchanged; a missing
  file is `ENOENT`, the root `EISDIR`, and an unreadable `times` pointer
  `EFAULT`.
- **musl**: the overlay maps the seven names and `hello.c` chmods, stats,
  calls `utimensat`, renames and re-stats the file, reporting `meta=<ok>`.
- **Validation**: `make host-test` 1368 PASS / 0 FAIL (new BKFS rename
  checks); QEMU smoke with `[posix] rename, fchmod/fchown and utimensat
  manage file metadata`; the musl binary prints `BRAINIX_MUSL_OK ... trunc=1
  meta=1` over repeated runs.
- **Limits**: still no directories, symlinks, `statfs`, `mkdirat`, `linkat`
  or timestamps; `utimensat` only validates.

### 2026-12-17 — ftruncate/truncate/fsync and path stat() (Roadmap 2.0 item 3)

- **Syscalls 153–157**: `ftruncate`, `truncate`, `fsync`, `fdatasync` and
  `sync`. `ftruncate`/`truncate` resize a writable BKFS file to an exact
  length through the new `bkfs_truncate_to()`: shrinking frees the trailing
  blocks and zeroes the tail of the last kept block, growth zero-fills the new
  range, and a length past `BKFS_MAX_FILE_SIZE` is `EINVAL`. initrd files are
  `EROFS`, read-only descriptors and non-regular files (`EINVAL`), and pipes
  are `EINVAL`. Nothing is cached, so `fsync`/`fdatasync` validate the
  descriptor and return 0; `sync` is a no-op.
- **VFS broker**: `VFS_OP_FTRUNCATE` and `VFS_OP_FSYNC` extend the proxy
  protocol, so `ftruncate`/`fsync` work on descriptors opened through `vfsd`
  as well as on direct kernel descriptors. The kernel-side proxy gate checks
  the write right for truncation and either right for a flush.
- **musl**: the overlay maps the five names and `hello.c` now writes, truncates
  to 3 and 6 bytes (checking the zero-filled growth), syncs, truncates by path
  and re-stats the file, reporting `trunc=<ok>`. Mapping `newfstatat` to
  `SYS_FSTATAT` also fixes musl's path-based `stat()`/`lstat()`, which had been
  `ENOSYS`.
- **Validation**: `make host-test` 1365 PASS / 0 FAIL (new BKFS
  `truncate_to` resize and permission checks); QEMU smoke with the guest line
  `[posix] ftruncate/truncate resize files and fsync validates descriptors`;
  the musl binary prints `BRAINIX_MUSL_OK ... poll=1 wait=1 id=1 trunc=1` over
  repeated runs.
- **Limits**: BKFS keeps no timestamps, so `utimensat`/`fchmod`/`renameat`/
  `mkdirat`/`statfs` are still `ENOSYS`; truncation is synchronous, so a flush
  only validates the descriptor.

### 2026-12-17 — identity, process groups, rlimits and umask (Roadmap 2.0 item 3)

- **Syscalls 140–152**: POSIX-shaped `getuid`/`geteuid`/`getgid`/`getegid`
  (140–143, distinct from the legacy 23–26 numbers), `gettid`, `getpgid`/
  `setpgid`/`setsid`/`getsid`, `getrlimit`/`setrlimit`/`prlimit64` and
  `umask`. Brainix has no process groups or sessions, so a task is its own
  group and session leader (`getpgid`/`getsid` return its id, `setpgid`/
  `setsid` are accepted no-ops). `RLIMIT_NOFILE` reports the descriptor table
  (`TASK_MAX_FDS`), `RLIMIT_STACK` the 16 KB user stack, `RLIMIT_NPROC` 256
  and everything else `RLIM_INFINITY`; `setrlimit`/`prlimit64` accept the
  request but nothing is enforced yet. `umask` is per task (default `022`),
  inherited across fork, and reported but not applied by BKFS.
- **Child-exit wake fix**: `signal_notify_child_exit()` now always advances
  the scheduler wake generation, not only when the parent was already
  blocked. Before, a `wait4()` that decided to block in the window between
  checking its children and actually sleeping could sleep through the
  child's exit and hang (observed as a rare `GUEST_SECURITY_TEST_INCOMPLETE`
  timeout).
- **ABI**: `include/posix_abi.h` gains `RLIMIT_*`, `RLIM_INFINITY` and a
  16-byte `posix_rlimit_t`.
- **musl**: the overlay maps the 13 names onto 140–152 and `hello.c` checks
  `getuid`/`geteuid`/`getgid`/`getegid`, `gettid`/`getpgid`/`getsid`,
  `setsid`/`setpgid`, `getrlimit`/`setrlimit` (`EINVAL` for a bad resource)
  and `umask`, reporting `id=<ok>`.
- **Validation**: `make host-test` 1363 PASS / 0 FAIL (rlimit ABI checks and
  the guest line `[posix] identity, process groups, rlimits and umask`);
  QEMU smoke `SMOKE_OK` ×8 after the wake fix; the musl binary prints
  `BRAINIX_MUSL_OK ... poll=1 wait=1 id=1`.
- **Limits**: no process groups/sessions, resource limits are advisory, and
  `umask` does not affect BKFS modes.

### 2026-12-17 — clone(SIGCHLD): musl's fork() (Roadmap 2.0 item 3)

- **Syscall 139 `SYS_CLONE`**: the POSIX `clone(flags, stack, ptid, tls,
  ctid)` shape. A plain process fork is supported — `flags` is just the exit
  signal (0 or `SIGCHLD`), the child gets a COW copy of the address space,
  descriptors and credentials, and the parent receives its id while the child
  returns 0. A caller-provided stack (`ENOSYS`), `CLONE_VM`/thread flags
  (`ENOSYS`) and a non-`SIGCHLD` exit signal (`EINVAL`) are rejected;
  `ptid`/`tls`/`ctid` are ignored because they only matter together with the
  rejected `CLONE_*SETTID`/`CLONE_SETTLS` flags (musl passes only two
  arguments to `clone`).
- **Refactor**: the fork body is now `fork_process()` shared by the legacy
  `SYS_FORK` and `sys_clone`, returning a child id or a negative `-errno`.
- **musl**: the overlay maps `clone` to 139 and `hello.c` now calls
  `fork()` + `waitpid()` and `fork()` + `waitid()` (checking the exit code,
  `WIFEXITED`, `ECHILD` after reaping and the `CLD_EXITED` `siginfo_t`); the
  program reports `wait=<ok>`.
- **Validation**: `make host-test` 1360 PASS / 0 FAIL; QEMU smoke `SMOKE_OK`
  ×3 with the guest `clone(SIGCHLD)` check inside
  `[posix] wait4/waitid report exit codes, signals and SIGCHLD info`; the
  musl binary prints `BRAINIX_MUSL_OK ... dir=35/1 unlink=1/1 poll=1 wait=1`
  over repeated runs.
- **Limits**: threads (`CLONE_VM`/`CLONE_THREAD`) still need `futex` and
  per-thread TLS, `posix_spawn`'s `CLONE_VFORK` is `ENOSYS`, and a clone
  exit signal other than `SIGCHLD` is rejected.

### 2026-12-17 — wait4/waitid child-exit reporting (Roadmap 2.0 item 3)

- **Syscalls 137–138**: `SYS_WAIT4` and `SYS_WAITID`. `wait4` returns the
  reaped pid and the encoded wait status (exit code in bits 8–15, or the
  terminating signal in the low 7 bits), honours `WNOHANG`, accepts
  `WUNTRACED`/`WCONTINUED` (no job control yet) and zeroes an optional
  `rusage`. `waitid` fills a Linux `siginfo_t` (`SIGCHLD`, `CLD_EXITED` or
  `CLD_KILLED`, `si_pid`/`si_uid`/`si_status`) and implements `WNOWAIT`,
  which leaves the dead child reapable.
- **Blocking**: with no exited child a wait sleeps on the scheduler wake
  generation and the SVC is retried, so a child that exits between the check
  and the block is never missed. A dead child whose CPU has not published
  `switched_out` yet nudges the generation instead of blocking, and a
  `SIGCHLD` posted during the race retries the syscall rather than reporting
  a spurious `EINTR`.
- **Scheduler**: `sched_wait_child_status()` (exit code, terminating signal,
  child id, uid) and `sched_peek_child_status()` (same, without reaping)
  share one walk over the caller's children; `wait(-1)` now skips live
  children and keeps scanning for an exited one. `sched_bump_wake_generation()`
  advances the wake generation without waking anyone.
- **ABI**: `include/posix_abi.h` gains the `W*`/`P_*` values and a 144-byte
  `posix_rusage_t`.
- **musl**: the overlay maps `wait4`/`waitid` onto 137/138; `hello.c` now
  reports `wait=<ok>` after checking that `wait4`/`waitid` return `ECHILD`
  with no children (musl programs still cannot `fork`, which needs `clone`).
- **Validation**: `make host-test` 1360 PASS / 0 FAIL (new `waitid(WNOWAIT)`
  and wake-generation scheduler checks, `W*`/`P_*`/`rusage` ABI checks); QEMU
  smoke `SMOKE_OK` ×3 with `[posix] wait4/waitid report exit codes, signals
  and SIGCHLD info`; the musl binary prints
  `BRAINIX_MUSL_OK ... poll=1 wait=1`.
- **Limits**: no process groups (`pid == 0` means "any child", `pid < -1` is
  `ECHILD`), no stopped/continued reporting, and `rusage` is always zero.

### 2026-12-17 — directory descriptors, unlinkat and poll (Roadmap 2.0 item 3)

- **Syscalls 133–136**: `SYS_GETDENTS64`, `SYS_UNLINKAT`, `SYS_POLL`,
  `SYS_PPOLL`. `openat("/", O_RDONLY|O_DIRECTORY)` now returns a real
  directory descriptor (`TFD_DIR`), and `getdents64` enumerates the flat root
  as Linux `linux_dirent64` records: `.`/`..`, then the initrd files, then the
  BKFS inodes visible to the caller (inode numbers and `d_type` included).
  `unlinkat` removes a BKFS file (`EROFS` for the initrd, `EISDIR` for the
  root, `ENOTDIR` for `AT_REMOVEDIR`). `poll`/`ppoll` report
  `POLLIN`/`POLLOUT`/`POLLHUP`/`POLLERR`/`POLLNVAL` for console stdin/stdout,
  pipes, initrd/BKFS files, directory descriptors, UDP/TCP sockets and IPC
  endpoints, and block on a timeout or on the scheduler wake generation.
- **Relative names against a directory fd**: `openat`, `faccessat` and
  `unlinkat` now accept a live directory descriptor as `dirfd` for a relative
  path (it is the root); any other live descriptor is still `ENOTDIR`, and a
  dead one `EBADF`.
- **`O_*` fixes**: `openat` accepts `O_DIRECTORY`; the aarch64 values for
  `O_DIRECTORY`/`O_NOFOLLOW`/`O_DIRECT`/`O_LARGEFILE` are used everywhere.
- **musl**: `third_party/musl-brainix/hello.c` now also calls
  `opendir`/`readdir`/`closedir`, `unlink` and `poll`; the overlay maps
  `getdents64`, `unlinkat` and `ppoll` onto 133/134/136 (musl's `poll` is
  `ppoll`). The hello program reports
  `dir=<entries>/<saw hello.txt> unlink=<ok>/<gone> poll=<ok>` and exits 0.
- **Validation**: `make host-test` 1354 PASS / 0 FAIL (new poll/dirent ABI
  checks); QEMU smoke `SMOKE_OK` ×3 with the new guest line
  `[posix] getdents64, unlinkat and poll/ppoll over the flat root`; the musl
  binary prints `BRAINIX_MUSL_OK ... dir=35/1 unlink=1/1 poll=1`.
- **Limits**: the namespace is still flat (no `mkdirat`/`renameat`, no
  subdirectories), `ppoll`'s temporary signal mask is accepted but ignored,
  and poll readiness for VFS proxy descriptors only reflects queued IPC
  messages.

### 2026-12-16 — musl bring-up: TLS, faccessat and the remaining libc syscalls (Roadmap 2.0 item 3)

- **Syscalls 122–132**: `SYS_DUP`, `SYS_TKILL`, `SYS_FUTEX`,
  `SYS_GETITIMER`, `SYS_SETITIMER`, `SYS_SET_ROBUST_LIST`,
  `SYS_SCHED_SETSCHEDULER`, `SYS_SCHED_GETSCHEDULER`, `SYS_SCHED_GETPARAM`,
  `SYS_RT_SIGQUEUEINFO`, and `SYS_FACCESSAT`. `dup` allocates the lowest free
  slot and shares the descriptor through `dup2`; `tkill` is `kill` (no thread
  groups); `set_robust_list` is accepted and ignored; `faccessat` is the
  `AT_FDCWD`/absolute-path form of `access` with `AT_EACCESS`/
  `AT_SYMLINK_NOFOLLOW` accepted. `futex`, the interval timers, the scheduler
  queries and `rt_sigqueueinfo` report `ENOSYS` — a single-threaded musl
  program never reaches `futex`, and the rest are optional.
- **Unknown-number policy**: legacy numbers (< 89) still return the bare `-1`
  sentinel their callers compare against; numbers in the POSIX block return
  `-ENOSYS` so a stock libc can fall back or set `errno`. This keeps
  `open_backend`'s `== -1` check intact while giving musl a real `ENOSYS` for
  e.g. `faccessat2`.
- **TLS context**: `SAVE_FULL_FRAME`/`RESTORE_FULL_FRAME` now save and restore
  `TPIDR_EL0` in the free frame slot at `0x118`. The kernel itself uses
  `TPIDR_EL1`, so a user libc's thread pointer survives preemption and
  migration between CPUs; without this, musl's `errno` (TP-relative) faulted
  as soon as a task moved cores.
- **Linker**: `user/linker.ld` collects `.init_array`/`.fini_array`, `.got` and
  `.tm_clone_table` into the writable segment, and the musl build uses
  `-z max-page-size=4096` so every `PT_LOAD` is page-aligned and the loader's
  no-shared-pages rule holds.
- **Musl port**: `third_party/musl-brainix/bits/syscall.h.in` maps musl's
  aarch64 names onto the Brainix numbers (unimplemented names map to a
  reserved `ENOSYS` slot; the aarch64 header's `#ifdef` set is preserved, so
  musl picks `mmap`/`dup3`/`fstatat` rather than the 32-bit compat variants).
  `scripts/build-musl.sh` fetches musl 1.2.5, overlays the header and builds a
  static `libc.a` with clang (`--target=aarch64-linux-musl`), then links
  `third_party/musl-brainix/hello.c` against `user/linker.ld`.
- **Validation**: the resulting `hello.elf` boots under QEMU, prints through
  musl `printf`, allocates and frees with musl `malloc`, and exits through
  `exit_group`; `make host-test` remains 1348 PASS / 0 FAIL and QEMU smoke
  passes (`SMOKE_OK`).
- **Limitations**: no threads (`futex`/`clone` are `ENOSYS`), no file-backed
  mappings, no `poll`/`getdents64`, and the musl build is opt-in (network fetch)
  rather than part of `make all`.

### 2026-12-16 — errno-returning descriptor syscalls for a stock libc (Roadmap 2.0 item 3)

- **Syscalls 114–121**: `SYS_POSIX_READ`, `SYS_POSIX_WRITE`, `SYS_POSIX_CLOSE`,
  `SYS_EXIT_GROUP`, `SYS_FSTATAT`, `SYS_SET_TID_ADDRESS`, `SYS_DUP3`, and
  `SYS_PIPE2`. The legacy `read`/`write`/`close` keep their bare `-1` sentinel
  for the existing programs; the new group validates the user buffer first and
  returns a real negative errno, which is what a stock libc syscall layer
  expects.
- **Semantics**: `read`/`write` report `EBADF` for a missing descriptor,
  `EFAULT` for a buffer outside the user VA range, `EAGAIN` for console
  backpressure, and `EIO` for internal failures. `close` on the implicit
  console descriptors 0–2 is a successful no-op (there is no slot to release).
  `set_tid_address` returns the caller's tid and ignores the robust-list
  pointer. `fstatat` reuses the `stat` lookup, strips leading slashes, requires
  `AT_FDCWD` for a relative name (`ENOTDIR` for a live descriptor, `EBADF` for
  an invalid one), ignores `dirfd` for an absolute path, reports `/` as a
  `0555` directory, accepts `AT_SYMLINK_NOFOLLOW`/`AT_EMPTY_PATH` (the latter
  becomes `fstat`), and rejects other flags with `EINVAL`. `dup3` validates
  `O_CLOEXEC`-only flags, rejects `oldfd == newfd` with `EINVAL`, and tags the
  new descriptor with `FD_CLOEXEC`; `pipe2` applies `O_CLOEXEC`/`O_NONBLOCK` to
  both ends.
- **Libc**: `fstatat()`, `dup3()`, and `pipe2()` wrappers translate the negative
  errno; the raw `__bk_posix_*` stubs are available for tests.
- **Validation**: the guest suite round-trips a kernel descriptor through
  `SYS_POSIX_WRITE`/`SYS_POSIX_READ`, checks `EBADF`/`EFAULT` and the zero-length
  read, compares `fstatat("hello.txt")` with `stat`, checks `ENOENT`,
  `ENOTDIR`, and `/` as a directory, and exercises `pipe2` (`FD_CLOEXEC` +
  `O_NONBLOCK` on both ends, data round-trip) and `dup3` (`EINVAL` cases and a
  `CLOEXEC` duplicate). `make host-test` remains 1348 PASS / 0 FAIL; QEMU smoke
  passes (`SMOKE_OK` ×4).
- **Follow-ups**: the musl arch port (syscall-number mapping, crt, build) and
  the remaining libc surface it pulls in.

### 2026-12-16 — Linux-compatible initial stack and ELF auxv (Roadmap 2.0 item 3)

- **Initial stack**: `task_setup_user_stack()` now builds the Linux process-entry
  layout high to low: `argc`, `argv[]`, a NULL, an empty `envp[]` (a single
  NULL), the auxiliary vector, a copy of the program headers, 16 random bytes,
  and the argument strings. The final stack pointer (which points at `argc`) is
  16-byte aligned, with the padding placed between the strings and the auxv,
  exactly like Linux. Brainix's own `crt0` still reads `argc`/`argv` from
  `x0`/`x1`, so existing programs are unaffected.
- **Auxv**: `AT_PHDR`/`AT_PHNUM`/`AT_PHENT` (the kernel copies the phdr table
  onto the stack; the loader maps segments at link-time addresses, so a libc
  derives a zero load base), `AT_PAGESZ` 4096, `AT_ENTRY`, `AT_EXECFN`,
  `AT_UID`/`AT_EUID`/`AT_GID`/`AT_EGID`, `AT_SECURE` 0, `AT_HWCAP` 0,
  `AT_CLKTCK` 100, `AT_RANDOM` (16 bytes from the kernel RNG), and `AT_NULL`.
  A stock libc startup (musl's `_start_c`) can therefore initialise TLS from
  `PT_TLS`, seed the stack protector, and read the real/effective ids.
- **Constants**: `include/posix_abi.h` carries the `POSIX_AT_*` auxv types, the
  `posix_auxv_t` entry, and the unprefixed `AT_*` aliases.
- **Validation**: `tests/posix_abi_test.c` grew 3 checks for the auxv types and
  entry layout (1348 total, 0 fail). `user/crt0.S` records the entry SP and the
  guest suite walks the stack: alignment, `argc`/`argv[]`/NULL, empty `envp`,
  `AT_NULL` termination, `AT_PAGESZ`/`AT_PHENT`/`AT_PHNUM`, `AT_ENTRY`,
  `AT_PHDR` pointing at a readable `PT_LOAD` header, `AT_EXECFN`, all four id
  entries, and non-zero `AT_RANDOM` bytes. QEMU smoke passes (`SMOKE_OK` ×4).
- **Limitations**: the environment is empty (no `envp` support yet), the stack
  is still 16 KB, and `AT_PLATFORM`/`AT_BASE` are not provided.
- **Follow-ups**: the musl arch port (syscall-number mapping, crt, build) and
  the POSIX-shaped `read`/`write`/`close`/`exit_group`/`fstatat` syscalls it
  needs.

### 2026-12-16 — `getcwd`, `access`, and `openat` (Roadmap 2.0 item 3)

- **Syscall 111** (`SYS_GETCWD`): the namespace is flat, so the kernel reports
  `/` (two bytes including the terminator) and returns the length. A null
  buffer is `EFAULT`, a zero size `EINVAL`, and a size below 2 `ERANGE`.
- **Syscall 112** (`SYS_ACCESS`): accepts only `F_OK`/`R_OK`/`W_OK`/`X_OK`
  (`EINVAL` otherwise) and resolves the path with the same lookup as `stat`
  (BKFS metadata, initrd files as `0444`). The caller's real uid/gid bits are
  checked with `cred_may_access()`, so a `0600` file denies `X_OK` and a
  read-only file denies `W_OK` with `EACCES`; a missing name is `ENOENT`.
- **Syscall 113** (`SYS_OPENAT`): takes the POSIX `O_*` encoding (the raw
  legacy `open` keeps its historical encoding), validates the access mode and
  rejects unsupported bits with `EINVAL`, honours the creation `mode`
  (≤ `0777`, used only with `O_CREAT`) and `O_EXCL` (`EEXIST`), and applies
  `O_CLOEXEC`/`O_APPEND`/`O_NONBLOCK` to the new descriptor. With no directory
  descriptors, a relative path must use `AT_FDCWD` (a real descriptor is
  `ENOTDIR`, an invalid one `EBADF`); an absolute path ignores `dirfd` and the
  leading slashes are stripped, while `/` itself is `EISDIR`. The result is a
  kernel descriptor (BKFS or initrd) with an independently minted capability
  token, `EMFILE` when the table is full.
- **Libc**: `getcwd()` allocates with `malloc` when `buf` is null (a zero size
  means 2), and `access()`/`openat()` (variadic `mode`) translate the negative
  errno. `include/posix_abi.h` now carries `AT_*`, `F_OK`/`R_OK`/`W_OK`/`X_OK`
  and the path-layer constants.
- **Validation**: `tests/posix_abi_test.c` grew 3 checks for the `AT_*`/
  access-mode/open-flag constants (1345 total, 0 fail). The guest suite checks
  `getcwd` (including the `malloc` path and `ERANGE`), `access` (`F_OK`/
  `R_OK`, `ENOENT`, `EINVAL`, `X_OK` denial), and `openat` (create with `0600`,
  write/read round-trip, `fstat` mode and size, `FD_CLOEXEC`, an absolute path
  with a bogus `dirfd`, and `EEXIST`/`EINVAL`/`ENOTDIR`/`EBADF`/`EFAULT`/
  `EISDIR`). QEMU smoke passes (`SMOKE_OK`).
- **Follow-ups**: directories/`chdir`/`umask`, `preadv`/`pwritev`, and the full
  musl port.

### 2026-12-16 — `readv`/`writev` scatter-gather I/O (Roadmap 2.0 item 3)

- **Syscalls 109/110** (`SYS_READV`/`SYS_WRITEV`): the kernel walks the vector
  one segment at a time through the same per-descriptor paths as
  `read`/`write`, so pipes, IPC channels, initrd, BKFS, sockets, and the console
  all work. A short segment ends the transfer and a signal after partial
  progress returns the bytes already moved; when nothing was transferred the
  result is the POSIX `-EAGAIN` (the dispatcher then blocks and retries the
  console case, since a retry only happens with zero progress).
- **Validation**: at most `IOV_MAX` (1024) segments, `EINVAL` for a negative or
  oversized `iovcnt`, `EFAULT` for a null vector, an out-of-range segment
  pointer, or a faulting `iovec` array, `EOVERFLOW` when the summed length
  exceeds `SSIZE_MAX`, and `EBADF` for an unusable descriptor. The new
  `posix_iovec_validate()`/`posix_user_range_ok()` helpers in
  `include/posix_abi.h` are shared by the kernel and the libc wrapper.
- **Libc**: `readv()`/`writev()` are POSIX-shaped and translate the negative
  errno. VFS proxy descriptors have no kernel fd, so the wrapper walks the
  vector in userland and sends each segment through the broker RPC used by
  `read()`/`write()`.
- **Validation**: `tests/posix_abi_test.c` grew 12 checks for the vector
  validation, the iovec layout, and the user-range helper (1342 total, 0 fail).
  The guest suite writes three segments into a pipe and reads them back into
  two (including the short-segment case and `EAGAIN` on an empty pipe), then
  writes/reads a VFS proxy in two segments and checks `EINVAL`, `EFAULT`,
  `EBADF`, `EOVERFLOW`, and the empty-vector case. QEMU smoke passes
  (`SMOKE_OK`).
- **Follow-ups**: the `getcwd`/`access`/`openat` layer and `preadv`/`pwritev`.

### 2026-12-16 — `fcntl`, `ioctl`, and `FD_CLOEXEC` (Roadmap 2.0 item 3)

- **Syscall 107** (`SYS_FCNTL`): `F_GETFD`/`F_SETFD` implement `FD_CLOEXEC`,
  `F_GETFL` reports the POSIX/asm-generic access mode plus `O_LARGEFILE` and
  the stored status bits, `F_SETFL` stores `O_APPEND`/`O_NONBLOCK`, and
  `F_DUPFD`/`F_DUPFD_CLOEXEC` allocate the lowest free descriptor at or above
  the argument (clamped to fd 3) with an independently minted capability token.
  File locking and `SIGIO`/owner tracking are not implemented
  (`F_GETLK`/`F_SETLK`/`F_SETLKW`/`F_GETOWN`/`F_SETOWN` return `ENOSYS`);
  unknown commands are `EINVAL`, a bad descriptor is `EBADF`, and a negative
  or out-of-range `F_DUPFD` argument is `EINVAL`.
- **Syscall 108** (`SYS_IOCTL`): the implicit console descriptors 0–2 answer
  `TCGETS`/`TCSETS`/`TCSETSW`/`TCSETSF` with an asm-generic 36-byte
  `posix_termios_t` (Linux console defaults; there is no line discipline, so
  settings are accepted but not enforced), `TIOCGWINSZ`/`TIOCSWINSZ` with a
  per-task geometry (default 24×80, inherited across `fork`), `FIONBIO`
  (`O_NONBLOCK` for the implicit console), `FIONREAD` (always 0) and `TCFLSH`
  (no-op). Every other descriptor returns `ENOTTY`; a null argument is
  `EFAULT`.
- **Descriptor state**: `task_fd_t` gained `fd_flags` (`FD_FLAG_CLOEXEC`) and
  `status_flags` (`FD_STATUS_APPEND`/`FD_STATUS_NONBLOCK`), kept separate from
  the raw open encoding. `O_APPEND` repositions every BKFS write to the current
  EOF, `O_NONBLOCK` stops the dispatcher from blocking console reads/writes,
  and `exec` closes every `FD_CLOEXEC` descriptor.
- **Libc wrappers**: `fcntl()`/`ioctl()` are variadic like their POSIX
  prototypes and translate the negative kernel errno into `-1`/`errno`.
  `include/posix_abi.h` now also carries the asm-generic `O_*` flags, `F_*`
  commands, `FD_CLOEXEC`, the console ioctl numbers, and the `termios`/
  `winsize` layouts.
- **Validation**: `tests/posix_abi_test.c` grew 5 checks for the flag,
  command, request, and structure layouts (1330 total, 0 fail). The guest suite
  exercises `F_GETFL`/`F_SETFL`, `F_GETFD`/`F_SETFD`, `F_DUPFD`, `O_APPEND`
  ordering, `ENOTTY`/`EBADF`, the console `TIOCGWINSZ`/`TCGETS` ioctls, and
  `FD_CLOEXEC` across `exec` (a control child without the flag still reads the
  file, the flagged one is closed). QEMU smoke passes (`SMOKE_OK`).
- **Follow-ups**: `readv`/`writev` and the `getcwd`/`access`/`openat` layer.

### 2026-12-16 — `clock_nanosleep` and sleep remaining time (Roadmap 2.0 item 3)

- **Syscall 106** (`SYS_CLOCK_NANOSLEEP`): `clock_nanosleep(clockid, flags,
  req, rem)` supports relative and `TIMER_ABSTIME` sleeps on
  `CLOCK_REALTIME`/`MONOTONIC`/`MONOTONIC_RAW`/`BOOTTIME`. The scheduler still
  sleeps on the monotonic timescale, so an absolute deadline is converted with
  the new `posix_abs_deadline_to_mono()` helper; an already-expired absolute
  request returns 0 without blocking. `CLOCK_REALTIME` comes from the PL031 RTC
  with one-second resolution, so absolute realtime sleeps are quantised.
  Unknown clocks, extra `flags`, and invalid `timespec` values return `EINVAL`;
  a null `req` returns `EFAULT`.
- **Return convention**: like Linux/musl, the libc `clock_nanosleep()` returns
  the error number itself (`EINTR`, `EINVAL`, ...) and never touches `errno`;
  the raw syscall keeps the negative-errno convention.
- **Remaining time**: an interrupted *relative* `nanosleep`/`clock_nanosleep`
  now writes the unslept time to `rem` (from the saved argument, since the
  signal is delivered after the syscall body). Absolute sleeps leave `rem`
  untouched, as POSIX specifies.
- **`EINTR`**: both sleeps report `EINTR` and never restart under
  `SA_RESTART`; the per-task deadline is cleared when the signal is taken.
- **Validation**: `tests/posix_abi_test.c` grew 5 deadline-conversion checks
  (1325 total, 0 fail). The guest suite sleeps relative and absolute on
  `CLOCK_MONOTONIC`, checks that an expired absolute request returns
  immediately, validates `EINVAL`/`EFAULT`, and interrupts a 1 s relative
  `clock_nanosleep` with `SIGUSR1` to check the returned `EINTR` and a non-zero
  `rem`. QEMU smoke passes (`SMOKE_OK`).
- **Follow-ups**: `fcntl`/`ioctl`, `readv`/`writev`, and the
  `getcwd`/`access`/`openat` layer.

### 2026-12-16 — `SA_SIGINFO` and `siginfo_t` (Roadmap 2.0 item 3)

`rt_sigaction` now honors `SA_SIGINFO`. `include/posix_abi.h` gained the Linux
AArch64 `siginfo_t` (128 bytes: `si_signo`/`si_errno`/`si_code` plus the
`_kill`/`_chld`/`_fault` union), the `SI_*`/`CLD_*` codes, and a compact
`ucontext_t`/`mcontext_t` carrying the interrupted registers, SP/PC/PSTATE and
the saved mask.

- **Delivery**: an `SA_SIGINFO` action writes the `siginfo_t` and `ucontext_t`
  above the signal frame and enters the handler as
  `handler(signo, siginfo_t *, ucontext_t *)`; plain handlers keep the single
  `handler(signo)` argument.
- **Origins**: each pending signal records where it came from (`signal_info_t`).
  `kill` stores `SI_USER` with the sender pid/uid, and a child's exit stores the
  `SIGCHLD` payload (`si_pid`, `si_status`, `CLD_EXITED`/`CLD_KILLED`); fatal
  signals also record `task_t.exit_signal` so the parent can tell a signal
  death from a normal exit.
- **Limits**: the `ucontext_t` is Brainix's compact layout, not Linux's fixed
  sigcontext; alternate stacks are still absent; and kernel faults do not raise
  catchable `SIGSEGV`/`SIGBUS`/`SIGILL` yet, so `si_addr` is never produced.
- **Validation**: host ABI tests pin the `siginfo_t` size and field offsets and
  the `SI_*`/`CLD_*` values (1320 checks, 0 fail). The guest suite checks the
  `SIGCHLD` siginfo (pid/status/code) and an `SA_SIGINFO` `SIGUSR1` handler that
  inspects `si_code`/`si_pid`/`si_uid` and the ucontext PC/SP; the `SIGKILL`
  test child now yields forever so the kill cannot race a normal exit, and the
  `EINTR`/`SA_RESTART` tests hand-shake with the child over an IPC pair before
  sleeping. `SMOKE_OK` ×12.
- **Follow-ups**: `nanosleep` remaining time, `clock_nanosleep`, `fcntl`/
  `ioctl`, `readv`/`writev`, and the `getcwd`/`access`/`openat` layer.

### 2026-12-16 — Signal-interrupted blocking syscalls (EINTR/SA_RESTART)

Blocking syscalls now honor POSIX signal interruption. A deliverable signal
that arrives while a task is blocked in (or entering) `nanosleep`, `IPC_*_WAIT`,
console read/write, or an IPC ring wait wakes the task; the dispatcher turns
that into `-EINTR` before re-running the syscall. If the delivered handler has
`SA_RESTART`, the dispatcher saves the original `x0–x5`, the handler runs, and
`rt_sigreturn` restores those arguments and rewinds `ELR` to re-issue the SVC
instead of returning `EINTR`. The restart is tied to the exact user signal-frame
address, so a nested handler returning first cannot consume an outer restart.
`nanosleep` always reports `EINTR` and clears its deadline; the remaining-time
pointer is still not filled. `signal_action_set` now preserves `SA_RESTART`
(it was previously stripped), and the scheduler declines to block when a signal
arrived between the EAGAIN result and the block.

- **Validation**: the guest signal test interrupts a 1 s `nanosleep` with a
  child-sent `SIGUSR1` (the child is released by an IPC handshake so the signal
  cannot arrive before the sleep starts) and checks `-1`/`EINTR` plus handler
  execution, then blocks in `ipc_recv_wait` with `SA_RESTART` and checks that
  the handler runs and the receive still returns the child's message.
  `make host-test` remains 1314 PASS / 0 FAIL; QEMU smoke passes (`SMOKE_OK`).
- **Follow-ups**: `SA_SIGINFO`/`siginfo_t`, `nanosleep` remaining time,
  `clock_nanosleep`, `fcntl`/`ioctl`, `readv`/`writev`, and the
  `getcwd`/`access`/`openat`-compatible layer.

### 2026-12-16 — POSIX signals (Roadmap 2.0 item 3)

Added the signal subsystem a shell or musl program needs: handlers, blocking,
`kill`, `SIGCHLD`, and fatal default actions. Delivery is frame-based and stays
entirely in the EL0 return path, so no signal work happens in interrupt
contexts other than rewriting the frame the CPU is about to restore.

- **Syscalls 102–105**: `SYS_RT_SIGACTION`, `SYS_RT_SIGPROCMASK`, `SYS_KILL`,
  `SYS_RT_SIGRETURN` (negative-errno convention). `rt_sigaction` requires the
  Linux AArch64 `sigsetsize == 8` and a valid user restorer for a caught signal;
  `SIGKILL`/`SIGSTOP` cannot be caught or blocked. `kill(pid, 0)` performs a
  permission-only probe.
- **Per-task state** (`src/signal.h`, `task_t.sig`): handler/flags/restorer/mask
  per signal, plus pending and blocked masks. `fork` inherits handlers and the
  mask but not pending signals; `exec` resets caught handlers to `SIG_DFL`,
  keeps ignored ones ignored, and clears pending/blocked.
- **Delivery** (`src/signal.c`): the lowest pending, unblocked signal is
  delivered by writing a 0x120-byte frame (x0–x30, ELR, SPSR, SP, signal
  number, saved mask) below the interrupted user SP and redirecting the frame
  to the handler with `x0 = signo` and `LR = restorer`. The handler returns
  through the user-space `__bk_sigreturn_trampoline`, which issues
  `SYS_RT_SIGRETURN`; the kernel validates the frame, restores registers,
  forces `SPSR_EL0t`, and restores the blocked mask. Delivery runs on syscall
  exit and on timer-IRQ return to EL0, so a compute-bound task still observes
  `SIGKILL`.
- **`SA_SIGINFO` payload**: when the action sets `SA_SIGINFO`, the same
  delivery also writes a 128-byte `posix_siginfo_t` and a compact
  `posix_ucontext_t` (registers, SP/PC/PSTATE, saved mask) above the signal
  frame and enters the handler as `handler(signo, siginfo_t *, ucontext_t *)`.
  Signal origins are recorded per signal (`signal_info_t`): `kill` fills
  `si_pid`/`si_uid` with `SI_USER`, and child exit fills the `SIGCHLD` branch
  with `si_pid`, `si_status`, and `CLD_EXITED`/`CLD_KILLED`.
- **Semantics**: `SA_NODEFER`, `SA_RESETHAND`, and per-action masks are honored.
  A deliverable signal that arrives while a task is blocked in a syscall wakes
  it; the syscall returns `EINTR`, except that `SA_RESTART` re-issues the
  original syscall after the handler returns (`nanosleep` always reports
  `EINTR`). Default actions terminate (`128 + signo` exit status) except
  `SIGCHLD`/`SIGCONT`/`SIGURG`/`SIGWINCH`/`SIGIO` (ignored) and the
  job-control stop signals (accepted but not acted on, since there is no
  stopped state or process groups).
  `kill` requires the same effective uid, `CAP_KILL`, or uid 0; a child's exit
  posts `SIGCHLD` to its parent.
- **User runtime**: `sigaction`, `sigprocmask`, `kill`, `raise`, and `signal`
  wrappers in `user/posix.c` (the wrapper always installs the sigreturn
  trampoline), `sigset_t`/`sigaction` constants and set helpers in
  `include/posix_abi.h`, and a working `kill` utility in the image.
- **Validation**: `tests/posix_abi_test.c` grew 14 signal ABI checks (87 total);
  the guest suite installs a handler and verifies `raise`/`kill`, blocked-then-
  unblocked delivery, `SIGKILL` rejection by `sigaction`, bad pid/signal errors,
  `SIGCHLD` on child exit, and a `SIGKILL`ed child reaped with status 137.
  `make host-test` passes 1314 checks (0 fail) and QEMU smoke passes
  (`SMOKE_OK` ×3).

### 2026-12-16 — Anonymous `mmap`/`munmap`/`mprotect` (Roadmap 2.0 item 3, VM prerequisite)

Added the virtual-memory surface musl needs before a libc port can run real
programs. New syscalls 99–101 (`SYS_MMAP`, `SYS_MUNMAP`, `SYS_MPROTECT`) keep the
negative-errno convention of the POSIX ABI foundation.

- **Anonymous private `mmap`**: a per-task bump arena starts at
  `USER_MMAP_BASE` (`0x40000000`, where the `brk` heap ends) and grows toward a
  1 MB guard below the user stack. Each page is allocated zeroed and mapped with
  the requested protection; `fd`/offset-backed, `MAP_SHARED`, and `MAP_FIXED`
  mappings are rejected (`ENODEV`/`EINVAL`). `MAP_NORESERVE` is accepted (no
  overcommit accounting yet) and a page-aligned `addr` is treated as a hint.
- **`munmap`** unmaps a page-aligned range inside the arena, releasing the
  physical pages and collapsing empty page tables. **`mprotect`** switches pages
  between `PROT_NONE`, read-only, and writable; writable+executable is refused by
  the kernel W^X invariant.
- **`PROT_NONE`** is a new leaf type (`DESC_PAGE_USER_NONE`) that removes EL0
  access while keeping the EL1 direct map reachable.
- **COW correctness**: a writable `mprotect` breaks COW through `mmu_cow_fault`,
  and read-only pages that a `fork` shared without marking COW are copied before
  write access is granted, so a child's store can never leak into the parent.
- **User runtime**: `mmap`/`munmap`/`mprotect` wrappers in `user/posix.c`
  (returning `MAP_FAILED`/`-1` with `errno`), raw `__bk_*` stubs, and
  `PROT_*`/`MAP_*` constants plus `posix_mmap_flags_supported`,
  `posix_mmap_prot_valid`, and `posix_page_round_up` helpers in
  `include/posix_abi.h`.
- **Validation**: `tests/posix_abi_test.c` grew 16 mmap/flag/rounding checks
  (73 total); the guest suite writes, reads back, toggles protection, verifies
  fork COW isolation, and checks the `EINVAL`/`ENODEV` error paths.
  `make host-test` passes 1300 checks (0 fail) and QEMU smoke passes
  (`SMOKE_OK`). File-backed/shared mappings, demand paging, and VA reuse remain
  follow-up work.

### 2026-12-16 — POSIX/musl ABI foundation (Roadmap 2.0 item 3)

Started the POSIX/musl compatibility layer with the kernel/user ABI foundation
that a musl port will sit on. All new syscalls use the negative-errno convention
(`-errno` from the kernel; wrappers return `-1` and set `errno`); legacy
syscalls keep their historical `(uint64_t)-1` / `-2` sentinels.

- **Shared ABI header** (`include/posix_abi.h`): Linux/musl AArch64-compatible
  errno values, 128-byte `posix_stat_t` with musl field offsets, 6×65
  `posix_utsname_t`, `posix_timespec_t`, mode type bits and `S_IS*` predicates,
  clock/seek/`GRND_*` constants, and pure helpers for clock support, timespec
  validation/conversion, `lseek` arithmetic, `stat` construction, and getrandom
  flag validation.
- **Syscalls 89–98**: `SYS_GETPID`, `SYS_GETPPID`, `SYS_LSEEK`, `SYS_STAT`,
  `SYS_FSTAT`, `SYS_UNAME`, `SYS_CLOCK_GETTIME`, `SYS_CLOCK_GETRES`,
  `SYS_GETRANDOM`, `SYS_NANOSLEEP` (`src/syscall.c`, `src/syscall.h`,
  `user/syscall.S`). `stat`/`fstat` report BKFS metadata, initrd files, console,
  pipes, sockets, and IPC channels; `lseek` operates on initrd/BKFS descriptors
  and rejects unseekable objects with `ESPIPE`. `CLOCK_REALTIME` comes from the
  PL031 RTC and monotonic/raw/boottime clocks from `CNTPCT_EL0`; `getrandom`
  serializes the kernel PRNG under an IRQ-safe lock and validates flags/pointers.
  `nanosleep` stores a per-task absolute monotonic deadline and blocks through
  `sched_block_retry_gen`; the timer IRQ calls the new `sched_wake_sleepers()`
  each tick and wakes only expired sleepers without bumping the global wake
  generation, so spurious wakeups resume against the same deadline.
- **VFS proxy protocol** (`include/vfs_protocol.h`, `src/syscall.c`,
  `user/vfsd.c`, `user/io.c`): added `VFS_OP_SEEK` and `VFS_OP_FSTAT`. The
  kernel request gate validates lengths, file read/write rights, and live
  descriptor capability tokens for both; `vfsd` forwards the operations to its
  backend descriptor and returns the offset/stat reply.
- **User runtime**: `user/posix.c` provides `lseek`, `stat`, `fstat`, `uname`,
  `clock_gettime`, `clock_getres`, `getrandom`, `nanosleep`, `getpid`, and
  `getppid` wrappers plus the process `errno`; proxy-aware `lseek`/`fstat`
  route through the VFS broker while direct descriptors use the raw syscalls.
  The legacy `-2` channel sentinel is now `IPC_EAGAIN`/`BK_EAGAIN` so standard
  `EAGAIN` can be 11.
- **Validation**: new `tests/posix_abi_test.c` (57 checks) locks down ABI
  layout, constants, and conversion/seek edge cases in `make host-test`; the
  guest security test exercises the new calls over direct and VFS proxy paths,
  including errno mapping and bad-pointer/flag rejection. `make host-test`
  passes 1284 checks (0 fail), the kernel builds cleanly, and QEMU smoke passes
  (`SMOKE_OK`). Signals, `nanosleep` interruption/`rem`, and full musl libc
  integration are follow-up work in the same roadmap item.

### 2026-12-16 — Zero-copy IPC ring channels (Roadmap 2.0 item 1)

Added a capability-gated zero-copy SPSC IPC ring channel subsystem on top of
the shared-buffer work, implementing the transparent data-movement engine for
Roadmap 2.0 without copying payload bytes through the kernel.

- **Shared ring layout** (`include/ipc_ring_proto.h`): control page (header +
  64 slot descriptors) followed by fixed-size payload slots; lock-free SPSC
  producer/consumer helpers with acquire/release ordering and defensive header
  validation.
- **Capability model**: new `CAP_TYPE_IPC_RING` endpoint capability (bounded by
  `range_len`) carrying the ring id in `object_ptr`; producer is
  `WRITE|REVOKE`, consumer is `READ|REVOKE`, no `DERIVE`. Operations require a
  live endpoint capability owned by the calling CSpace (forked CSpace copies
  are rejected) and map control page RW / data pages RW producer, R-only
  consumer.
- **Lifetime and revocation** (`src/ipc_ring.c`): creating a ring pins its
  pages once and mints both endpoint capabilities atomically (rollback on
  failure); closing/destroying a capability, `SYS_CAP_REVOKE`/`SYS_CAP_DELETE`,
  or whole-CSpace teardown on task death/service exit unmaps that end's window,
  publishes a peer-closed EOF flag, and frees the pages only when both ends are
  closed. MMU/phys mapping runs outside the ring lock (with in-flight mapping
  pinned), matching the shared-buffer lock discipline.
- **Syscalls 82–88**: `SYS_IPC_RING_CREATE/MAP/UNMAP/INFO/NOTIFY/WAIT/DESTROY`,
  user stubs + declarations, and a manual `ringdemo` program (`user/ringdemo.c`)
  that maps both endpoints, exchanges payloads directly through shared memory,
  exercises the doorbell/wait path, verifies peer-close EOF, and tears down.
  `SYS_IPC_RING_WAIT` blocks through the scheduler wait generation on
  `IPC_RING_AGAIN`, so a notify or peer close cannot lose a wakeup.
- **Initrd capacity**: raised `INITRD_MAX_FILES` from 24 to 48 — adding
  `ringdemo.elf` exposed that the old cap silently truncated the sorted initrd
  list before `vfsd.elf` (and `wc`/`wget`/`whoami`), causing a boot panic.
- **Host validation**: `tests/ipc_ring_test.c` (200 checks) covers the
  capability gate, bounds/overflow, cross-CSpace isolation, mapping
  protections, SPSC protocol fill/drain/wrap, doorbell/wait readiness and
  `ECLOSED`/`EPROTO`, revoke/delete/purge teardown with page accounting, a
  4-thread create/map/destroy stress, and a two-thread 5000-message zero-copy
  stream; libFuzzer mode checks accounting invariants after every random step.
  `make host-test` passes 1227 checks (0 fail); kernel build is clean and smoke
  passes. Cross-task capability transfer/delegation of a ring endpoint is
  documented as deferred next work (`docs/ipc-ring-audit.md`).

### 2026-12-15 — TrueType fonts (JetBrains Mono via stb_truetype)

The bitmap 8×16 font (with 8px-constrained glyphs) is replaced by real
TrueType rendering everywhere the GUI draws text — window titles, start menu,
ksh terminal, editor, desktop labels, file list, personalize, about. This is
the largest single visual step toward a "modern OS" look: proper vector
glyphs, real Cyrillic, correct letterforms instead of pixel fonts.

stb_truetype (public domain, v1.28) is vendored and JetBrains Mono Regular
(OFL) is embedded as a byte array (scripts/mkttf.py, generated into
build/font_jbm.c). The kernel has no libc/libm, so stb's memcpy/memset/strlen
and float functions are redirected to local shims in src/ttf.c; the rasterizer
only needs sqrt/fabs/floor/ceil/fmod (hardware fsqrt/fabs/frintm/frintp or a
tiny fmod), while pow/cos/sin/acos feed only the unused stroker (simple
approximations, still linked). sqrtf is defined with a single inline `fsqrt`
because clang lowers `__builtin_sqrtf` to a libm call on this target.

ttf.c is compiled like fb.c — without -mgeneral-regs-only — since stb uses
float math; FP is confined to GUI task context (CPACR_EL1.FPEN on, FP state
saved at context switch). A 64KB bump arena is reset per glyph (stb balances
its allocations within one rasterization), so no full allocator is needed.

The normal text advance is kept at FB_GLYPH_W (8 logical = 16 physical) by
deriving the scale from the font's measured advance, so the existing
`n * FB_GLYPH_W` layout math stays exact; FB_GLYPH_H/FB_LINE_H bump 16→18 so
TrueType ascenders/descenders fit. fb.c routes the public text functions to
ttf.c when available (host tests keep the bitmap font via -DFB_HOST_TEST);
fb_blend_glyph_phys_px blits physical-resolution glyph alpha with the exact
mix_u32 alpha blend and respects the clip/dirty rect.

Validated: clean build (no warnings), host tests 638 PASS/0 FAIL, smoke OK x3
(boot log confirms "[ttf] JetBrains Mono OK"), font metrics verified on host
(advance exactly 16px physical, glyph boxes fit the 36px line).

### 2026-12-15 — Ease-out window open reveal (CNTPCT-timed curtain)

Windows appeared instantly. They now "curtain" down from the title bar to full
height over 200ms with an ease-out cubic, timed by CNTPCT_EL0 wall-clock
(`now_ms`) — independent of the 60Hz GUI timer, integer math only. The reveal
is a clip (`fb_push_clip`/`fb_pop_clip`, balanced; the clip stack depth is 8
and content drawing uses at most 1 level, so no overflow/desync) applied in
`wm_draw_all` per animating window; `wm_animating()` drives a per-frame
redraw. `wm_show(1)` starts it; windows shown long ago (e.g. at boot, where
boot > 200ms) draw at full height immediately.

Validated: clean build, host tests 638 PASS/0 FAIL, smoke OK x3.

### 2026-12-15 — Ease-out start-menu slide (CNTPCT-timed) + 8px design grid

The start menu appeared and vanished instantly, which felt static and dated.
It now slides up from the dock with an ease-out cubic animation timed by the
ARM64 architectural counter (CNTPCT_EL0 via `now_ms()`), not by frame count —
so the animation speed is independent of the 60Hz GUI timer (the plan's
"no FPS binding" requirement). Duration 180ms, fast start, soft landing,
computed entirely in integer math (`-mgeneral-regs-only` kernel, no floating
point). `startmenu_animating()` drives a per-frame redraw in `gui_frame` so
the slide is visible even without input; the existing NEON alpha-blend draws
the menu's soft shadow.

Design grid (point 3b): window corner radius 8→12, titlebar 28→32 (8px grid),
start-menu header 28→32, title-bar corner 6→8 — rounder, more modern chrome.

Validated: clean build, host tests 638 PASS/0 FAIL, smoke OK x2.

### 2026-12-15 — SIMD alpha-blend (exact NEON constant-alpha run blend)

`fb_blend_rect` — the semi-transparent panel/overlay path (backdrop tint,
start-menu shadow, separators, highlight lines) — was still a scalar per-pixel
blend after the NEON fill/copy. It now uses a NEON constant-alpha run blend
(`fb_blend_run_neon`) that processes 2 pixels (8 channels) per iteration.

The blend is bit-exact with `mix_u32`: per R/G/B channel
`out = (c*a + d*(255-a))/255`, with the alpha byte forced to 0xFF (mix_u32
never blends alpha). The division by 255 uses the exact magic
`(num * 0x8081) >> 23`, valid for `num <= 130050` (the maximum `c*a + d*inv`,
whose product with 0x8081 is 4,278,258,850 < 2^32). A scalar tail handles the
odd final pixel, and a scalar fallback is kept for non-AArch64 host builds.

`fb_test` gained a bit-exactness check that blends boundary channel/alpha/dst
values (0/1/2/126/127/128/253/254/255) for each of R/G/B and verifies the
result and the forced 0xFF alpha — the existing fuzz storm only checked bounds,
so an off-by-one in the NEON `/255` would otherwise slip through.

Validated: clean build, host tests 638 PASS/0 FAIL, smoke OK x2.

### 2026-12-15 — NEON/SIMD foundation: enable FP, SIMD pixel fill/copy

The kernel and userland were both compiled `-mgeneral-regs-only` with no
`CPACR_EL1` setup, so AArch64 NEON was entirely unavailable at EL1 and EL0.
That blocked SIMD-accelerated drawing — the prerequisite for smooth high
resolution rendering (FullHD / 2K) and for future fast glyph blending and
soft-shadow compositing.

`CPACR_EL1.FPEN` is now set on the boot CPU (`kernel_main`) and on every
secondary CPU (`smp_secondary_main`), enabling FP/SIMD at EL0 and EL1.
Because only the kernel uses NEON (and only in task context), the full FP
context (V0-V31 + FPCR + FPSR) is saved/restored at the single
context-switch point (`sched_yield_from_frame`) via `fp_save_state` /
`fp_restore_state` (`src/fp.S`), stored per-task in `task_t.fp_state`.
Userland stays `-mgeneral-regs-only` and never touches FP, so no per-exception
FP save is needed. `src/fb.c` is the only kernel TU compiled with SIMD enabled
(Makefile: `SIMD_CFLAGS`), with auto-vectorization off so only the explicit
NEON primitives use FP.

`fb_fill_rect` (solid fill) and `fb_blit_pixels` (backing-store drag blit) now
use 128-bit NEON stores/loads (`fb_fill_run_neon` / `fb_copy_run_neon`),
processing 8 pixels per iteration with a scalar tail. The results are
bit-identical to the scalar loops; a scalar fallback is kept for non-AArch64
host builds.

Validated: clean build, host tests 637 PASS/0 FAIL, smoke OK x3 (boot, all
four EL0 drivers, drvcrash).

### 2026-12-15 — Responsive GUI: asynchronous GPU flush (remove busy-wait)

The GUI task flushed the framebuffer by posting a request to the EL0 gpud
driver and then busy-waiting (up to 20M iterations, IRQs masked) for gpud to
complete the virtio-gpu transfer. gpud is a separate task that yields when
idle, so it only picks up a request on its next scheduler tick — meaning every
GUI frame (mouse move, window drag) could stall for most of a frame period, and
if gui_task and gpud landed on the same CPU the wait could block gpud entirely.
That serialized the GUI with the GPU and made the cursor and window dragging
feel laggy.

`gpu_submit_flush` is now asynchronous: it posts the flush rectangle and returns
immediately. The ring is a single synchronous slot, so if gpud is still busy
(`resp_idx != req_idx`) the kernel keeps the dirty region pending and retries
next frame; the region coalesces, so the eventual flush always presents the
latest framebuffer content. `fb_flush_dirty` drops only the rects that were
actually posted and retains the rest. The GUI task never blocks on the GPU, so
mouse moves and window drags stay smooth; the GPU presents a frame or two behind
the CPU, which is invisible in practice.

Validated: clean build, host tests 637 PASS/0 FAIL, smoke OK x3.

### 2026-12-15 — Window manager bug fixes (focus, z-order, dock hit-testing)

- Focus was lost after closing or minimizing the focused window: `wm_show(close,
  0)` and `wm_minimize` cleared focus without handing it to a remaining window,
  so `wm_focused()` returned NULL and keyboard input was dropped until the user
  clicked again. Add `wm_focus_top()` (focuses the topmost visible, non-minimized
  window without moving it in z-order or un-minimizing anything) and call it from
  the close, minimize, and editor-keyboard-close paths.
- The minimize handler auto-raised the KSH window, which un-minimized it even if
  the user had deliberately minimized it. Replaced with `wm_focus_top()`.
- The dock is drawn *below* windows (in `draw_desktop`), but the click handler
  tested `dock_hit` before the window body, so a window overlapping the dock was
  unclickable in the overlap area (clicks triggered the dock cell instead).
  Reordered the handler so titlebar/content/body hits win, then dock, then
  desktop.
- Dragging a maximized window was allowed (the drag clamp pins it horizontally
  but lets it drift vertically), leaving a "maximized" window displaced from the
  top. Titlebar clicks on a maximized window now just raise/focus it (no drag),
  and the drag backing store is not captured.

### 2026-12-15 — Smooth backing-store window drag (BKOS userland)

- Replace the per-mouse-move full window re-render with a backing-store drag:
  when a titlebar drag starts the window's rendered appearance (frame + content
  at physical framebuffer resolution) is captured once into a size-capped
  contiguous buffer, then each mouse-move redraws only the scene over the
  old/new union **without** the dragged window's content (its frame and soft
  shadow are cheap fills and still follow it), blits the cached appearance to
  the new position, and re-draws the cursor. The expensive terminal glyph
  re-render that ran on every move — the main jank source — is gone.
- Mechanics: `drag_capture_store()` (phys_alloc_pages, capped at 16 MB; falls
  back to the old full-union redraw for off-screen or oversized windows),
  `drag_release_store()` (frees on mouse-up), `drag_scene_redraw()` (union
  redraw). `redraw_damage()` gains a `g_suspend_cursor` flag so the drag loop
  controls the cursor itself; `wm_draw_all()` gains `wm_set_skip_content()` so
  the dragged window's content is skipped during the scene redraw. New
  `fb_blit_pixels()` is a clip-safe raw blit (unlike `fb_put_pixels`, which
  refuses out-of-bounds writes and would drop the window at the screen edge).
- Headless validation: a kernel-side selftest captured the KSH window's 6 MB
  store and moved it 5× through the backing-store path with no crash and the
  kernel responsive afterwards.

### 2026-12-15 — Per-driver crash/reincarnation gate (EL0 drivers)

- Give every EL0 driver a supervisor crash-test hook: `netd`, `blkd`, `inputd`
  and `gpud` each carry a `crash_req` word in their shared ring/control block;
  when the kernel sets it the driver self-faults on its next loop iteration
  (same unmapped-address fault the `uartd` pilot uses). The kernel-side
  `*_crash_test()` setters (`vnet_crash_test`, `blkd_crash_test`,
  `inputd_crash_test`, `gpud_crash_test`) write it under the ring lock with a
  cache clean, and each driver resets it to 0 when it initializes a fresh ring
  (so a reincarnated instance never inherits a stale crash request from a
  reused sbuf page).
- Add a `drvcrash` user program that proves the full cycle per driver: the
  smoke harness runs it as the final boot step (after the guest security test
  and SMP stress, which must finish first because the guest test uses blkd).
  It arms netd/blkd/inputd/gpud to self-fault at once through
  `SYS_DRV_CRASH_ARM` (77), then polls `SYS_DRV_CRASH_POLL` (78) until each has
  been reincarnated by the Reincarnation Supervisor with an advanced instance
  generation and a freshly registered ring. Because a restarted driver must
  re-fetch its write-once control block, re-map the BAR and re-allocate +
  re-register a fresh ring, reaching "ready" again is a runtime proof it was
  re-granted exactly the bounded authority it needs (no escalation is asserted
  separately by the host svc-reincarnate tests). Arming from user space after
  boot is deterministic: it can never race bkfs_init (blkd) or the boot-time
  network pings (netd), unlike a boot-time kernel task.
- Smoke gates: `BRAINIX_DRV_CRASH_OK` (`_FAIL` = hard exit 16) now requires all
  four drivers to survive a deliberate fault and be reincarnated (gen 2) with
  unchanged authority, alongside the existing `uartd` pilot.

### 2026-12-15 — Remaining EL0 driver ports + runtime CSpace validation gate

- Port the virtio-input devices (keyboard + tablet) to a supervised EL0 driver
  (`inputd`): the kernel probes both BARs and mints a bounded `CAP_TYPE_MMIO`
  over each; `inputd` translates raw events (layout/modifiers, absolute
  position + buttons) and posts them to an `inputd_ring_t` event channel the
  GUI drains each frame. New `cap_find_n`/`SYS_CAP_FIND_N` (72) lets a driver
  address several capabilities of one type; `SYS_INPUT_CTRL_GET`/`RING_REGISTER`
  (73/74) mirror the blkd ctrl/ring pattern. The old in-kernel `kbd.c`/`mouse.c`
  are removed; `src/input.c` exposes the same `kbd_*`/`mouse_*` API backed by
  the ring.
- Port the virtio-gpu device to a supervised EL0 driver (`gpud`): the kernel
  keeps owning the framebuffer (allocated once at boot) and hands `gpud` its
  physical base + geometry in a write-once `gpud_ctrl_t`; `gpud` maps the BAR,
  attaches the fb as the scanout backing, and services flush rectangles the GUI
  posts to a `gpud_ring_t`. `SYS_GPU_CTRL_GET`/`RING_REGISTER` (75/76). Because
  the framebuffer stays kernel-owned, only the flush ring swaps on
  reincarnation.
- Add a runtime CSpace/revocation validation gate (`user/captest.c`): the kernel
  mints a `CAP_TYPE_SERVICE` capability into captest, which derives an
  attenuated child, proves derivation cannot escalate, revokes a subtree
  (cascade) and verifies generation-tagged handles go stale — the user-visible
  half of the CSpace gates (the host cap tests cover the model in depth).
  `SYS_CAP_FIND/DERIVE/REVOKE/DELETE/RIGHTS` (44-47, 66) are now exercised end
  to end in the live kernel.
- Smoke gates: `BRAINIX_CAP_VALIDATION_OK`, `BRAINIX_INPUTD_RUNNING`,
  `BRAINIX_GPUD_RUNNING` and `BRAINIX_GPUD_FLUSH_OK` (a first successful
  framebuffer transfer, not just registration).

### 2026-12-15 — EL0 driver framework + uartd pilot (capability-routed MMIO/IRQ)

- Add the user-space driver framework a device driver in EL0 needs:
  `SYS_DEV_MAP`/`SYS_DEV_UNMAP` (61/62) map a bounded `CAP_TYPE_MMIO` window
  into the driver's address space with device-memory attributes via
  `mmu_map_user_device` (no physical-allocator W^X tracking for non-RAM device
  pages); `SYS_DEV_IRQ_REGISTER`/`SYS_DEV_IRQ_COUNT` (63/64) let a driver that
  holds the device MMIO capability register as the device IRQ handler, with the
  kernel bumping its per-task counter from the IRQ path (spinlock-guarded so an
  interrupt never touches a dying task); `SYS_SERVICE_GEN` (65) distinguishes a
  first start from a supervisor restart; `SYS_CAP_FIND` (66) discovers the
  device capability; `SYS_DEV_LOG` (67) writes a driver log line straight to the
  UART, gated on the UART MMIO capability (so a marker is never dropped by a
  full console-out queue).
- Port the PL011 UART to an EL0 supervised driver (`uartd`): it maps the UART
  window through its MMIO capability, registers for the UART IRQ, and is a
  managed service with bounded authority (one `CAP_TYPE_MMIO` window, READ|WRITE).
- Validate the pilot in the smoke harness (`-smp 4`): the first `uartd`
  instance runs, faults once on the first UART interrupt (the kernel survives —
  fault isolation), and the Reincarnation Supervisor restarts it with exactly
  the same bounded MMIO authority (`[svc] exit uartd pending_restart` →
  `[svc] restart uartd` → `BRAINIX_DEVDRIVER_RESTARTED`), after which the
  restarted driver observes device interrupts through its capability-gated
  mapping. `SMOKE_OK` now asserts the full run/crash/restart cycle.

### 2026-12-14 — IPC/VFS descriptor capability binding (cascade revocation)

- Bind IPC endpoints and VFS descriptors to capability tokens in the owning
  task's CSpace: every IPC endpoint (`task_install_ipc_endpoint`,
  `task_adopt_ipc_endpoint_at`, `ipc_pair`) and VFS descriptor (`sys_open`,
  `sys_vfs_fd`, the endpoint/file receive path) is minted a
  `CAP_TYPE_IPC_END` or `CAP_TYPE_VFS_NODE` token by `task_fd_mint_token()`.
- Add the descriptor gate (`cap_descriptor_authorized`): an IPC/VFS operation
  requires its token to be live, the same generation that was minted, of the
  matching type/resource, and to grant the required right. Because the token
  generation is captured at mint and checked on every use, a descriptor whose
  token was revoked and whose slot was reused is denied even if the new
  occupant happens to match — no stale descriptor can be confused with a new
  grant. A revoked token (single `cap_revoke`, resource-scoped
  `cap_revoke_descriptors`, or a whole-CSpace `cap_revoke_all` on service
  teardown) makes the bound descriptor fail closed immediately.
- Gate every IPC/VFS operation through the token: IPC send/receive/map,
  endpoint/file/VFS transfers, VFS proxy read/write requests, and BKFS/initrd
  read/write all check the mapped capability right (SEND->WRITE,
  RECEIVE/MAP->READ, DELEGATE->DELEGATE, FD_RIGHT_*->READ/WRITE/DELEGATE);
  `sys_fd_restrict` re-mints the token so restricting the fd rights narrows the
  capability too. Descriptor tokens carry no DERIVE (leaf), so they cannot be
  used to escalate rights.
- `fork` gives the child an independent token copy at the same slot index
  (cleared during the fd clone so a retain-failure rollback cannot revoke a
  token the child does not yet own), and `dup2` mints a fresh token per
  duplicate so closing one fd cannot revoke the token the other uses.
- Audit findings fixed: a `dup2` aliasing bug where the duplicate's token mint
  revoked the source fd's token, a capability leak when an IPC fd transitioned
  to a VFS proxy without revoking its old token, and a dangling-descriptor
  confusion where a stale fd could be re-authorized if its token slot was
  reused by a same-type/resource token (hardened with a generation check).
  Rights bypass, UAF/dangling references, overflow/bounds, SMP races and
  leaks are covered.
- Host fuzzing: `cap-descriptor-stress` (deterministic regressions plus an
  8-thread concurrent stress matched against a reference model) and libFuzzer
  `cap-descriptor-fuzz` (5,000,000 runs, 0 crashes/leaks) pass; `make host-test`
  passes 391 checks.

### 2026-12-14 — Service reincarnation supervisor (bounded authority + cascade revocation)

- Add a service reincarnation supervisor: a service is registered with an
  immutable bounded-authority template (the exact capabilities and IPC endpoint
  bindings it may hold). When a service task dies its whole CSpace is
  cascade-revoked (`cap_revoke_all`), so no stale capability outlives it, and a
  fresh instance is granted exactly the registered authority
  (`cap_mint_template`) — never more. Restart is therefore non-escalating and a
  crash cannot leave stale authority behind.
- Add the `svc_inst_*` bookkeeping layer: instance tracking by task id (a stale
  or duplicate death report is ignored), a restart budget that bounds a crash
  loop, and an atomic restart claim so concurrent CPUs cannot double-restart a
  service. Hook the supervisor into the scheduler (`service_on_task_exit` on
  task death, `service_poll` from the idle loop) and register the console and
  VFS services with their bounded authority at boot.
- Audit findings fixed: a resource leak where a freshly-allocated IPC channel
  was not released if endpoint installation failed, and a harness-caught empty
  template that was rejected instead of being a valid empty authority. Bounded
  authority, cascade revocation, no escalation, no UAF/dangling, overflow and
  bounds, and SMP/IPC lock-order paths are covered.
- Host fuzzing: `svc-reincarnate-stress` (deterministic regressions plus an
  8-thread concurrent stress) and libFuzzer `svc-reincarnate-fuzz`
  (5,000,000 runs, 0 crashes/leaks) pass; `make host-test` passes 391 checks.

### 2026-12-14 — Crypto Vault: isolated, capability-controlled key service

- Add an isolated kernel key store and crypto engine (`src/cryptovault.c`,
  `src/cryptovault.h`): ChaCha20 (RFC 8439) and HMAC-SHA256 (reusing
  `src/sha256.c`), with keys held only in kernel memory and never exported to
  user space. Keys are generated from an injected entropy source
  (`random_u64`/`random_init` at boot, a deterministic PRNG in the harness).
- Gate every operation on a `CAP_TYPE_CRYPTO_KEY` capability in the calling
  task's CSpace: MAC/ENCRYPT need WRITE, VERIFY/DECRYPT need READ, DESTROY
  needs REVOKE, and the gate also verifies the minted generation and the owner
  CSpace (`owner_cspace`/`owner_index`/`owner_gen`), so a stale or forked
  capability is rejected. Add syscalls `SYS_CRYPTO_GEN/MAC/VERIFY/ENCRYPT/
  DECRYPT/DESTROY` (49–54) with bound-checked fixed kernel buffers.
- Cascade-purge key material on revoke and restart: `crypto_vault_purge_slot`
  on `SYS_CAP_REVOKE`/`SYS_CAP_DELETE` and `crypto_vault_purge_cspace` on
  service teardown (`svc_inst_on_exit` after `cap_revoke_all`) and task death
  (`task_destroy`), so a revoked or restarted service never leaves key material
  behind. A single global vault lock keeps the lock order acyclic with the
  CSpace lock.
- Audit findings fixed: a stale capability could wipe a *different* live key
  that reused its slot (`crypto_vault_purge_slot` now verifies the full
  handle); a key-material stack leak in the SHA-256 message schedule
  (`compress` now zeroes `w[64]`); a generate reserve/commit window that could
  leave material behind a live capability; and a key+capability leak on an
  undeliverable `SYS_CRYPTO_GEN` handle.
- Host fuzzing: `crypto-vault-stress` (98 deterministic checks, RFC 8439/4231
  vectors, rights/owner/stale gates, cross-CSpace fork-copy isolation, purge
  cascade, bounds, vault-full, reference crosscheck, 8-thread stress) and
  libFuzzer `crypto-vault-fuzz` (5,000,000+ runs, 0 crashes/leaks) pass;
  `make host-test` passes 531 checks.

### 2026-12-14 — Capability-gated device resource access (MMIO/DMA)

- Add bounded device-resource capabilities (`CAP_TYPE_MMIO`, `CAP_TYPE_DMA_BUF`)
  that carry the resource length (`range_len`) in addition to the physical base
  and rights, minted by the kernel through `cspace_insert_ranged()`; derivation
  copies the range and never widens the rights.
- Add the MMIO/DMA capability gate (`cap_resource_access`): an access is granted
  only if the calling task holds a live MMIO/DMA capability that grants the
  requested read/write right and whose bounded range covers the requested byte
  range (overflow-safe bounds check); it returns the authorized physical
  address. This is the capability-controlled boundary a user-space driver uses
  to touch device memory, so a driver cannot access bytes outside its grant or
  with rights it does not hold.
- Add the `dev_access` syscall that runs the gate against the calling task's own
  CSpace (syscall authorization through CSpace), rejecting out-of-range indexes
  and non-READ/WRITE rights on the full width, and `task_grant_device_cap()` for
  the kernel to hand a driver task its device resources.
- Audit findings fixed: a denial-sentinel collision where a valid access to
  physical address `UINT64_MAX` was indistinguishable from a denial, and an
  out-of-bounds seed read in the fuzz harness. Bounds, overflow, rights, and
  dead/revoked-capability paths are covered.
- Host fuzzing: `cap-resource-stress` (deterministic regressions plus an
  8-thread concurrent stress matched against a reference model) and libFuzzer
  `cap-resource-fuzz` (5,000,000 runs, 0 crashes/leaks) pass; `make host-test`
  passes 335 checks.

### 2026-12-14 — Capability CSpace model, attenuation, and cascade revocation

- Implement a strict capability model with per-task CSpace tables
  (`include/cap.h`, `src/cap.c`): capabilities carry a rights bitmask and
  inheritance-tree links; minting is kernel-only, derivation is strictly
  attenuating (a derived capability never widens the parent's rights), and
  revoking a capability cascades to every capability derived from it.
- Add generation-tagged slots so a stale capability handle taken before a
  revoke never matches after the slot is reused (use-after-revoke safety), and
  a single-capability delete that reparents descendants so no capability is
  orphaned.
- Wire the CSpace into the task lifecycle: every task is created with a CSpace
  bootstrapped with a root authority capability, `fork` deep-copies it into an
  independent CSpace, and task teardown frees it.
- Add a capability syscall family (`cap_derive`/`cap_revoke`/`cap_delete`/
  `cap_rights`) operating on the calling task's CSpace, making the capability
  model the access authority instead of the classical `uid == 0` bypass.
- Audit findings fixed: a CSpace leak on a task-create failure path and silent
  64-to-32-bit truncation of a user-supplied rights value. The lock-order graph
  stays acyclic (the CSpace lock is a leaf lock) and the concurrent stress
  passes.
- Host fuzzing: `cap-cspace-stress` (deterministic regressions plus an 8-thread
  concurrent stress) and libFuzzer `cap-cspace-fuzz` (5,000,000 runs, 0
  crashes/leaks) pass; `make host-test` passes 301 checks.

### 2026-12-13 — SMP wake-chain audit and host fuzzing

- Serialize `uart_drain_rx()` under `uart_rx_lock` and drain the UART RX FIFO
  plus wake blocked tasks from the timer IRQ on every CPU (not just CPU0),
  removing the single point of failure where a busy or masked CPU0 could
  strand console-in on a received byte.
- Clear a stale deferred `resched_pending` when `sched_yield_from_frame`
  switches tasks, so a reschedule IPI deferred during a syscall no longer
  causes a spurious yield on the next SVC exit.
- Add a cross-CPU wake/block/IPI race harness (`tests/smp_wake_race.c`,
  `make smp-wake-race`/`smp-wake-fuzz`) covering deferred reschedule delivery,
  generation rewind across CPUs, and a concurrent 4-CPU stress.
- Run the expanded host-fuzzing suite: the cross-CPU race model, scheduler
  stress, and IPC wake regressions pass under ASan/UBSan, libFuzzer reports
  0 crashes across 5M runs, and `make host-test` passes 254 checks.
- Residual risk: the remaining `make smoke` hang may stem from a timing race
  the host model cannot reproduce; confirming it on real multi-core QEMU
  remains the gate before APs may schedule tasks.

### 2026-12-01 — SMP synchronization preview and release schedule

- Replace lazy UI-credential initialization with static initialization to
  remove a shared-state race.
- Add concurrent host regressions for scheduler ownership and task exit, BKFS
  transactions, IPC FIFO traffic, and UI credentials.
- Keep secondary CPUs parked: host concurrency tests and QEMU multi-CPU boot
  do not yet validate task execution on APs, so SMP remains unfinished.
- Publish a sequential six-stage planning window: finish SMP first; target
  capability security and user-space drivers for January 2027; then target
  reincarnation, Crypto Vault, and zero-copy for late January through February.
  These estimates depend on validation and may change.
- Move the update previously planned for December 4–5, 2026 to January 2027;
  completion of all six stages may extend to approximately February 2027.
- License the root repository under MIT. The nested `BrainixKernel/` directory
  retains its separate license.

### 2026-11-01 — IPC, shared pages, and user-space console services

- Added paired bidirectional IPC endpoints with bounded FIFO message queues,
  explicit `EAGAIN` when a queue is full or empty, and EOF after peer closure.
- Added register-ABI system calls for creating endpoint pairs, sending messages,
  receiving messages, and mapping an endpoint's zeroed 4 KiB shared page.
  Endpoint descriptors retain/release channel references across `fork`,
  `dup2`, `close`, and task teardown.
- Added endpoint rights for send, receive, shared-page mapping, and delegation.
  Endpoint transfers carry an explicitly selected subset of rights, and the
  kernel rejects unauthorized operations and rights escalation. Added
  `ipc_pair_rights` so services can create endpoints with explicit rights
  policies instead of starting from full-authority descriptors.
- Added explicit read/write rights to opened initrd and BKFS descriptors.
  `fd_restrict` only permits attenuation, and `dup2`/`fork` preserve reduced
  rights; guest tests check denied reads/writes and reject rights restoration.
- Added IPC transfer for read-only initrd file capabilities. Delegation carries
  the file offset and a non-escalating rights subset; ordinary and endpoint
  receive APIs cannot consume file-bearing messages, and invalid output pointers
  leave the queued capability intact. BKFS descriptors now transfer with
  selected rights and offsets; open descriptors and queued transfers pin inodes,
  so deletion and formatting fail with `EBUSY` until all references are gone.
- Added an experimental user-space VFS open broker. Ordinary userland `open`
  sends a path and flags over IPC with a per-file endpoint; `vfsd.elf` opens
  files using a role-restricted kernel backend and services userland `read` and
  `write` requests over that endpoint. Guest tests cover initrd/BKFS I/O,
  permission failures, and backend isolation; filesystem storage remains
  kernel-backed.
- Added kernel-tracked read/write rights to VFS proxy descriptors. Rights can
  only be attenuated; the kernel validates RPC requests even when sent through
  the raw IPC API, and `dup2`, `fork`, and `exec` preserve the reduced rights.
- Shared mappings carry an explicit software PTE bit and stay writable across
  COW fork. Mapping and address-space teardown update physical-page references;
  closing endpoints releases the channel's owner reference without invalidating
  existing mappings.
- User-memory faults do not consume queued messages; host and guest tests cover
  queue bounds, FIFO order, forked endpoint exchange, shared aliases, and failed
  user copies.
- COW faults during validated kernel-to-user copies are resolved for the active
  task, allowing IPC receives into forked user buffers.
- Added `console.elf` input/output user tasks with a kernel-created IPC endpoint
  pair. UART input is forwarded to the shell and shell output is relayed to the
  UART; the shell continues to use its ordinary stdin/stdout descriptors.
  Console tasks receive least-authority endpoint rights, and verify forbidden
  receive/send, mapping, and delegation operations fail during startup.
- Added blocking IPC send/receive calls. Blocked syscalls retry after IPC state
  changes; queue sends wake receivers, queue consumption wakes senders, and
  closing endpoints wakes waiters. Terminal reads/writes and the console
  services use these wakeups instead of polling.
- Split console input and output into separate user tasks so the input service
  can wait for UART interrupts while the output service blocks on IPC.
- Added explicit IPC endpoint delegation with messages. The sender retains its
  descriptor, the receiver adopts a new fd, and ordinary receive preserves a
  queued capability rather than silently discarding it.
- Kept UART MMIO, interrupt handling, and receive buffering in the kernel HAL.
  The console service owns routing, but does not directly drive UART hardware.
- The headless QEMU smoke test now requires the console-server ready marker and
  verifies the shell's test command through the routed input/output path.
- Host regression tests, the kernel build, and the headless QEMU smoke test pass.
- Broader capability authorization and moving the physical UART driver to
  user-space remain future work.

### 2026-11-01 — syscall, memory, and packet-input hardening

- Made UART reads transactional on copy-out failure and completed `brk` growth
  rollback and shrink-time unmapping.
- Tracked writable and executable user mappings per physical page. Conflicting
  W/X aliases are rejected across address spaces; unmapping, COW transitions,
  cloning, and teardown update those claims. Failed user mappings roll back
  intermediate tables, and unmapping prunes empty table pages. The privileged
  kernel direct map remains writable, while SCTLR.WXN prevents EL1 execution
  through writable mappings; kernel aliases are not exposed as user mappings.
- Rejected malformed IPv4 lengths, unsupported fragments, invalid ICMP
  payload lengths, and invalid TCP header offsets rather than trusting Ethernet
  padding or clamping packet lengths to received frame size.
- Added ASID exhaustion/reuse checks, eager-clone failure and permission
  regressions, and sanitizer-backed malformed packet corpus tests to
  `make host-test`.
- Pinned both interactive and headless QEMU configurations to one CPU. The
  kernel remains single-core: global state and interrupt paths are not
  synchronized for SMP, and multi-core boot stays disabled pending a complete
  lock-order design and race validation.

### 2026-11-04 — VirtIO network receive validation

- Bounded VirtIO RX used-ring advancement and validated descriptor IDs,
  in-flight ownership, duplicate completions, and device-reported DMA lengths
  before accessing receive buffers.
- Dropped empty or oversized Ethernet frames and undersized caller buffers
  without truncating packets; safely recycled valid descriptors. Invalid
  queue completions disable RX instead of silently consuming buffers.
- Added host regression coverage for used-index wraparound and malformed
  completion metadata. These tests exercise validation logic, not faulty
  physical devices or SMP behavior.

### 2026-11-04 — VirtIO block completion validation

- Validated one-at-a-time used-ring advancement, descriptor-chain ID, device
  status, and reported writable-buffer length before accepting block I/O.
- Reject null buffers and sectors beyond device capacity; disable a device
  after a timeout or malformed completion so later requests cannot reuse
  buffers while an earlier DMA may still be active.
- Added host cases for index wraparound, valid I/O errors, and malformed
  completion metadata. The tests cover the pure validation policy; hardware
  timeout and fault injection are not yet available.

### 2026-11-04 — VirtIO GPU queue and geometry validation

- Validate single-command control-queue completions, used-ring IDs, and
  response lengths. Timeouts or malformed completions disable the GPU queue
  rather than reusing buffers while a device may still access them.
- Check framebuffer dimension arithmetic before allocating backing pages, and
  clip rectangle coordinates using widened signed arithmetic.
- Add host tests for completion metadata and framebuffer layout boundaries.
  They do not emulate a faulty GPU or test DMA cancellation.

### 2026-11-04 — syscall authorization matrix and console capability check

- Document the authorization rule for every implemented syscall and the
  kernel resources it reaches in `SYSCALL-AUTHORIZATION.md`.
- Bind user-task stdin/stdout routing to the explicit console IPC endpoint
  rights inherited through the task's descriptor table. A user task without
  the endpoint can no longer consume global console input or write through
  the console syscall path.
- Clear kernel-assigned console-server and VFS-backend roles on `fork` and
  `exec`; window output context is retained, but it no longer bypasses stdin
  authorization.
- Add a QEMU user-space regression that closes the inherited console endpoint
  in a child and verifies both stdin and stdout are denied.

### 2026-12-01 — staged SMP secondary-CPU bring-up

- Parse the QEMU device tree's PSCI conduit and CPU affinity IDs, then start
  secondary CPUs with PSCI `CPU_ON`.
- Each secondary CPU uses its own early stack, publishes an atomic parked
  state, and waits without touching scheduler or device state.
- The UART SPI is explicitly routed to the boot CPU while interrupt handling
  remains single-core.
- QEMU graphical and smoke configurations boot with four CPUs; the smoke test
  requires all four CPUs to reach the parked state. Parallel task scheduling
  is intentionally not enabled in this first SMP milestone.

## Build and run

### Requirements

The documented development environment is macOS on Apple Silicon. Linux can
also be used for cross-compilation and headless tests.

Install the required tools on macOS:

```sh
brew install qemu llvm lld python
python3 -m pip install pillow
```

The build uses Clang, LLD, `llvm-objcopy`, Python 3, Pillow, and Make.
`qemu-system-aarch64` is required to run the virtual machine.

### Build

```sh
git clone https://github.com/Bindo-Lenzini/BrainixKernel.git
cd BrainixKernel
make
```

The build produces:

- `build/kernel.elf` — linked kernel ELF image.
- `build/kernel.bin` — raw kernel image for QEMU.

If `llvm-objcopy` is not at the Makefile's default Homebrew path, specify it:

```sh
make OBJCOPY=llvm-objcopy
```

### Run the graphical VM

```sh
make run
```

The default guest memory is 2 GiB. The display backend defaults to Cocoa on
macOS and GTK on Linux; override `QEMU_DISPLAY` if your QEMU build uses another
backend. `QEMU_RAM` can lower the guest memory requirement on smaller devices.

### Windows (WSL2)

Use Ubuntu in WSL2 rather than native Windows shells. In an elevated
PowerShell, install WSL and Ubuntu, then restart if Windows requests it:

```powershell
wsl --install -d Ubuntu
```

In the Ubuntu terminal, install the compiler, Python image dependency, and
QEMU system emulator:

```sh
sudo apt update
sudo apt install build-essential clang lld llvm make git python3 python3-pil \
    qemu-system-arm qemu-system-gui
git clone https://github.com/Bindo-Lenzini/BrainixKernel.git
cd BrainixKernel
make OBJCOPY=llvm-objcopy
```

On Windows 11 with WSLg, run the graphical VM with:

```sh
make run OBJCOPY=llvm-objcopy QEMU_DISPLAY=gtk,zoom-to-fit=on
```

Without WSLg, run the host tests and headless QEMU smoke test instead:

```sh
make host-test HOSTCC=cc
make smoke OBJCOPY=llvm-objcopy QEMU=qemu-system-aarch64
```

See Microsoft's
[official WSL installation guide](https://learn.microsoft.com/windows/wsl/install).

### Android (Termux + Termux:X11)

This route targets ARM64 Android devices running Android 7 or newer. Install
Termux from the [official F-Droid listing](https://f-droid.org/packages/com.termux/)
using the F-Droid client. Install the Termux:X11 app only from its
[official nightly releases](https://github.com/termux/termux-x11/releases/tag/nightly);
do not download APKs from mirrors or social-media links. Use the standard
`termux-x11-universal-release.apk`. The `sharedUid` variant is only compatible
with the GitHub-signed Termux build. Termux:X11 also requires its companion
package inside Termux.

In Termux, install the build tools and the QEMU X11 package:

```sh
pkg update
pkg upgrade
pkg install git clang lld llvm make python python-pillow x11-repo
pkg install qemu-system-aarch64
pkg install termux-x11-nightly
```

Clone the project into Termux's private home directory (not shared storage),
start the X server, and launch QEMU using SDL and a smaller guest memory size:

```sh
cd
git clone https://github.com/Bindo-Lenzini/BrainixKernel.git
cd BrainixKernel
termux-x11 :1 &
export DISPLAY=:1
make OBJCOPY=llvm-objcopy
make run OBJCOPY=llvm-objcopy \
    QEMU_DISPLAY=sdl,zoom-to-fit=on QEMU_RAM=1024M
```

The official download and setup sources are the [Termux project](https://github.com/termux/termux-app),
[Termux:X11 project](https://github.com/termux/termux-x11), and [Termux:X11
setup instructions](https://github.com/termux/termux-x11#setup-instructions).
The Windows and Android instructions are provided as starting points and have
not yet been validated on physical Windows or Android devices.

### Run headless tests

Install `qemu-system-aarch64` and the build dependencies, then run:

```sh
make host-test HOSTCC=cc
make smoke OBJCOPY=llvm-objcopy QEMU=qemu-system-aarch64
```

The smoke target uses a headless QEMU guest with 512 MiB of RAM and a disk
snapshot; guest disk writes are not persisted to `disk.img`.

`make clean` removes `build/`, `media.img`, and `net.pcap`. It keeps
`disk.img` and ELF files in `initrd/`, which may be tracked build inputs.

## Testing and CI

- **`make host-test`**
  - Concurrency: scheduler CPU ownership and exit races, concurrent BKFS
    transactions, UI-credential initialization, concurrent IPC FIFO traffic,
    and ASID allocation.
  - Memory and storage: COW and eager-clone rollback, W^X aliases, physical
    page allocation, BKFS permissions, and malformed block-pointer rejection.
  - IPC and networking: capability transfer, transactional TCP/pipe/UDP
    receives, VirtIO queue validation, and an ASan/UBSan malformed-packet
    corpus.
  - POSIX/musl ABI: errno/constant values, `stat`/`utsname`/`timespec` layout
    and offsets, clock/seek/getrandom helpers, `lseek` overflow/edge cases,
    `mmap` flag/protection/page-rounding validation, and signal
    numbers/flags/`sigset_t`/`sigaction` layout
    (`tests/posix_abi_test.c`, ASan/UBSan).
- **`make smoke`** boots QEMU and checks console IPC, kernel self-tests,
  credentials and filesystem permissions, capability transfer and endpoint
  delegation, shared mappings and COW, repeated `exec`/fork/wait cycles, and
  faulted-child teardown.
- **GitHub Actions** runs host tests, builds the kernel, and runs the headless
  QEMU smoke target.

Tests cover selected regression scenarios. They do not prove the absence of
bugs or vulnerabilities and do not replace broader testing or independent
review.

## Security status and limitations

Security is an active area of development, not a finished property of the
kernel. Current work includes targeted checks around user pointers, ELF
permissions, COW cloning, default task credentials, BKFS read/write permissions,
and bounded copying of syscall strings and `exec` argument vectors. Malformed,
unreadable, or unterminated argument vectors are rejected instead of silently
truncated. TCP receive data is removed from the stream queue only after the
user-buffer copy succeeds; pipe reads use the same peek/copy/consume ordering.
UART input is staged until its user-buffer copy succeeds.
UDP datagrams likewise remain queued until payload and requested source-address
copies succeed. Contiguous physical-page requests larger than detected RAM are
rejected before allocator bitmap traversal. `brk` growth rolls back pages if
allocation or mapping fails, and shrinking releases pages no longer covered by
the break. Important limitations remain:

The current working threat-model baseline treats user processes and data
crossing syscall, IPC, filesystem, and network boundaries as untrusted, and
includes allocation failures in the robustness scope. Physical attacks,
compromised firmware, and hardware side channels are out of scope for this
baseline. SMP races remain an active correctness workstream:
the APs are parked, and host-side concurrency tests do not establish safety on
the target kernel. This is a bounded development scope, not a security
certification.

- BKFS stores UID/GID values up to 65535 and supports up to 8 supplementary
  groups. Directories, `umask`, and ACLs are not implemented. The Roadmap 2.0
  POSIX syscalls (89–180) report negative POSIX errnos, while legacy syscalls
  and the stdio read/write paths keep their historical `-1`/`-2` sentinels.
  `getrandom` uses the kernel PRNG (flags are validated but do not alter the
  source), `nanosleep`/`clock_nanosleep` fill `rem` only when a signal
  interrupts a relative sleep (absolute sleeps never report it), and
  `stat`/`fstat` report synthetic metadata for non-BKFS descriptors. `mmap`
  supports only private anonymous mappings (no file-backed/shared/demand-paged
  mappings yet) and `munmap` frees pages without reusing the VA range; there is
  no `mmap`-based dynamic linker or guard-page model beyond the fixed arena
  bounds. Signals are delivered only when a task returns to EL0. A deliverable
  signal wakes a task blocked in a syscall and the syscall reports `EINTR`;
  `SA_RESTART` re-issues the interrupted syscall after the handler, but
  `nanosleep`/`clock_nanosleep` never restart (they report `EINTR` and the
  unslept time). `fcntl` has no file locking or `SIGIO`/owner tracking
  (`F_GETLK`/`F_SETLK`/`F_SETLKW`/`F_GETOWN`/`F_SETOWN` return `ENOSYS`), and
  the implicit standard descriptors 0–2 are not real fd slots, so they cannot
  be `F_DUPFD`'d yet. `ioctl` is implemented only for the console: there is no
  line discipline (termios values are stored/accepted but not enforced) and
  every other descriptor returns `ENOTTY`. `readv`/`writev` transfer at most
  `SSIZE_MAX` bytes (`EOVERFLOW`), stop at the first short segment, and reject
  pointers outside the user VA range with `EFAULT`; there is no `preadv`/
  `pwritev` yet. The path layer has no directories: `getcwd` always reports
  `/`, `chdir`/`mkdir`/`unlinkat` do not exist, `openat` accepts only
  `AT_FDCWD` as a relative base (a real descriptor is `ENOTDIR`), `O_NOFOLLOW`/
  `O_DIRECTORY`/`O_PATH` are `EINVAL`, there is no `umask`, and `openat` with
  `O_CREAT` still returns a kernel descriptor while the legacy `open()` keeps
  returning a VFS proxy. The errno-returning `read`/`write` translate internal
  failures to `EIO` (a missing descriptor is `EBADF`, an out-of-range buffer
  `EFAULT`, and console backpressure `EAGAIN`), `close` on the implicit console
  descriptors 0–2 is a successful no-op, `set_tid_address` ignores its pointer
  (no robust futex list), and `fstatat` accepts only `AT_SYMLINK_NOFOLLOW`/
  `AT_EMPTY_PATH` with `AT_FDCWD` for relative names.
  `SA_SIGINFO` handlers get a `siginfo_t` and a compact Brainix
  `ucontext_t` (not the full Linux 4 KB sigcontext), kernel faults do not yet
  raise catchable `SIGSEGV`/`SIGBUS`/`SIGILL` (a bad user access kills the task
  directly, so `si_addr` is never produced), alternate signal stacks and
  process groups are absent, and job-control stop signals are accepted but
  ignored. Initrd remains
  read-only, has no per-file metadata beyond mode `0444`, and treats `.elf`
  entries as executable based on their name.
- The kernel UI has a fixed unprivileged identity rather than login/session
  credentials. Low-level BKFS sector/inode APIs remain trusted kernel
  interfaces; UI code must use the credential-checked high-level operations.
- Credential and capability enforcement across syscalls remains partial.
- The syscall authorization inventory is documented in
  [SYSCALL-AUTHORIZATION.md](./SYSCALL-AUTHORIZATION.md); it is an audit aid,
  not proof that each path is complete or that the kernel has a complete
  object-capability model.
- Network socket syscalls currently authorize through descriptor ownership
  only. There is no per-task network capability, privileged-port boundary,
  destination policy, inbound firewall, or traffic quota.
- Address spaces, kernel stacks, credentials, and inherited descriptors are
  reclaimed when a parent reaps a dead child. Orphaned tasks are reparented to
  the registered user-shell reaper; if no live reaper exists, dead parentless
  tasks are reclaimed at a later syscall-triggered scheduling point.
- ASIDs are recycled after `exec` and wait/reap; more lifecycle and exhaustion
  testing is still needed.
- Trusted kernel aliases and non-user mapping paths need broader W^X review.
- Syscall, filesystem, network, and device input paths need more systematic
  negative testing and fuzzing.
- Secondary CPUs boot via PSCI, enter the scheduler, and execute tasks. The
  multi-core `smpstress` (run by the smoke harness under `-smp 4`) confirms
  worker tasks execute on all four CPUs (`distinct_cpus=4 mask=0xf`); TLB
  invalidation is inner-shareable broadcast (`vmalle1is`/`aside1is`) on every
  runtime path. Host fuzz (`smp-wake-race`/`smp-wake-fuzz`) covers the
  scheduler wake/block/IPI and deferred-reschedule races.
- User mappings reject writable/executable aliases across all address spaces.
  The EL1 direct map remains writable and is protected from EL1 execution by
  WXN; strict protection against privileged kernel writes through that alias
  would require a separate mapping policy.

Do not treat passing tests or this feature list as a security guarantee.

### SMP synchronization plan

APs now run tasks: secondary CPUs boot via PSCI, enter the same scheduler as
CPU0, and the multi-core `smpstress` (run by the smoke harness under `-smp 4`)
confirms worker tasks execute on all four CPUs. The remaining validation is
continuous rather than a gate: IRQ-safe locks, atomics and focused regressions
cover the following shared paths, which are exercised by the host fuzz harnesses
and the on-target `smpstress`:

- Scheduler/task registry, task state, parent/reaper links, task IDs, and
  descriptor lifetime.
- Physical allocator bitmap/refcounts, address-space page tables, COW updates,
  ASID allocation, and TLB invalidation (inner-shareable broadcast).
- IPC channel queues, endpoint references and transfer-cycle checks; pipe
  buffers and references; socket/TCP connection state and receive queues.
- BKFS metadata/cache and inode references, block-device state, VirtIO queues,
  network tables, and UART input state.

Implementation prerequisites met:

1. Per-CPU state and IRQ-safe spinlock/atomic coverage with documented memory
   ordering; the scheduler lock is kept out of blocking operations and resource
   teardown.
2. A lock-order graph is audited; the nested order address-space state before
   physical-page allocator state is established, and IPC/filesystem/device
   resources are released after unlocking rather than under an unrelated
   spinlock.
3. No spinlock is held across user-memory copies, allocation, blocking, or
   device waits; userspace-copying queue operations use a reservation/generation
   token so a failed copy leaves the queued item intact.
4. Lock assertions/race tests cover references, queue close-vs-receive,
   COW-vs-unmap, task reap-vs-wakeup, and interrupt-vs-device completion
   (host fuzz `smp-wake-race`/`smp-wake-fuzz`), and the multi-core QEMU
   `smpstress` passes.

## Roadmap

The six milestones are planned sequentially. The dates below are approximate
targets for planning, not guarantees; correctness and validation take
precedence over the calendar.

| Stage | Milestone | Target window | Status |
| --- | --- | --- | --- |
| 1 | SMP: complete lock-order and task-lifecycle audit, safely schedule work on APs, and validate with multi-core QEMU stress | December 2026 | Completed
| 2 | Capability security: complete per-task CSpace, authorization, attenuation, and revocation | January 2027 | **Completed** — per-task CSpace, capability tokens, attenuation, cascade revocation, and routing IPC/VFS/syscall authorization through the CSpace implemented, audited, and host-fuzzed (cap-cspace-stress, libFuzzer 5M runs, 391 host-test PASS) |
| 3 | User-space drivers: move selected device services behind capability-controlled interfaces | January 2027, after stage 2 | **Completed** — capability-controlled MMIO/DMA access implemented (bounded device-resource capabilities plus the `dev_access` gate, audited and host-fuzzed with 5M runs); all five EL0 drivers (`uartd` PL011, `netd` virtio-net, `blkd` virtio-blk, `inputd` virtio-input keyboard+tablet, `gpud` virtio-gpu) run as supervised EL0 services with bounded MMIO/SBUF authority, and each independently proves start→work→crash→reincarnation→same-rights in the smoke gate (`drvcrash`). The remaining devices (the media disk, device 1, and the console) are explicitly out of scope for 1.0: the console has a kernel PL011 fallback in its IRQ path and the media disk is reported "not present" |
| 4 | Reincarnation: supervise and restart failed user-space services with bounded authority | Late January–February 2027 | **Completed** — supervisor implemented: a dying service's CSpace is cascade-revoked and a fresh instance is granted exactly its bounded authority (never more), audited and host-fuzzed with 5M runs (svc-reincarnate-stress/fuzz, 391 host-test PASS); the smoke gate now arms every EL0 driver to self-fault and verifies the supervisor reincarnates it with a fresh ring and an advanced generation, so the crash→restart→same-rights cycle is proven per driver, not just for the uartd pilot |
| 5 | Crypto Vault: add an isolated, capability-controlled cryptographic key service | February 2027 | **Completed** — isolated kernel key store (ChaCha20 + HMAC-SHA256) gated on per-task `CAP_TYPE_CRYPTO_KEY` capabilities, cascade-purged on revoke/service death; implemented, audited, host-fuzzed (crypto-vault-stress 98 checks, libFuzzer 5M+ runs, 531 host-test PASS) |
| 6 | Zero-copy: design and validate safe shared-buffer data paths | February 2027 | **Completed (core)** — capability-gated shared buffers (`CAP_TYPE_SBUF`, syscalls 55–59) and zero-copy SPSC IPC ring channels (`CAP_TYPE_IPC_RING`, syscalls 82–88) implemented, audited and host-fuzzed (ipc-ring-stress 200 checks, libFuzzer 250k runs; `make host-test` 1227 checks); pinned pages, zero kernel payload copy, read-only consumer data pages, doorbell/wait wakeups, peer-close EOF and revoke/teardown unmapping validated. Deferred next: cross-service capability transfer/delegation of endpoints and page-cache/`mmap`-backed large buffers |

The original six stages above are complete (stage 6 as core zero-copy, with
ring endpoint delegation still deferred). Work now proceeds incrementally on
**Roadmap 2.0 — performance, hardware, and compatibility**, keeping host tests
and QEMU smoke green at each step:

| # | Roadmap 2.0 item | Status |
| ---: | --- | --- |
| 1 | Zero-Copy IPC ("transparent engine") | **Complete (core)** — capability-gated shared-buffer and ring channels, host-tested and libFuzzed; cross-service ring endpoint delegation remains deferred |
| 2 | Real ARM64 hardware | **Complete (core)** — the kernel discovers its platform from the device tree (RAM banks, CPU ids, PSCI conduit, PCIe ECAM, SMMUv3) and prints the board `model`/`compatible` at boot; `docs/PORTING.md` is the bring-up guide. Validated on QEMU `virt`; no physical board was available, and the fixed RAM base, UART and GICv2 addresses are documented as the first porting tasks |
| 3 | POSIX/musl layer | **Complete** — syscalls 89–181 cover the libc surface a stock musl 1.2.5 uses: the Linux process-entry stack (argc/argv/envp/auxv), errno-returning descriptors, VFS proxy `lseek`/`fstat`, `mmap`/`mprotect` (anonymous COW-safe and file-backed `MAP_PRIVATE`), frame-based signals with `SA_SIGINFO` and `EINTR`/`SA_RESTART`, `nanosleep`/`clock_nanosleep` with `rem`, `fcntl`/`ioctl`, `readv`/`writev`, flat-root `getcwd`/`access`/`openat`/`getdents64`/`unlinkat`/`poll`/`ppoll`, `wait4`/`waitid`, `clone(SIGCHLD)`, `clone(CLONE_VM|CLONE_THREAD)` with refcounted mm/fd-table/fs/CSpace and per-task TLS, `futex` (`WAIT`/`WAKE`/`*_BITSET`/`REQUEUE`, robust lists, `LOCK_PI`/`UNLOCK_PI`/`TRYLOCK_PI`), `execve` with `argv`/`envp` and `FD_CLOEXEC`, `vfork`/`posix_spawn` (`CLONE_VFORK` with parent suspension), real process groups and sessions, blocking pipe reads, `ftruncate`/`fsync`/`renameat`/`fchmod`/`fchown`/`utimensat`/`statfs`, the flat root's namespace limits, `getrusage`/`times`/`getgroups`/`sigaltstack`/priorities/affinity, and 16-bit ASIDs with fail-closed allocation. Validated by the guest `[posix]` suites, host tests and a stock musl 1.2.5 static binary (`exec=1 spawn=1 vfork=1 pi=1 pthread=1 robust=1`) in QEMU; `make smoke` is green with `BRAINIX_GUEST_SECURITY_OK` |
| 4 | Hardware memory protection (SMMU, PAC, MTE) | **Complete (core)** — SMMUv3 stage-2 DMA isolation for the EL0 drivers (linear stream table, per-driver streams switched out of BYPASS on first bind, owner-aware DMA windows, event-queue faults kill and reincarnate the service, `VIRTIO_F_ACCESS_PLATFORM`); PAN-hardened user copies and futex atomics (the `-cpu max` fault class); PAC with `-mbranch-protection=pac-ret`, a per-boot kernel APIA key shared by all CPUs, a per-task EL0 key swapped on exception entry/exit, and `AT_HWCAP`/`AT_HWCAP2` reporting; MTE detected and reported with tag checking deliberately deferred. Validated by `make smoke` on `-cpu max,pauth=on` (`PAC=on`, `BRAINIX_GUEST_SECURITY_OK`) plus the cortex-a72 no-PAN/no-PAC NOP path and the `smmufault` injection (`BRAINIX_SMMU_FAULT_OK`); see `docs/HARDENING.md` |
| 5 | User environment / BKOS | **Complete (core)** — the BKOS shell and core utilities, the EL0 service set (console, VFS, network/block/input/GPU drivers, compositor, reincarnation supervisor), a single SDK umbrella header (`include/bkos.h`) over the frozen ABI, POSIX structures and service/display protocols, a buildable `hello` example, and `docs/USERLAND.md`. The graphical desktop adds a window manager, top bar, desktop grid, dock, System Monitor and Crypto Vault & Capabilities windows over a live telemetry ABI (`SYS_SYSINFO`/`SYS_PROCINFO`/`SYS_CAPINFO`, ABI v2.2.0); `docs/DESKTOP.md` maps the Fedora-style reference mockup to what is implemented and what is deferred. Dynamic linking, a package manager, a full namespace, mounts/trash, a PTY terminal and GPU acceleration remain deferred |
| 6 | ABI stabilization and process | **Complete (core)** — the frozen syscall/capability contract (`include/brainix_abi.h`, ABI v2.0.0), the `scripts/abi-frozen.txt` snapshot, `scripts/check-abi.sh` as a CI gate (also wired into `.github/workflows/build.yml`), and `docs/ABI.md` with the versioning policy, syscall ranges, return conventions and release/tag process. Struct-layout changes are reviewed manually and by the host tests |

Scope and target windows will be revised if implementation or validation takes
longer than estimated.

Additional kernel-hardening priorities include expanding malformed-input and
failure-injection testing for filesystem and device interfaces, and reviewing
future VM and kernel mapping APIs against the physical W^X alias tracker.

Longer-term goals include `mmap`, demand paging, a page cache, broader SMP
validation and scheduling,
stronger filesystem permissions, and additional kernel-hardening measures.
BrainixKernel is an experimental kernel, not a production-ready or compatible
replacement for XNU, Linux, or another production kernel.

## Project layout

```text
.github/workflows/  GitHub Actions workflow (build, host-test, smoke, ABI check)
docs/               Audits plus PORTING.md, HARDENING.md, USERLAND.md and ABI.md
include/            Shared user/kernel headers, including the frozen brainix_abi.h
initrd/             User programs packaged into the initial ramdisk
media/              Files used to generate the media image
scripts/            Build helpers, the smoke test and check-abi.sh
src/                Kernel C and ARM64 assembly sources
tests/              Host-side regression tests
user/               User programs, runtime, SDK example, and linker script
linker.ld           Kernel linker script
Makefile            Build, run, test, and clean targets
```

## License

BrainixKernel is distributed under the MIT License. See [LICENSE](./LICENSE).
