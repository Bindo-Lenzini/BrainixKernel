# The BKOS user environment

BKOS is the userland that ships with BrainixKernel. This document covers what
runs in it, how to build a program against the SDK, and the current limits.
Roadmap 2.0 item 5 is **"Complete (core)"**: the shell, core utilities, service
protocols and SDK are in place; dynamic linking, a package manager and a full
POSIX filesystem namespace are not.

## 1. What is in the image

| Program | Role |
| --- | --- |
| `sh` | Shell: `help`, `exit`, and `cmd1 | cmd2 | cmd3` pipelines. Everything else is `exec`'d from the flat root/initrd. |
| `ls`, `cat`, `echo`, `wc`, `whoami`, `kill`, `host` | Core utilities over the flat root and process API. |
| `hello` | Minimal SDK example (`user/hello.c`). |
| `test` | The guest self-test: `[posix]`, `[auth]`, `[cred]`, `[uaccess]`, COW, exec and teardown suites. |
| `console` | Console server (the least-authority IPC console). |
| `vfsd` | VFS broker; `vfs_client.c` is the client side. |
| `netd`, `blkd`, `inputd`, `gpud` | EL0 virtio drivers (network, block, input, GPU). |
| `compositord` | Atomic-KMS compositor; presents WSI buffers through `gpud`. |
| `uartd` | EL0 UART driver pilot (intentionally faults and is reincarnated). |
| `captest`, `smpstress`, `drvcrash`, `smmufault`, `sbufdemo`, `ringdemo` | Capability, SMP, crash/reincarnation, SMMU-fault and zero-copy IPC validation programs. |
| `tcp_connect`, `udp_echo`, `udp_send`, `wget`, `dns` | Network clients over `netd`. |

The kernel starts the console, VFS and device services; the shell runs as an
ordinary EL0 process with a bounded CSpace. A service that crashes is killed
and reincarnated with exactly its registered authority (see
[`docs/HARDENING.md`](HARDENING.md)).

## 2. The SDK

A BKOS program includes [`include/bkos.h`](../include/bkos.h):

```c
#include <bkos.h>   // frozen ABI + POSIX structs + service/display protocols
#include "user.h"   // raw syscall numbers and legacy wrappers
#include "libc.h"   // the small freestanding libc
```

`bkos.h` pulls in:

- `<brainix_abi.h>` — the frozen syscall table and ABI version;
- `<posix_abi.h>` — `posix_stat_t`, `posix_timespec_t`, `posix_iovec_t`,
  `posix_pollfd_t`, `posix_sigaction_t`, `posix_siginfo_t`, errno and flags;
- `<sysinfo_abi.h>` — `brainix_sysinfo_t`, `brainix_proc_t`,
  `brainix_capinfo_t` for the telemetry calls (`SYS_SYSINFO` 184,
  `SYS_PROCINFO` 185, `SYS_CAPINFO` 186);
- `<ipc_ring_proto.h>` — the SPSC zero-copy ring layout and helpers;
- `<vfs_protocol.h>`, `<netd_proto.h>`, `<blkd_proto.h>`,
  `<inputd_proto.h>`, `<gpud_proto.h>` — service wire protocols;
- `<kms.h>`, `<kms_proto.h>`, `<dmabuf.h>`, `<wl.h>`, `<wl_compositor.h>` —
  the DRM-style display and Wayland-style compositor protocols.

The ABI table is frozen and gated by `scripts/check-abi.sh`; the policy and
release process are in [`docs/ABI.md`](ABI.md).

## 3. Building a program

The toolchain is freestanding AArch64 Clang. The flags are in the Makefile:

```text
--target=aarch64-elf -ffreestanding -nostdlib -O2
-mgeneral-regs-only -fno-stack-protector
-mbranch-protection=pac-ret
-fno-pic -fno-pie -fno-builtin -mno-outline-atomics
-Iuser -Iinclude
```

The simplest way to add a program is to drop a `.c` file in `user/`, add its
name to `USER_PROGS` in the `Makefile`, and run `make`:

```make
USER_PROGS := ... hello ...
```

The build compiles the program, links it with `user/crt0.S`, `user/libc.c`,
`user/syscall.S` and the VFS client, and copies the result to `initrd/`.
`scripts/mkinitrd.py` then packs `initrd/` into the kernel image.

A program's entry is `int main(int argc, char **argv)`; `crt0.S` calls it and
exits with `SYS_EXIT`. `argc`/`argv` are also available on the Linux-compatible
initial stack (`__bk_startup_sp`), so a stock libc startup can use them.

### Example

[`user/hello.c`](../user/hello.c):

```c
#include <bkos.h>
#include "user.h"
#include "libc.h"

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("hello from BKOS (ABI v%d.%d, syscalls 0..%d)\n",
           BRAINIX_ABI_VERSION_MAJOR, BRAINIX_ABI_VERSION_MINOR,
           BRAINIX_ABI_SYS_MAX);
    return 0;
}
```

Boot the kernel (`make run`), then type `hello` in the shell:

```
hello from BKOS (ABI v2.0, syscalls 0..274)
```

## 4. Syscall conventions

- New calls (numbers 89+) return a negative errno on failure:
  `if (r < 0) errno = -r;`.
- Legacy calls (0–88) return `(uint64_t)-1` and set the legacy sentinel
  `IPC_EAGAIN` (`-2`) for a would-block channel.
- `clock_nanosleep` returns the error number itself (Linux/musl convention),
  not `-1`/`errno`.
- User pointers are validated by the kernel: an unmapped address yields
  `EFAULT`, not a kernel fault. `copy_from_user`/`copy_to_user` handle PAN.

## 5. The desktop

The graphical desktop (top bar, window manager, System Monitor, Crypto Vault &
Capabilities, terminal) is documented in
[`docs/DESKTOP.md`](DESKTOP.md). It is a kernel-side GUI task; the windows read
live telemetry through the kernel-side `sysinfo_*` API, and userland programs
reach the same data through the three telemetry syscalls (a task can read the
system summary and its own CSpace slots only).

## 6. Services and capabilities

A program talks to a service by holding an IPC endpoint capability. The
service authority template (`svc_authority_t` in
[`include/service.h`](../include/service.h)) fixes the capabilities and
endpoint bindings a service may hold; a restart cannot escalate. Device
drivers additionally own SMMU streams, so their DMA is bounded by the
stage-2 tables (see [`docs/HARDENING.md`](HARDENING.md)).

## 7. Testing

- `make host-test` runs the host-side regression and fuzz tests.
- `make smoke` boots QEMU and requires `SMOKE_OK`,
  `BRAINIX_GUEST_SECURITY_OK` and the driver/SMMU markers.
- Inside the guest, run `test` for the full self-test, or the individual
  programs (`smpstress`, `drvcrash`, `smmufault`, `ringdemo`, `sbufdemo`).

## 8. Current limits

- **Static binaries only**: there is no dynamic linker or shared-library
  loader. Every program links `libc.c` and `crt0.S` statically.
- **Flat root**: directories are emulated; `mkdir`/`link`/`symlink` are
  rejected with `ENOTSUP`, and there is no mount namespace or package manager.
- **No job control**: the shell has `help`/`exit` and pipelines, but no
  background jobs, `Ctrl-Z`, or terminal line discipline beyond the console
  server.
- **Limited libc**: `printf` is a small subset (`%s %d %u %x %c %% %p`), and
  there is no `malloc` beyond `brk`/`mmap`.
- **The reference desktop mockup is a design target, not a screenshot of the
  current system**: mounts, network shares, trash semantics, a PTY terminal and
  GPU acceleration are deferred (see `docs/DESKTOP.md`).
- **ABI is versioned but not yet frozen across major releases**: see
  [`docs/ABI.md`](ABI.md) for the compatibility promise.
