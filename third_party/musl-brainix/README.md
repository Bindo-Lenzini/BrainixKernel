# musl port overlay

A stock [musl](https://musl.libc.org/) 1.2.5 built for `aarch64-linux-musl`
runs on BrainixKernel with this overlay. The kernel already provides the Linux
process-entry stack (argc/argv/envp/auxv), a POSIX-shaped syscall block
(89–181), refcounted thread-shared process state and per-task `TPIDR_EL0`
context, so musl's startup, TLS, stdio, `malloc`, `errno` and pthreads work
unchanged.

## Files

- `bits/syscall.h.in` — replaces musl's `arch/aarch64/bits/syscall.h.in`.
  Every name the aarch64 port defines stays defined, so musl's `#ifdef`
  selection keeps choosing the 64-bit variants (`mmap`, `dup3`, `fstatat`,
  ...). Only the syscalls Brainix implements get a real number; the rest map
  to the reserved `ENOSYS` slot, which the kernel reports as `-ENOSYS`.
- `hello.c` — the bring-up smoke program (`BRAINIX_MUSL_OK`). It reads
  `/hello.txt`, lists the root with `opendir`/`readdir`, creates and unlinks a
  file, polls a pipe, forks children to exercise `waitpid`/`waitid`, checks
  its identity, process group and resource limits, resizes, stats and syncs a
  file, chmods and renames a file, reports filesystem capacity, resolves a
  path with `realpath()`, maps a file privately, checks its
  rusage/times/groups/sigaltstack/priority/affinity surface, runs two
  joinable pthreads plus a detached one through a mutex/condvar (`pthread=1`),
  recovers a `PTHREAD_MUTEX_ROBUST` mutex whose owner died (`robust=1`),
  exercises a `PTHREAD_PRIO_INHERIT` mutex (`pi=1`), and checks
  `execve()` (`exec=1`), `posix_spawn()` (`spawn=1`) and a raw `vfork()`
  (`vfork=1`) end to end.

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

- Threads work through `clone(CLONE_VM|CLONE_THREAD)` and `futex`
  (`WAIT`/`WAKE`/`*_BITSET`/`REQUEUE`): `pthread_create`, mutexes, condvars,
  `pthread_join`, detached threads, `PTHREAD_MUTEX_ROBUST` (the kernel walks
  the owner's robust list on exit and reports `EOWNERDEAD`) and
  `PTHREAD_PRIO_INHERIT` (the Linux owner-tid `LOCK_PI`/`UNLOCK_PI`/
  `TRYLOCK_PI` protocol; there is no priority boost because the scheduler does
  not use priorities). `CLONE_SIGHAND` copies the signal state instead of
  sharing it, so a handler installed after a thread is created is not seen by
  that thread. `WAIT_REQUEUE_PI`/`CMP_REQUEUE_PI` are `ENOSYS`. `fork()`,
  `waitpid()`, `waitid()`, `execve()` and `posix_spawn()` (via
  `CLONE_VM|CLONE_VFORK`) work; `exec` is still refused while the process has
  more than one thread.
- No `getdents` (only `getdents64`) and no socket syscalls yet.
- Process groups and sessions are real: fork/thread inherit `pgid`/`sid`,
  `setpgid` moves a process inside its session, `setsid` starts a new one
  (`EPERM` for a group leader, as on Linux), and `kill`/`wait4`/`waitid`
  accept group ids. Stopped/continued children are never reported (no job
  control), and resource limits are reported but not enforced; `umask` does
  not change BKFS modes.
- A blocking read on an empty pipe sleeps until data arrives or the writer
  closes its end (the kernel retries the syscall after a wake); `O_NONBLOCK`
  still returns `EAGAIN`.
- `ftruncate`/`truncate` resize BKFS files to an exact length (growth reads
  as zeros) and `fsync`/`fdatasync` validate the descriptor. `rename` moves a
  file within the flat root (replacing an existing target), and
  `fchmod`/`fchmodat`/`fchown`/`fchownat` change metadata by descriptor or
  path. There are no timestamps, so `utimensat` only validates the file.
  `statfs`/`fstatfs` report real BKFS capacity, and the flat root answers the
  namespace calls honestly: `mkdir`/`symlink`/`link` are `EOPNOTSUPP`,
  `readlink` on a regular file is `EINVAL` (so `realpath()` works), and
  `chdir("/")` succeeds while files are `ENOTDIR`. `mmap` of a file with
  `MAP_PRIVATE` is a private snapshot (zero past EOF); `MAP_SHARED` is
  `EINVAL` because there is no page cache. `getrusage`/`times` report zeros
  and the monotonic tick count (no CPU accounting), `getgroups` is empty,
  `sigaltstack` validates but reports `SS_DISABLE`, `getpriority` is nice 0,
  and `sched_getaffinity` reports the online CPUs.
- The namespace is flat: only `/` and the initrd/BKFS files exist. There are
  no `mkdirat`/`renameat`/`rmdir` calls; `unlinkat` removes BKFS files.
