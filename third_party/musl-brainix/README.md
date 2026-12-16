# musl port overlay

A stock [musl](https://musl.libc.org/) 1.2.5 built for `aarch64-linux-musl`
runs on BrainixKernel with this overlay. The kernel already provides the Linux
process-entry stack (argc/argv/envp/auxv), a POSIX-shaped syscall block
(89–132), and per-task `TPIDR_EL0` context, so musl's startup, TLS, stdio,
`malloc` and `errno` work unchanged.

## Files

- `bits/syscall.h.in` — replaces musl's `arch/aarch64/bits/syscall.h.in`.
  Every name the aarch64 port defines stays defined, so musl's `#ifdef`
  selection keeps choosing the 64-bit variants (`mmap`, `dup3`, `fstatat`,
  ...). Only the syscalls Brainix implements get a real number; the rest map
  to the reserved `ENOSYS` slot, which the kernel reports as `-ENOSYS`.
- `hello.c` — the bring-up smoke program (`BRAINIX_MUSL_OK`). It reads
  `/hello.txt`, lists the root with `opendir`/`readdir`, creates and unlinks a
  file, polls a pipe, and checks that `wait4`/`waitid` report `ECHILD` with no
  children.

## Build

```sh
sh scripts/build-musl.sh
```

The script fetches musl 1.2.5 (network required; set `MUSL_TARBALL` to use a
local tarball), overlays the syscall table, builds a static `libc.a` with
clang, and links `hello.elf` against `user/linker.ld` into `build/musl/`.
`make` and `make smoke` do not depend on it.

## Running

Copy `build/musl/hello.elf` into `initrd/`, rebuild, and run it from the guest
shell (`hello`). The kernel loads it like any other ELF.

## Current limits

- No threads or `fork`: `futex` and `clone` are `ENOSYS`. Single-threaded
  programs work because uncontended musl locks never reach the kernel.
- No file-backed mappings (`mmap` is anonymous-only).
- No `getdents` (only `getdents64`) and no socket syscalls yet.
  `wait4`/`waitid` work, but musl programs cannot create the children they
  would wait for; there are no process groups and stopped children are never
  reported.
- The namespace is flat: only `/` and the initrd/BKFS files exist. There are
  no `mkdirat`/`renameat`/`rmdir` calls; `unlinkat` removes BKFS files.
