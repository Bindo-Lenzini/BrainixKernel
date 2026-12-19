# BrainixKernel ABI

This document defines the stable user/kernel ABI behind Roadmap 2.0 item 6.
The canonical table is [`include/brainix_abi.h`](../include/brainix_abi.h);
the snapshot is [`scripts/abi-frozen.txt`](../scripts/abi-frozen.txt); the gate
is [`scripts/check-abi.sh`](../scripts/check-abi.sh).

Current version: **2.2.0** (see `BRAINIX_ABI_VERSION_*`).

## 1. Versioning policy

`BRAINIX_ABI_VERSION` is `(MAJOR << 16) | MINOR`.

| Change | Version bump |
| --- | --- |
| New syscall number, new capability type, new optional struct field | MINOR |
| Reusing a published number, changing a return convention, changing a published struct layout or field meaning | MAJOR |
| Documentation/errata only | PATCH |

Rules:

- A published syscall number is **never reused** for a different operation.
- New calls get a new number; they are not inserted between existing numbers.
- The legacy range (0–88) keeps its historical return convention
  `(uint64_t)-1` / `IPC_EAGAIN` on failure. Do not "fix" it to `-errno`; add a
  POSIX-shaped call instead.
- The POSIX-shaped range (89+) returns a negative errno on failure.
  `clock_nanosleep` is the documented exception: it returns the error number
  itself (Linux/musl convention), not `-1`/`errno`.
- Capability rights (`CAP_RIGHT_*`) are monotonic under derivation; a new right
  must be appended as a new bit, never renumbered.

## 2. Syscall ranges

The full table lives in `include/brainix_abi.h`. The ranges are:

| Range | Area | Return convention |
| --- | --- | --- |
| 0–19 | Legacy descriptors, process, sockets | `-1`/`IPC_EAGAIN` |
| 20–43 | IPC endpoints, file descriptors, VFS proxy | `-1`/`IPC_EAGAIN` |
| 44–54 | Capabilities, device access, crypto vault | `-1`/`IPC_EAGAIN` |
| 55–59 | Shared buffers (`CAP_TYPE_SBUF`) | `-1` |
| 60–76 | CPU/device/service discovery, network/block/input/GPU rings | `-1` |
| 77–79, 182–183 | Test-only crash and SMMU fault injection | `-1` |
| 80–88 | GPU present/framebuffer map, zero-copy IPC rings | `-1` |
| 89–113 | POSIX/musl foundation: identity, time, mmap, signals, fcntl, iovec, paths | `-errno` |
| 114–139 | POSIX descriptors/processes: `read`/`write`/`close`, `fork`/`clone`, `wait4`/`waitid`, `poll`, `futex`, scheduler | `-errno` |
| 140–181 | Process groups, rlimits, file metadata, namespace, rusage, affinity, `execve` | `-errno` |
| 184–186 | Telemetry and read-only introspection (`SYS_SYSINFO`, `SYS_PROCINFO`, `SYS_CAPINFO`); see `docs/DESKTOP.md` | `-errno` |
| 187 | `SYS_FB_INFO`: framebuffer damage/geometry for the compositor (see `<fb_abi.h>`) | `-errno` |
| 274 | `SYS_GET_ROBUST_LIST` (Linux-compatible number) | `-errno` |

`BRAINIX_ABI_SYS_MAX` is the largest number in the table (currently 274,
because the Linux-compatible robust-list call sits above the Brainix range).

## 3. Data structures crossing the boundary

The ABI structs are the ones in:

- [`include/posix_abi.h`](../include/posix_abi.h): `posix_stat_t`,
  `posix_timespec_t`, `posix_iovec_t`, `posix_pollfd_t`, `posix_sigaction_t`,
  `posix_siginfo_t`, `posix_rusage_t`, `posix_statfs_t`, `posix_utsname_t`,
  `posix_sigset_t`, and the `POSIX_*` errno/flag constants.
- [`include/cap.h`](../include/cap.h): `cap_t`, `cspace_t`, `svc_cap_entry_t`,
  `CAP_RIGHT_*`, `CAP_TYPE_*`.
- [`include/service.h`](../include/service.h): `svc_authority_t`,
  `svc_ipc_bind_t`.
- [`include/ipc_ring_proto.h`](../include/ipc_ring_proto.h): the SPSC ring
  header and slot layout.
- [`include/sysinfo_abi.h`](../include/sysinfo_abi.h): `brainix_sysinfo_t`,
  `brainix_proc_t`, `brainix_capinfo_t` and their flags. The telemetry calls are
  capability-gated: a task can read the system summary and its *own* CSpace
  slots, never another task's table, and no key material is exposed.

These are the frozen layout. A field may only be added at the end of a struct
if all existing fields keep their offsets and sizes; otherwise it is a MAJOR
change. `scripts/check-abi.sh` currently checks numbers and capability
constants; struct layout is reviewed manually and by the host tests.

## 4. The check

```sh
scripts/check-abi.sh          # verify (CI and pre-commit)
scripts/check-abi.sh --update # regenerate scripts/abi-frozen.txt
```

The check:

1. requires every `SYS_*` in `src/syscall.h` and `user/user.h` to exist in
   `include/brainix_abi.h` with the same value;
2. requires every frozen `SYS_*` to exist in `src/syscall.h` (no phantom
   entries);
3. verifies `BRAINIX_ABI_SYS_MAX`;
4. compares the syscall table, capability rights and capability types with
   `scripts/abi-frozen.txt`.

If it fails, either revert the accidental change or, for an intentional ABI
change, bump `BRAINIX_ABI_VERSION_*` in `include/brainix_abi.h`, run
`scripts/check-abi.sh --update`, and update this document.

## 5. Release process

An ABI release is a normal code release with an extra tag:

1. Implement and test the change: `make host-test` and `make smoke` must be
   green (`SMOKE_OK`, `BRAINIX_GUEST_SECURITY_OK`).
2. Decide the bump (section 1) and update `BRAINIX_ABI_VERSION_*` in
   `include/brainix_abi.h`.
3. Update `docs/ABI.md` if the syscall ranges or conventions changed.
4. Run `scripts/check-abi.sh --update`, then `scripts/check-abi.sh` to confirm.
5. Commit and tag: `git tag abi-v<MAJOR>.<MINOR>.<PATCH>`.
6. CI (`.github/workflows/`) runs `scripts/check-abi.sh` on every push, so a
   drift cannot land on `main` unnoticed.

## 6. Adding a syscall

1. Add the number to `include/brainix_abi.h` (new number, append-only).
2. Add the same number to `src/syscall.h` and, if userland calls it,
   `user/user.h`.
3. Implement the kernel handler in `src/syscall.c`; return `-errno` for a new
   POSIX-shaped call.
4. Add the userland wrapper in `user/syscall.S` / `user/libc.c` if needed.
5. Add a host test or a `[posix]` guest test.
6. Bump the MINOR version, run `scripts/check-abi.sh --update`, update this
   document if the range table changed.
