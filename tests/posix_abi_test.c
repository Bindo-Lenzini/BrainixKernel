// tests/posix_abi_test.c
//
// Host harness for include/posix_abi.h, the Linux/musl AArch64-compatible
// POSIX ABI definitions and pure helpers added by Roadmap 2.0 item 3. Checks
// errno values, struct stat layout/offsets (128 bytes, musl aarch64), utsname
// layout, timespec conversion/validation, lseek arithmetic edge cases, stat
// construction, clock/seek/getrandom constants, and flag validation.

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "posix_abi.h"

static int g_pass = 0;
static int g_fail = 0;

static void check(int cond, const char *name) {
    if (cond) {
        g_pass++;
        printf("PASS: %s\n", name);
    } else {
        g_fail++;
        fprintf(stderr, "FAIL: %s\n", name);
    }
}

static void test_errno_and_constants(void) {
    check(EPERM == 1 && ENOENT == 2 && ESRCH == 3 && EINTR == 4 &&
          EIO == 5 && EBADF == 9 && ECHILD == 10 && EAGAIN == 11 &&
          EWOULDBLOCK == 11 && ENOMEM == 12 && EACCES == 13 &&
          EFAULT == 14 && EBUSY == 16 && EEXIST == 17 && ENOTDIR == 20 &&
          EISDIR == 21 && EINVAL == 22 && EMFILE == 24 && EFBIG == 27 &&
          ENOSPC == 28 && ESPIPE == 29 && EROFS == 30 && EPIPE == 32 &&
          ERANGE == 34 && ENAMETOOLONG == 36 && ENOSYS == 38 &&
          ENOTEMPTY == 39 && EOVERFLOW == 75 && EILSEQ == 84 &&
          EOPNOTSUPP == 95 && ENOTSUP == 95 && ETIMEDOUT == 110 &&
          ECONNREFUSED == 111,
          "Linux/musl aarch64 errno values match");
    check(POSIX_EPERM == EPERM && POSIX_ENOENT == ENOENT &&
          POSIX_EAGAIN == EAGAIN && POSIX_EFAULT == EFAULT &&
          POSIX_EINVAL == EINVAL && POSIX_ESPIPE == ESPIPE &&
          POSIX_EOVERFLOW == EOVERFLOW && POSIX_ENOTSUP == ENOTSUP,
          "unprefixed errno aliases match POSIX_ values");
}

static void test_constants(void) {
    check(POSIX_CLOCK_REALTIME == 0 && POSIX_CLOCK_MONOTONIC == 1 &&
          POSIX_CLOCK_MONOTONIC_RAW == 4 && POSIX_CLOCK_BOOTTIME == 7,
          "clock ids match Linux AArch64/musl");
    check(POSIX_SEEK_SET == 0 && POSIX_SEEK_CUR == 1 &&
          POSIX_SEEK_END == 2 && POSIX_SEEK_DATA == 3 &&
          POSIX_SEEK_HOLE == 4, "SEEK_* constants match Linux/musl");
    check(POSIX_GRND_NONBLOCK == 1 && POSIX_GRND_RANDOM == 2 &&
          POSIX_GRND_INSECURE == 4, "GRND_* constants match Linux");
    check(POSIX_S_IFREG == 0100000u && POSIX_S_IFDIR == 0040000u &&
          POSIX_S_IFCHR == 0020000u && POSIX_S_IFIFO == 0010000u &&
          POSIX_S_IFSOCK == 0140000u && POSIX_S_IFMT == 0170000u,
          "mode type bits match Linux AArch64");
    check(POSIX_S_ISREG(POSIX_S_IFREG | 0644u) &&
          !POSIX_S_ISREG(POSIX_S_IFDIR | 0755u) &&
          POSIX_S_ISDIR(POSIX_S_IFDIR | 0755u) &&
          POSIX_S_ISCHR(POSIX_S_IFCHR | 0600u) &&
          POSIX_S_ISFIFO(POSIX_S_IFIFO | 0600u) &&
          POSIX_S_ISSOCK(POSIX_S_IFSOCK | 0600u),
          "S_IS* type predicates");
}

static void test_struct_layout(void) {
    check(sizeof(posix_timespec_t) == 16, "timespec is 16 bytes");
    check(sizeof(posix_stat_t) == 128, "posix_stat_t is 128 bytes");
    check(offsetof(posix_stat_t, st_dev) == 0 &&
          offsetof(posix_stat_t, st_ino) == 8 &&
          offsetof(posix_stat_t, st_mode) == 16 &&
          offsetof(posix_stat_t, st_nlink) == 20 &&
          offsetof(posix_stat_t, st_uid) == 24 &&
          offsetof(posix_stat_t, st_gid) == 28 &&
          offsetof(posix_stat_t, st_rdev) == 32 &&
          offsetof(posix_stat_t, __pad1) == 40 &&
          offsetof(posix_stat_t, st_size) == 48 &&
          offsetof(posix_stat_t, st_blksize) == 56 &&
          offsetof(posix_stat_t, __pad2) == 60 &&
          offsetof(posix_stat_t, st_blocks) == 64 &&
          offsetof(posix_stat_t, st_atim) == 72 &&
          offsetof(posix_stat_t, st_mtim) == 88 &&
          offsetof(posix_stat_t, st_ctim) == 104 &&
          offsetof(posix_stat_t, __unused4) == 120 &&
          offsetof(posix_stat_t, __unused5) == 124,
          "posix_stat_t field offsets match musl aarch64 stat");
    check(sizeof(posix_utsname_t) == POSIX_UTS_LEN * 6 &&
          sizeof(((posix_utsname_t *)0)->sysname) == POSIX_UTS_LEN &&
          offsetof(posix_utsname_t, nodename) == 65 &&
          offsetof(posix_utsname_t, release) == 130 &&
          offsetof(posix_utsname_t, version) == 195 &&
          offsetof(posix_utsname_t, machine) == 260 &&
          offsetof(posix_utsname_t, domainname) == 325,
          "posix_utsname_t is 6 x 65-byte fields");
}

static void test_clocks(void) {
    check(posix_clock_supported(POSIX_CLOCK_REALTIME) &&
          posix_clock_supported(POSIX_CLOCK_MONOTONIC) &&
          posix_clock_supported(POSIX_CLOCK_MONOTONIC_RAW) &&
          posix_clock_supported(POSIX_CLOCK_BOOTTIME),
          "supported clock ids accepted");
    check(!posix_clock_supported(-1) &&
          !posix_clock_supported(99) &&
          !posix_clock_supported(POSIX_CLOCK_PROCESS_CPUTIME_ID) &&
          !posix_clock_supported(POSIX_CLOCK_THREAD_CPUTIME_ID),
          "unsupported clock ids rejected");
    check(posix_getrandom_flags_valid(0) &&
          posix_getrandom_flags_valid(POSIX_GRND_NONBLOCK) &&
          posix_getrandom_flags_valid(POSIX_GRND_RANDOM) &&
          posix_getrandom_flags_valid(POSIX_GRND_INSECURE) &&
          posix_getrandom_flags_valid(POSIX_GRND_ALL),
          "valid getrandom flags accepted");
    check(!posix_getrandom_flags_valid(0x8u) &&
          !posix_getrandom_flags_valid(0xffffffffu) &&
          !posix_getrandom_flags_valid(POSIX_GRND_ALL | 0x10u),
          "unknown getrandom flag bits rejected");
}

static void test_timespec(void) {
    posix_timespec_t ts = {1, 500000000};
    check(posix_timespec_valid(&ts), "valid timespec accepted");
    ts.tv_nsec = 1000000000;
    check(!posix_timespec_valid(&ts), "timespec tv_nsec == 1e9 rejected");
    ts.tv_nsec = -1;
    check(!posix_timespec_valid(&ts), "negative tv_nsec rejected");
    ts.tv_sec = -1;
    ts.tv_nsec = 0;
    check(!posix_timespec_valid(&ts), "negative tv_sec rejected");
    check(!posix_timespec_valid(0), "NULL timespec rejected");

    uint64_t ns = 0;
    posix_timespec_t good = {1, 500000000};
    check(posix_timespec_to_ns(&good, &ns) == 0 &&
          ns == 1500000000ULL, "timespec to nanoseconds");
    posix_timespec_t zero = {0, 0};
    check(posix_timespec_to_ns(&zero, &ns) == 0 && ns == 0,
          "zero timespec converts to 0 ns");
    posix_timespec_t max_ok = {9223372036LL, 854775807LL};
    check(posix_timespec_to_ns(&max_ok, &ns) == 0 &&
          ns == (uint64_t)INT64_MAX,
          "maximum representable timespec converts exactly");
    posix_timespec_t too_big = {9223372037LL, 0};
    check(posix_timespec_to_ns(&too_big, &ns) == -POSIX_EOVERFLOW,
          "too-large timespec returns -EOVERFLOW");
    check(posix_timespec_to_ns(&good, 0) == -POSIX_EINVAL,
          "NULL timespec output rejected");

    posix_timespec_t out;
    posix_timespec_from_ns(1500000000ULL, &out);
    check(out.tv_sec == 1 && out.tv_nsec == 500000000,
          "nanoseconds to timespec");
    posix_timespec_from_ns(999999999999ULL, &out);
    check(out.tv_sec == 999 && out.tv_nsec == 999999999,
          "large nanoseconds to timespec");

    posix_timespec_from_ticks(0, 24000000, &out);
    check(out.tv_sec == 0 && out.tv_nsec == 0, "zero ticks");
    posix_timespec_from_ticks(12, 24000000, &out);
    check(out.tv_sec == 0 && out.tv_nsec == 500, "tick to 500 ns");
    posix_timespec_from_ticks(49200000ULL, 24000000, &out);
    check(out.tv_sec == 2 && out.tv_nsec == 50000000,
          "ticks to seconds + remainder nanoseconds");
    posix_timespec_from_ticks(24000000ULL * 1000ULL, 0, &out);
    check(out.tv_sec == 24000000000LL && out.tv_nsec == 0,
          "zero frequency fallback does not divide by zero");

    uint64_t mono_deadline = 0;
    check(posix_abs_deadline_to_mono(1000, 500, 4000, &mono_deadline) == 1 &&
          mono_deadline == 3500,
          "absolute deadline converts to monotonic");
    check(posix_abs_deadline_to_mono(4000, 500, 4000, &mono_deadline) == 0,
          "expired absolute deadline reports 0");
    check(posix_abs_deadline_to_mono(9000, 500, 1000, &mono_deadline) == 0,
          "past absolute deadline reports 0");
    check(posix_abs_deadline_to_mono(0, UINT64_MAX - 10, 100,
                                     &mono_deadline) == -POSIX_EOVERFLOW,
          "absolute deadline overflow rejected");
    check(posix_abs_deadline_to_mono(0, 0, 100, 0) == -POSIX_EINVAL,
          "NULL monotonic deadline rejected");
    posix_timespec_from_ticks(1000000000ULL, 1000000000ULL, &out);
    check(out.tv_sec == 1 && out.tv_nsec == 0,
          "1 GHz counter one second");
}

static void test_seek(void) {
    int64_t out = -1;
    check(posix_seek_apply(0, 100, 0, POSIX_SEEK_SET, &out) == 0 &&
          out == 0, "SEEK_SET 0");
    check(posix_seek_apply(50, 100, 25, POSIX_SEEK_SET, &out) == 0 &&
          out == 25, "SEEK_SET ignores current offset");
    check(posix_seek_apply(50, 100, 10, POSIX_SEEK_CUR, &out) == 0 &&
          out == 60, "SEEK_CUR positive");
    check(posix_seek_apply(50, 100, -50, POSIX_SEEK_CUR, &out) == 0 &&
          out == 0, "SEEK_CUR to start");
    check(posix_seek_apply(50, 100, -51, POSIX_SEEK_CUR, &out) ==
          -POSIX_EINVAL, "SEEK_CUR before start rejected");
    check(posix_seek_apply(0, 100, 0, POSIX_SEEK_END, &out) == 0 &&
          out == 100, "SEEK_END 0");
    check(posix_seek_apply(0, 100, -100, POSIX_SEEK_END, &out) == 0 &&
          out == 0, "SEEK_END to start");
    check(posix_seek_apply(0, 100, -101, POSIX_SEEK_END, &out) ==
          -POSIX_EINVAL, "SEEK_END before start rejected");
    check(posix_seek_apply(10, 100, 1000, POSIX_SEEK_CUR, &out) == 0 &&
          out == 1010, "seek past EOF allowed");
    check(posix_seek_apply(0, 100, 0, POSIX_SEEK_DATA, &out) ==
          -POSIX_EINVAL, "SEEK_DATA unsupported");
    check(posix_seek_apply(0, 100, 0, POSIX_SEEK_HOLE, &out) ==
          -POSIX_EINVAL, "SEEK_HOLE unsupported");
    check(posix_seek_apply(0, 100, 0, 99, &out) == -POSIX_EINVAL,
          "invalid whence rejected");
    check(posix_seek_apply(0, 100, 0, POSIX_SEEK_SET, 0) ==
          -POSIX_EINVAL, "NULL seek output rejected");
    check(posix_seek_apply(UINT64_MAX, 100, 0, POSIX_SEEK_SET, &out) ==
          -POSIX_EOVERFLOW, "current offset beyond off_t rejected");
    check(posix_seek_apply((uint64_t)INT64_MAX, 100, 1, POSIX_SEEK_CUR,
                           &out) == -POSIX_EOVERFLOW,
          "positive lseek overflow rejected");
    check(posix_seek_apply(0, 0, INT64_MIN, POSIX_SEEK_SET, &out) ==
          -POSIX_EINVAL, "negative target rejected");
    check(posix_seek_apply(0, 100, INT64_MIN, POSIX_SEEK_END, &out) ==
          -POSIX_EINVAL, "INT64_MIN end offset rejected");
}

static void test_mmap_helpers(void) {
    check(POSIX_PROT_READ == 1 && POSIX_PROT_WRITE == 2 &&
          POSIX_PROT_EXEC == 4 && POSIX_PROT_NONE == 0,
          "PROT_* constants match Linux AArch64");
    check(POSIX_MAP_SHARED == 1 && POSIX_MAP_PRIVATE == 2 &&
          POSIX_MAP_FIXED == 0x10 && POSIX_MAP_ANONYMOUS == 0x20,
          "MAP_* constants match Linux AArch64");

    check(posix_mmap_flags_supported(POSIX_MAP_PRIVATE |
                                     POSIX_MAP_ANONYMOUS),
          "private anonymous mmap flags accepted");
    check(posix_mmap_flags_supported(POSIX_MAP_PRIVATE |
                                     POSIX_MAP_ANONYMOUS |
                                     POSIX_MAP_NORESERVE),
          "MAP_NORESERVE accepted");
    check(!posix_mmap_flags_supported(POSIX_MAP_PRIVATE),
          "anonymous flag required");
    check(!posix_mmap_flags_supported(POSIX_MAP_SHARED |
                                      POSIX_MAP_ANONYMOUS),
          "shared mmap rejected");
    check(!posix_mmap_flags_supported(POSIX_MAP_PRIVATE |
                                      POSIX_MAP_ANONYMOUS |
                                      POSIX_MAP_FIXED),
          "fixed mmap rejected");
    check(!posix_mmap_flags_supported(POSIX_MAP_PRIVATE |
                                      POSIX_MAP_ANONYMOUS | 0x8000),
          "unknown mmap flag rejected");

    check(posix_mmap_file_flags_supported(POSIX_MAP_PRIVATE) &&
          posix_mmap_file_flags_supported(POSIX_MAP_PRIVATE |
                                          POSIX_MAP_NORESERVE) &&
          !posix_mmap_file_flags_supported(POSIX_MAP_SHARED) &&
          !posix_mmap_file_flags_supported(POSIX_MAP_PRIVATE |
                                           POSIX_MAP_FIXED) &&
          !posix_mmap_file_flags_supported(0),
          "file-backed mmap accepts MAP_PRIVATE only");

    check(posix_mmap_prot_valid(POSIX_PROT_NONE) &&
          posix_mmap_prot_valid(POSIX_PROT_READ) &&
          posix_mmap_prot_valid(POSIX_PROT_READ | POSIX_PROT_WRITE) &&
          posix_mmap_prot_valid(POSIX_PROT_READ | POSIX_PROT_EXEC),
          "valid mmap protections accepted");
    check(!posix_mmap_prot_valid(POSIX_PROT_WRITE | POSIX_PROT_EXEC) &&
          !posix_mmap_prot_valid(0x8),
          "writable+executable and unknown protections rejected");

    uint64_t rounded = 0;
    check(posix_page_round_up(1, 4096, &rounded) == 0 &&
          rounded == 4096, "page round up one byte");
    check(posix_page_round_up(4096, 4096, &rounded) == 0 &&
          rounded == 4096, "page round up exact boundary");
    check(posix_page_round_up(4097, 4096, &rounded) == 0 &&
          rounded == 8192, "page round up crosses boundary");
    check(posix_page_round_up(1, 0, &rounded) == -POSIX_EINVAL &&
          posix_page_round_up(1, 3000, &rounded) == -POSIX_EINVAL,
          "non-power-of-two page size rejected");
    check(posix_page_round_up(UINT64_MAX, 4096, &rounded) ==
          -POSIX_EOVERFLOW, "page round up overflow rejected");
    check(posix_page_round_up(1, 4096, 0) == -POSIX_EINVAL,
          "NULL page round up output rejected");
}

static void test_signal_helpers(void) {
    check(SIGHUP == 1 && SIGINT == 2 && SIGQUIT == 3 && SIGILL == 4 &&
          SIGTRAP == 5 && SIGABRT == 6 && SIGBUS == 7 && SIGFPE == 8 &&
          SIGKILL == 9 && SIGUSR1 == 10 && SIGSEGV == 11 && SIGUSR2 == 12 &&
          SIGPIPE == 13 && SIGALRM == 14 && SIGTERM == 15 && SIGCHLD == 17 &&
          SIGCONT == 18 && SIGSTOP == 19 && SIGTSTP == 20 && SIGWINCH == 28 &&
          SIGSYS == 31 && NSIG == 32,
          "Linux aarch64 signal numbers match");
    check((uintptr_t)SIG_DFL == 0 && (uintptr_t)SIG_IGN == 1,
          "SIG_DFL/SIG_IGN sentinels");
    check(SA_NOCLDSTOP == 0x1 && SA_NOCLDWAIT == 0x2 && SA_SIGINFO == 0x4 &&
          SA_ONSTACK == 0x08000000 && SA_RESTART == 0x10000000 &&
          SA_NODEFER == 0x40000000 && SA_RESETHAND == 0x80000000,
          "SA_* flag values match Linux AArch64");
    check(SIG_BLOCK == 0 && SIG_UNBLOCK == 1 && SIG_SETMASK == 2,
          "sigprocmask how values match");
    check(sizeof(posix_sigset_t) == 8, "sigset is an 8-byte mask");
    check(sizeof(posix_sigaction_t) == 32,
          "kernel sigaction is 32 bytes");
    check(offsetof(posix_sigaction_t, handler) == 0 &&
          offsetof(posix_sigaction_t, flags) == 8 &&
          offsetof(posix_sigaction_t, restorer) == 16 &&
          offsetof(posix_sigaction_t, mask) == 24,
          "kernel sigaction field offsets");

    check(sizeof(posix_siginfo_t) == 128,
          "siginfo_t is 128 bytes");
    check(offsetof(posix_siginfo_t, si_signo) == 0 &&
          offsetof(posix_siginfo_t, si_errno) == 4 &&
          offsetof(posix_siginfo_t, si_code) == 8 &&
          offsetof(posix_siginfo_t, _sifields) == 16,
          "siginfo_t header offsets");
    check(offsetof(posix_siginfo_t, _sifields._kill.si_pid) == 16 &&
          offsetof(posix_siginfo_t, _sifields._kill.si_uid) == 20 &&
          offsetof(posix_siginfo_t, _sifields._chld.si_status) == 24 &&
          offsetof(posix_siginfo_t, _sifields._fault.si_addr) == 16,
          "siginfo_t kill/child/fault field offsets");
    check(SI_USER == 0 && SI_KERNEL == 0x80 && SI_QUEUE == -1 &&
          SI_TKILL == -6 && CLD_EXITED == 1 && CLD_KILLED == 2,
          "siginfo si_code values match Linux");
    check(offsetof(posix_ucontext_t, uc_flags) == 0 &&
          offsetof(posix_ucontext_t, uc_link) == 8 &&
          offsetof(posix_ucontext_t, uc_stack) == 16 &&
          offsetof(posix_ucontext_t, uc_sigmask) == 40 &&
          offsetof(posix_ucontext_t, uc_mcontext) == 56,
          "compact ucontext field offsets");
    check(sizeof(posix_mcontext_t) == 280 &&
          offsetof(posix_mcontext_t, regs) == 8 &&
          offsetof(posix_mcontext_t, sp) == 256 &&
          offsetof(posix_mcontext_t, pc) == 264 &&
          offsetof(posix_mcontext_t, pstate) == 272,
          "compact mcontext register layout");

    check(posix_signal_valid(1) && posix_signal_valid(SIGKILL) &&
          posix_signal_valid(31) && !posix_signal_valid(0) &&
          !posix_signal_valid(32) && !posix_signal_valid(-1),
          "signal number validation");

    posix_sigset_t set;
    posix_sigset_empty(&set);
    check(set.bits == 0, "empty sigset");
    check(posix_sigset_add(&set, SIGUSR1) == 0 &&
          posix_sigset_add(&set, SIGTERM) == 0 &&
          posix_sigset_member(&set, SIGUSR1) &&
          posix_sigset_member(&set, SIGTERM) &&
          !posix_sigset_member(&set, SIGUSR2),
          "sigset add/member");
    check(posix_sigset_del(&set, SIGUSR1) == 0 &&
          !posix_sigset_member(&set, SIGUSR1) &&
          posix_sigset_member(&set, SIGTERM),
          "sigset delete");
    check(posix_sigset_add(&set, 0) == -POSIX_EINVAL &&
          posix_sigset_add(&set, 32) == -POSIX_EINVAL &&
          posix_sigset_del(&set, 32) == -POSIX_EINVAL &&
          !posix_sigset_member(0, SIGUSR1),
          "sigset rejects invalid signals");
    posix_sigset_full(&set);
    check(set.bits == ~0ULL, "full sigset");

    uint64_t sanitized = posix_sigset_sanitize(~0ULL);
    check(!(sanitized & (1ULL << SIGKILL)) &&
          !(sanitized & (1ULL << SIGSTOP)) &&
          (sanitized & (1ULL << SIGTERM)) &&
          posix_sigset_sanitize(1ULL << SIGKILL) == 0,
          "SIGKILL/SIGSTOP cannot be blocked");
}

static void test_stat_helpers(void) {
    posix_stat_t st;
    memset(&st, 0xAA, sizeof(st));
    posix_stat_set(&st, POSIX_DEV_BKFS, 7, POSIX_S_IFREG | 0640u, 1,
                   1000, 1000, 1024);
    check(st.st_dev == POSIX_DEV_BKFS && st.st_ino == 7 &&
          st.st_mode == (POSIX_S_IFREG | 0640u) && st.st_nlink == 1 &&
          st.st_uid == 1000 && st.st_gid == 1000 && st.st_size == 1024 &&
          st.st_blksize == 512 && st.st_blocks == 2,
          "posix_stat_set fills basic fields");
    check(st.__pad1 == 0 && st.__pad2 == 0 && st.__unused4 == 0 &&
          st.__unused5 == 0 && st.st_rdev == 0,
          "posix_stat_set clears padding");
    posix_stat_set(&st, POSIX_DEV_INITRD, 1, POSIX_S_IFREG | 0444u, 1,
                   0, 0, 0);
    check(st.st_size == 0 && st.st_blocks == 0,
          "zero-size stat has zero blocks");
    posix_stat_set(&st, POSIX_DEV_INITRD, 1, POSIX_S_IFREG | 0444u, 1,
                   0, 0, 1);
    check(st.st_blocks == 1, "one byte occupies one 512-byte block");
    posix_stat_set(&st, POSIX_DEV_INITRD, 1, POSIX_S_IFREG | 0444u, 1,
                   0, 0, 512);
    check(st.st_blocks == 1, "exact block boundary");
    posix_stat_set(&st, POSIX_DEV_INITRD, 1, POSIX_S_IFREG | 0444u, 1,
                   0, 0, 513);
    check(st.st_blocks == 2, "block rounding up");

    posix_stat_set_time(&st, 1700000000, 123456789);
    check(st.st_atim.tv_sec == 1700000000 &&
          st.st_atim.tv_nsec == 123456789 &&
          st.st_mtim.tv_sec == 1700000000 &&
          st.st_mtim.tv_nsec == 123456789 &&
          st.st_ctim.tv_sec == 1700000000 &&
          st.st_ctim.tv_nsec == 123456789,
          "posix_stat_set_time fills atime/mtime/ctime");

    posix_stat_set(0, POSIX_DEV_BKFS, 1, 0, 1, 0, 0, 0);
    posix_stat_set_time(0, 0, 0);
    check(1, "NULL stat helpers are safe no-ops");
}

static void test_file_control(void) {
    check(POSIX_O_RDONLY == 0 && POSIX_O_WRONLY == 1 && POSIX_O_RDWR == 2 &&
          POSIX_O_ACCMODE == 3 && POSIX_O_CREAT == 0100 &&
          POSIX_O_EXCL == 0200 && POSIX_O_TRUNC == 01000 &&
          POSIX_O_APPEND == 02000 && POSIX_O_NONBLOCK == 04000 &&
          POSIX_O_DIRECTORY == 040000 && POSIX_O_NOFOLLOW == 0100000 &&
          POSIX_O_DIRECT == 0200000 && POSIX_O_LARGEFILE == 0400000 &&
          POSIX_O_CLOEXEC == 02000000,
          "aarch64 (arm64) O_* values match musl's bits/fcntl.h");

    check(F_DUPFD == 0 && F_GETFD == 1 && F_SETFD == 2 && F_GETFL == 3 &&
          F_SETFL == 4 && F_GETLK == 5 && F_SETLK == 6 && F_SETLKW == 7 &&
          F_DUPFD_CLOEXEC == 1030 && FD_CLOEXEC == 1,
          "fcntl commands and FD_CLOEXEC");

    check(TCGETS == 0x5401 && TCSETS == 0x5402 && TIOCGWINSZ == 0x5413 &&
          TIOCSWINSZ == 0x5414 && FIONREAD == 0x541B && FIONBIO == 0x5421,
          "ioctl request numbers");

    check(sizeof(posix_termios_t) == 36 && NCCS == 19 &&
          offsetof(posix_termios_t, c_iflag) == 0 &&
          offsetof(posix_termios_t, c_oflag) == 4 &&
          offsetof(posix_termios_t, c_cflag) == 8 &&
          offsetof(posix_termios_t, c_lflag) == 12 &&
          offsetof(posix_termios_t, c_line) == 16 &&
          offsetof(posix_termios_t, c_cc) == 17,
          "termios layout matches asm-generic AArch64");
    check(sizeof(posix_winsize_t) == 8 &&
          offsetof(posix_winsize_t, ws_row) == 0 &&
          offsetof(posix_winsize_t, ws_col) == 2 &&
          offsetof(posix_winsize_t, ws_xpixel) == 4 &&
          offsetof(posix_winsize_t, ws_ypixel) == 6,
          "winsize layout");
}

static void test_poll_and_dirents(void) {
    check(POLLIN == 0x0001 && POLLPRI == 0x0002 && POLLOUT == 0x0004 &&
          POLLERR == 0x0008 && POLLHUP == 0x0010 && POLLNVAL == 0x0020 &&
          POLLRDNORM == 0x0040 && POLLRDBAND == 0x0080 &&
          POLLWRNORM == 0x0100 && POLLWRBAND == 0x0200 &&
          POLLRDHUP == 0x2000,
          "poll event bits match asm-generic AArch64");

    check(sizeof(posix_pollfd_t) == 8 &&
          offsetof(posix_pollfd_t, fd) == 0 &&
          offsetof(posix_pollfd_t, events) == 4 &&
          offsetof(posix_pollfd_t, revents) == 6,
          "pollfd layout (int, short, short)");

    check(POSIX_POLL_REQUESTED ==
              (POSIX_POLLIN | POSIX_POLLPRI | POSIX_POLLOUT |
               POSIX_POLLRDNORM | POSIX_POLLRDBAND | POSIX_POLLWRNORM |
               POSIX_POLLWRBAND | POSIX_POLLRDHUP) &&
          (POSIX_POLL_REQUESTED & (POSIX_POLLERR | POSIX_POLLHUP |
                                   POSIX_POLLNVAL)) == 0,
          "callers cannot request ERR/HUP/NVAL");

    check(DT_UNKNOWN == 0 && DT_FIFO == 1 && DT_CHR == 2 && DT_DIR == 4 &&
          DT_BLK == 6 && DT_REG == 8 && DT_LNK == 10 && DT_SOCK == 12,
          "d_type values match the Linux ABI");
    check(sizeof(posix_dirent64_t) == 24 &&
          offsetof(posix_dirent64_t, d_ino) == 0 &&
          offsetof(posix_dirent64_t, d_off) == 8 &&
          offsetof(posix_dirent64_t, d_reclen) == 16 &&
          offsetof(posix_dirent64_t, d_type) == 18 &&
          offsetof(posix_dirent64_t, d_name) == 19,
          "linux_dirent64 header layout");
    check(posix_dirent64_reclen(1) == 24 && posix_dirent64_reclen(5) == 32 &&
          posix_dirent64_reclen(12) == 32 &&
          posix_dirent64_reclen(0) == 24 &&
          (posix_dirent64_reclen(59) % 8) == 0,
          "dirent64 records are 8-byte aligned");
}

static void test_wait_and_rusage(void) {
    check(WNOHANG == 1 && WUNTRACED == 2 && WSTOPPED == WUNTRACED &&
          WEXITED == 4 && WCONTINUED == 8 && WNOWAIT == 0x01000000 &&
          WNOTHREAD == 0x20000000 && WALL == 0x40000000,
          "wait4() option bits match asm-generic");
    check(P_ALL == 0 && P_PID == 1 && P_PGID == 2 && P_PIDFD == 3,
          "waitid() id types");
    check(sizeof(posix_rusage_t) == 144 &&
          offsetof(posix_rusage_t, ru_utime_ns) == 8 &&
          offsetof(posix_rusage_t, ru_stime_s) == 16 &&
          offsetof(posix_rusage_t, ru_maxrss) == 32 &&
          offsetof(posix_rusage_t, ru_nivcsw) == 136,
          "struct rusage layout (two timevals + 14 counters)");
}

static void test_identity_and_limits(void) {
    check(RLIMIT_CPU == 0 && RLIMIT_FSIZE == 1 && RLIMIT_DATA == 2 &&
          RLIMIT_STACK == 3 && RLIMIT_CORE == 4 && RLIMIT_RSS == 5 &&
          RLIMIT_NPROC == 6 && RLIMIT_NOFILE == 7 && RLIMIT_MEMLOCK == 8 &&
          RLIMIT_AS == 9 && RLIMIT_LOCKS == 10 &&
          RLIMIT_SIGPENDING == 11 && RLIMIT_MSGQUEUE == 12 &&
          RLIMIT_NICE == 13 && RLIMIT_RTPRIO == 14 && RLIMIT_RTTIME == 15 &&
          RLIMIT_NLIMITS == 16,
          "rlimit resource numbers match asm-generic");
    check(RLIM_INFINITY == ~0ULL, "RLIM_INFINITY is all ones");
    check(sizeof(posix_rlimit_t) == 16 &&
          offsetof(posix_rlimit_t, rlim_cur) == 0 &&
          offsetof(posix_rlimit_t, rlim_max) == 8,
          "struct rlimit layout (two 64-bit fields)");
}

static void test_small_calls_layout(void) {
    check(sizeof(posix_tms_t) == 32 &&
          offsetof(posix_tms_t, tms_utime) == 0 &&
          offsetof(posix_tms_t, tms_cstime) == 24,
          "struct tms layout (four 64-bit clock_t fields)");
    check(sizeof(posix_stack_t) == 24 &&
          offsetof(posix_stack_t, ss_sp) == 0 &&
          offsetof(posix_stack_t, ss_flags) == 8 &&
          offsetof(posix_stack_t, ss_size) == 16,
          "struct stack_t layout (24 bytes, shared with ucontext_t)");
    check(POSIX_RUSAGE_SELF == 0 && POSIX_RUSAGE_CHILDREN == -1 &&
          POSIX_RUSAGE_THREAD == 1 && POSIX_PRIO_PROCESS == 0 &&
          POSIX_PRIO_PGRP == 1 && POSIX_PRIO_USER == 2 &&
          POSIX_SS_ONSTACK == 1 && POSIX_SS_DISABLE == 2 &&
          POSIX_MINSIGSTKSZ == 2048u && POSIX_TICKS_PER_SECOND == 100,
          "rusage, priority and sigaltstack constants match Linux");
}

static void test_statfs_layout(void) {
    check(sizeof(posix_statfs_t) == 120 &&
          offsetof(posix_statfs_t, f_type) == 0 &&
          offsetof(posix_statfs_t, f_bsize) == 8 &&
          offsetof(posix_statfs_t, f_blocks) == 16 &&
          offsetof(posix_statfs_t, f_fsid) == 56 &&
          offsetof(posix_statfs_t, f_namelen) == 64 &&
          offsetof(posix_statfs_t, f_flags) == 80 &&
          offsetof(posix_statfs_t, f_spare) == 88,
          "struct statfs layout matches Linux/AArch64 (120 bytes)");
    check(POSIX_STATFS_MAGIC_BKFS == 0x53464B42u &&
          POSIX_STATFS_MAGIC_INITRD == 0x54445249u &&
          POSIX_STATFS_MAGIC_PSEUDO == 0x5F534F50u &&
          POSIX_STATFS_NAMELEN == 58,
          "statfs magic values and the BKFS name length");
}

static void test_iovec(void) {
    posix_iovec_t iov[3];
    char a[4] = {0};
    char b[8] = {0};
    char c[2] = {0};
    size_t total = 123;
    iov[0].iov_base = a;
    iov[0].iov_len = 4;
    iov[1].iov_base = b;
    iov[1].iov_len = 8;
    iov[2].iov_base = c;
    iov[2].iov_len = 0;
    check(posix_iovec_validate(iov, 3, &total) == 0 && total == 12,
          "iovec total length sums the segments");
    check(posix_iovec_validate(iov, 0, &total) == 0 && total == 0,
          "empty vector is valid and transfers nothing");
    check(posix_iovec_validate(iov, -1, &total) == -POSIX_EINVAL,
          "negative iovcnt rejected");
    check(posix_iovec_validate(iov, POSIX_IOV_MAX + 1, &total) ==
              -POSIX_EINVAL,
          "iovcnt above IOV_MAX rejected");
    check(posix_iovec_validate(0, 1, &total) == -POSIX_EFAULT,
          "null vector with segments rejected");
    check(posix_iovec_validate(iov, 1, 0) == -POSIX_EINVAL,
          "null total rejected");
    iov[0].iov_len = (size_t)INT64_MAX;
    iov[1].iov_len = 2;
    check(posix_iovec_validate(iov, 2, &total) == -POSIX_EOVERFLOW,
          "vector longer than SSIZE_MAX rejected");
    check(sizeof(posix_iovec_t) == 16 &&
          offsetof(posix_iovec_t, iov_base) == 0 &&
          offsetof(posix_iovec_t, iov_len) == 8,
          "iovec layout matches the AArch64 ABI");
    check(POSIX_IOV_MAX == 1024, "IOV_MAX matches Linux UIO_MAXIOV");
    check(posix_user_range_ok(POSIX_USER_CODE_BASE, 16) == 1 &&
          posix_user_range_ok(POSIX_USER_CODE_BASE, 0) == 1,
          "user range accepts in-range buffers and empty lengths");
    check(posix_user_range_ok(0, 16) == 0 &&
          posix_user_range_ok(POSIX_USER_CODE_BASE - 1, 16) == 0,
          "user range rejects null and pre-base pointers");
    check(posix_user_range_ok(POSIX_USER_VA_LIMIT - 8, 8) == 1 &&
          posix_user_range_ok(POSIX_USER_VA_LIMIT - 8, 9) == 0,
          "user range rejects buffers crossing the VA limit");
}

static void test_path_layer(void) {
    check(AT_FDCWD == -100 && AT_SYMLINK_NOFOLLOW == 0x100 &&
          AT_REMOVEDIR == 0x200 && AT_EMPTY_PATH == 0x1000,
          "openat flags match the Linux generic values");
    check(F_OK == 0 && X_OK == 1 && W_OK == 2 && R_OK == 4 &&
          (R_OK | W_OK | X_OK) == 7,
          "access mode bits");
    check((POSIX_O_CREAT & POSIX_O_ACCMODE) == 0 &&
          (POSIX_O_TRUNC & POSIX_O_ACCMODE) == 0 &&
          (POSIX_O_CLOEXEC & POSIX_O_ACCMODE) == 0,
          "open flags do not overlap O_ACCMODE");
}

static void test_startup_stack(void) {
    check(AT_NULL == 0 && AT_PHDR == 3 && AT_PHENT == 4 && AT_PHNUM == 5 &&
          AT_PAGESZ == 6 && AT_ENTRY == 9,
          "auxv types match the Linux generic values");
    check(AT_UID == 11 && AT_EUID == 12 && AT_GID == 13 && AT_EGID == 14 &&
          AT_SECURE == 23 && AT_RANDOM == 25 && AT_EXECFN == 31,
          "auxv identity and startup entries match Linux");
    check(sizeof(posix_auxv_t) == 16 &&
          offsetof(posix_auxv_t, a_type) == 0 &&
          offsetof(posix_auxv_t, a_val) == 8,
          "auxv entry layout matches the AArch64 ABI");
}

int main(void) {
    test_errno_and_constants();
    test_constants();
    test_struct_layout();
    test_clocks();
    test_timespec();
    test_seek();
    test_mmap_helpers();
    test_signal_helpers();
    test_stat_helpers();
    test_file_control();
    test_poll_and_dirents();
    test_wait_and_rusage();
    test_identity_and_limits();
    test_statfs_layout();
    test_small_calls_layout();
    test_iovec();
    test_path_layer();
    test_startup_stack();
    printf("POSIX_ABI_TEST_PASS=%d FAIL=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        printf("POSIX_ABI_TEST_OK\n");
        return 0;
    }
    printf("POSIX_ABI_TEST_FAIL\n");
    return 1;
}
