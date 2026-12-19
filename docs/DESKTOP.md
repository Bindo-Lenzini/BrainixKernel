# The BKOS desktop

This document describes the graphical desktop that ships with BrainixKernel
(BKOS), the telemetry API behind it, and — explicitly — which parts of the
Fedora-style reference mockup are implemented and which are still a design
target. The reference is a **concept image**, not a screenshot of the current
system.

## 1. What is implemented

The desktop is a kernel-side GUI task (`gui`) that owns the framebuffer and the
window manager; the applications and device services are ordinary EL0 tasks.

| Piece | Status |
| --- | --- |
| Window manager: z-order, focus, drag, resize, minimize, maximize, close, ease-out open reveal, rounded corners, soft shadows, traffic lights | implemented |
| Top bar: BKOS brand, Activities button, live clock, CPU/RAM badge, Crypto Vault badge, network/sound/user glyphs | implemented (real values) |
| Desktop grid: Root Filesystem, Crypto Vault, Network Shares, Initrd Mount, Trash + Terminal, Files, Editor, Personalize, Computer | implemented; Network Shares / Initrd Mount / Trash open an informational shell message (no mount or trash semantics yet) |
| Dock: launcher, terminal, files, editor, System Monitor, Crypto Vault | implemented |
| **System Monitor** window: CPU & Memory (sparkline + RAM donut + process table), Task Scheduler (per-CPU current task, states, feature flags), Zero-Copy Shared Buffers (SBUF/ring counts and bytes) | implemented from live telemetry |
| **Crypto Vault & Capabilities** window: Key Slots, CSpace Capabilities (slot/table/generation/target + rights chips), Access Logs (operation counters), Settings (policy summary) | implemented from live kernel state |
| Terminal (`ksh`) window with command history, tab completion, `sysinfo`, file commands | implemented (in-kernel shell, not a PTY) |
| Files, Editor, Personalization, About windows | implemented (pre-existing) |
| HiDPI | implemented as a 2x framebuffer with a 1280x800 logical UI (`FB_SCALE`) |
| Hardware cursor | implemented but **gated off by default** (`hwcursor on` enables it); software cursor is the default |
| Damage tracking, frosted glass backdrop, NEON fill/blend, TrueType (JetBrains Mono default, Inter/Cantarell selectable) | implemented |

The desktop uses one logical font family at a time. JetBrains Mono is the
default so the 8 px layout grid stays exact; Personalization can switch to the
proportional Inter/Cantarell faces.

## 2. Telemetry and introspection API

The UI reads a small, versioned ABI (`include/sysinfo_abi.h`) through three new
syscalls (ABI v2.1.0):

| Syscall | Number | Returns |
| --- | --- | --- |
| `SYS_SYSINFO` | 184 | `brainix_sysinfo_t`: CPU count, uptime, RAM total/used/free, process/thread counts, SBUF and IPC-ring counts/bytes, Crypto Vault slot and operation counters, CSpace occupancy, sampled CPU busy %, feature flags |
| `SYS_PROCINFO` | 185 | `brainix_proc_t` for the index-th process leader: pid/tgid/ppid, threads, state, flags, age, mapped bytes, name |
| `SYS_CAPINFO` | 186 | `brainix_capinfo_t` for one slot of the **caller's own** CSpace: type, rights, generation, target, range |

Conventions: the new calls return `0` on success and a negative errno
(`-EINVAL`, `-ENOENT`, `-EFAULT`) on failure, like the other POSIX-shaped
calls. Structures are fixed-width, explicitly padded and append-only.

Security properties:

- `SYS_CAPINFO` can only enumerate the calling task's CSpace. It cannot read
  another task's authority, and it never exposes key material.
- The Crypto Vault is reported as slot occupancy, key type, generation, an
  opaque owner id and operation counters. Key bytes never leave the kernel.
- Process memory is a sampled page-table walk bounded to the kernel
  direct-mapped RAM window, so it cannot fault even if it races a teardown. It
  is a snapshot, not a precise RSS accounting.
- CPU load is sampled once per 500 ms: the fraction of online CPUs whose
  current task is not the idle task. The EL0 drivers poll their rings, so a
  healthy boot can legitimately show 100%.
- The desktop window reads a *service's* CSpace through the kernel-side
  `sysinfo_task_caps()`, which runs under the scheduler lock (lock order:
  scheduler -> CSpace; no CSpace path takes the scheduler lock). A userland
  program cannot ask for another task's table.

## 3. How the reference maps to the implementation

| Reference element | Current BKOS |
| --- | --- |
| Top-bar CPU "4 Cores 52%" | real: 4 cores and a sampled busy percentage (often 100% because drivers poll) |
| Top-bar RAM "18.4MB / 2GB" | real: used/total from the physical allocator |
| "Crypto Vault Active" badge | real: the vault subsystem is active; the badge is not a security attestation |
| Desktop icons with labels | real, vector-drawn (no SVG/PNG icon loader) |
| System Monitor process table (Init, visd, cryptod, desktop-shell, compositor, systemd-bkos) | real names of the running tasks (`gui`, `vfsd`, `console-in/out`, `uartd`, `netd`, `blkd`, `inputd`, `gpud`, ...). The reference names are illustrative |
| "Microkernel"/"node-BKOS" column | shown as the real task state (`Running`, `Ready`, `Blocked`) |
| "16110 valid bits leaked" entropy figure | **not shown**: BKOS reports the real source (`random_u64`, CNTPCT/CNTFRQ mix, no hardware RNG) and makes no entropy claim |
| `BRAINIX_GUEST_SECURITY_OK` in the UI | **not shown as a badge**: that is a test marker. The window shows the real hardening flags (PAC/PAN/SMMU) |
| Key-slot rows (HMAC-256, ChaCha20) | real per-slot type/generation/owner; normally all slots are free because no service mints keys at boot |
| CSpace table with derive/revoke buttons | read-only table. Capability minting/revocation is a syscall (`SYS_CAP_*`), not a UI action; the UI never derives authority for the user |
| Remote attestation, access log stream | deferred: the vault exposes counters, not per-operation audit records |
| Network Shares / 9P / SMB / NFS mounts | deferred; `netd` provides DHCP/DNS/TCP, the namespace is flat |
| Trash with delete/restore semantics | deferred; the icon opens an informational message |
| PTY/ANSI terminal | the terminal is `ksh` in a window (no PTY); ANSI/VT100 and scrollback are deferred |
| GPU acceleration (Mesa/virgl/Vulkan) | none; rendering is CPU-side with NEON blits. `virtio-gpu` is used for scanout and the gated hardware cursor |
| Window shadows/rounded corners/damage tracking | implemented (9-patch rounded shadow, per-rect damage) |

## 4. Deferred work

- Per-window CPU accounting and a real historical graph (the sparkline keeps 96
  samples in the kernel, not a long-term time series).
- Vault audit log with task ids and per-operation records.
- Mount namespace, network filesystems and a real trash directory.
- PTY-backed terminal with ANSI/VT100, scrollback and job control.
- SVG/PNG icon assets and a glyph cache for proportional fonts.
- A userland (EL0) compositor with shared-surface swapchains for third-party
  windows; today the compositor protocol (`wl_compositor`, KMS) and the kernel
  window manager coexist, and the built-in windows are kernel-rendered.
- GPU acceleration and a hardware-cursor default.

## 5. Files

- `src/sysinfo.c` / `src/sysinfo.h` — telemetry collection.
- `src/sysmon.c` / `src/sysmon.h` — System Monitor window.
- `src/vault_ui.c` / `src/vault_ui.h` — Crypto Vault & Capabilities window.
- `src/ui.c` / `src/ui.h` — shared widgets (tabs, chips, progress, donut,
  sparkline, byte formatting).
- `src/wm.c`, `src/desktop.c`, `src/icons.c`, `src/kernel.c` — window manager,
  desktop grid, vector icons, top bar and dock.
- `include/sysinfo_abi.h`, `include/brainix_abi.h` — the ABI.
