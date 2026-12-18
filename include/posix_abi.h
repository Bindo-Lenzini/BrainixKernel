// BrainixKernel — posix_abi.h
// Linux/musl AArch64-compatible POSIX ABI definitions and pure helpers shared
// by the kernel, the user runtime, and host tests (Roadmap 2.0 item 3).
#ifndef BRAINIX_POSIX_ABI_H
#define BRAINIX_POSIX_ABI_H

#include <stdint.h>
#include <stddef.h>

// ---------------------------------------------------------------------------
// errno (asm-generic / Linux AArch64 / musl values)
// ---------------------------------------------------------------------------
#define POSIX_EPERM           1
#define POSIX_ENOENT          2
#define POSIX_ESRCH           3
#define POSIX_EINTR           4
#define POSIX_EIO             5
#define POSIX_ENXIO           6
#define POSIX_E2BIG           7
#define POSIX_ENOEXEC         8
#define POSIX_EBADF           9
#define POSIX_ECHILD          10
#define POSIX_EAGAIN          11
#define POSIX_ENOMEM          12
#define POSIX_EACCES          13
#define POSIX_EFAULT          14
#define POSIX_ENOTBLK         15
#define POSIX_EBUSY           16
#define POSIX_EEXIST          17
#define POSIX_EXDEV           18
#define POSIX_ENODEV          19
#define POSIX_ENOTDIR         20
#define POSIX_EISDIR          21
#define POSIX_EINVAL          22
#define POSIX_ENFILE          23
#define POSIX_EMFILE          24
#define POSIX_ENOTTY          25
#define POSIX_ETXTBSY         26
#define POSIX_EFBIG           27
#define POSIX_ENOSPC          28
#define POSIX_ESPIPE          29
#define POSIX_EROFS           30
#define POSIX_EMLINK          31
#define POSIX_EPIPE           32
#define POSIX_EDOM            33
#define POSIX_ERANGE          34
#define POSIX_EDEADLK         35
#define POSIX_ENAMETOOLONG    36
#define POSIX_ENOLCK          37
#define POSIX_ENOSYS          38
#define POSIX_ENOTEMPTY       39
#define POSIX_ELOOP           40
#define POSIX_ENOMSG          42
#define POSIX_EIDRM           43
#define POSIX_EOVERFLOW       75
#define POSIX_EILSEQ          84
#define POSIX_EOPNOTSUPP      95
#define POSIX_ENOTSUP         95
#define POSIX_ETIMEDOUT       110
#define POSIX_ECONNREFUSED    111

#ifndef BRAINIX_POSIX_ABI_NO_STD_ERRNO
#define EPERM           POSIX_EPERM
#define ENOENT          POSIX_ENOENT
#define ESRCH           POSIX_ESRCH
#define EINTR           POSIX_EINTR
#define EIO             POSIX_EIO
#define ENXIO           POSIX_ENXIO
#define E2BIG           POSIX_E2BIG
#define ENOEXEC         POSIX_ENOEXEC
#define EBADF           POSIX_EBADF
#define ECHILD          POSIX_ECHILD
#define EAGAIN          POSIX_EAGAIN
#define EWOULDBLOCK     POSIX_EAGAIN
#define ENOMEM          POSIX_ENOMEM
#define EACCES          POSIX_EACCES
#define EFAULT          POSIX_EFAULT
#define ENOTBLK         POSIX_ENOTBLK
#define EBUSY           POSIX_EBUSY
#define EEXIST          POSIX_EEXIST
#define EXDEV           POSIX_EXDEV
#define ENODEV          POSIX_ENODEV
#define ENOTDIR         POSIX_ENOTDIR
#define EISDIR          POSIX_EISDIR
#define EINVAL          POSIX_EINVAL
#define ENFILE          POSIX_ENFILE
#define EMFILE          POSIX_EMFILE
#define ENOTTY          POSIX_ENOTTY
#define ETXTBSY         POSIX_ETXTBSY
#define EFBIG           POSIX_EFBIG
#define ENOSPC          POSIX_ENOSPC
#define ESPIPE          POSIX_ESPIPE
#define EROFS           POSIX_EROFS
#define EMLINK          POSIX_EMLINK
#define EPIPE           POSIX_EPIPE
#define EDOM            POSIX_EDOM
#define ERANGE          POSIX_ERANGE
#define EDEADLK         POSIX_EDEADLK
#define EDEADLOCK       POSIX_EDEADLK
#define ENAMETOOLONG    POSIX_ENAMETOOLONG
#define ENOLCK          POSIX_ENOLCK
#define ENOSYS          POSIX_ENOSYS
#define ENOTEMPTY       POSIX_ENOTEMPTY
#define ELOOP           POSIX_ELOOP
#define ENOMSG          POSIX_ENOMSG
#define EIDRM           POSIX_EIDRM
#define EOVERFLOW       POSIX_EOVERFLOW
#define EILSEQ          POSIX_EILSEQ
#define EOPNOTSUPP      POSIX_EOPNOTSUPP
#define ENOTSUP         POSIX_ENOTSUP
#define ETIMEDOUT       POSIX_ETIMEDOUT
#define ECONNREFUSED    POSIX_ECONNREFUSED
#endif

// ---------------------------------------------------------------------------
// Basic POSIX types (AArch64 LP64)
// ---------------------------------------------------------------------------
typedef int64_t  posix_time_t;
typedef uint64_t posix_dev_t;
typedef uint64_t posix_ino_t;
typedef uint32_t posix_mode_t;
typedef uint32_t posix_nlink_t;
typedef uint32_t posix_uid_t;
typedef uint32_t posix_gid_t;
typedef int64_t  posix_off_t;
typedef int64_t  posix_blkcnt_t;
typedef int32_t  posix_blksize_t;
typedef int32_t  posix_pid_t;

typedef struct {
    posix_time_t tv_sec;
    int64_t      tv_nsec;
} posix_timespec_t;

// Linux/asm-generic AArch64 `struct stat` layout (128 bytes). Field offsets
// match musl's aarch64 userspace stat so a musl syscall shim can pass this
// structure straight through.
typedef struct {
    uint64_t          st_dev;
    uint64_t          st_ino;
    uint32_t          st_mode;
    uint32_t          st_nlink;
    uint32_t          st_uid;
    uint32_t          st_gid;
    uint64_t          st_rdev;
    uint64_t          __pad1;
    int64_t           st_size;
    int32_t           st_blksize;
    int32_t           __pad2;
    int64_t           st_blocks;
    posix_timespec_t  st_atim;
    posix_timespec_t  st_mtim;
    posix_timespec_t  st_ctim;
    uint32_t          __unused4;
    uint32_t          __unused5;
} posix_stat_t;

// statfs(2) (Linux/AArch64 layout, 120 bytes). Brainix filesystems report a
// small type magic, the 512-byte BKFS block size and real block/inode counts;
// the console, pipes and sockets report a pseudo filesystem with no space.
#define POSIX_STATFS_MAGIC_BKFS   0x53464B42u  // "BKFS"
#define POSIX_STATFS_MAGIC_INITRD 0x54445249u  // "IRDT"
#define POSIX_STATFS_MAGIC_PSEUDO 0x5F534F50u  // "POS_"
#define POSIX_STATFS_NAMELEN      58

typedef struct {
    int64_t  f_type;
    int64_t  f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    int32_t  f_fsid[2];
    int64_t  f_namelen;
    int64_t  f_frsize;
    int64_t  f_flags;
    int64_t  f_spare[4];
} posix_statfs_t;

#define POSIX_UTS_LEN 65
typedef struct {
    char sysname[POSIX_UTS_LEN];
    char nodename[POSIX_UTS_LEN];
    char release[POSIX_UTS_LEN];
    char version[POSIX_UTS_LEN];
    char machine[POSIX_UTS_LEN];
    char domainname[POSIX_UTS_LEN];
} posix_utsname_t;

// ---------------------------------------------------------------------------
// File mode bits (Linux/AArch64)
// ---------------------------------------------------------------------------
#define POSIX_S_IFMT    0170000u
#define POSIX_S_IFSOCK  0140000u
#define POSIX_S_IFLNK   0120000u
#define POSIX_S_IFREG   0100000u
#define POSIX_S_IFBLK   0060000u
#define POSIX_S_IFDIR   0040000u
#define POSIX_S_IFCHR   0020000u
#define POSIX_S_IFIFO   0010000u
#define POSIX_S_ISUID   04000u
#define POSIX_S_ISGID   02000u
#define POSIX_S_ISVTX   01000u
#define POSIX_S_IRWXU   00700u
#define POSIX_S_IRWXG   00070u
#define POSIX_S_IRWXO   00007u

#define POSIX_S_ISREG(m)  (((m) & POSIX_S_IFMT) == POSIX_S_IFREG)
#define POSIX_S_ISDIR(m)  (((m) & POSIX_S_IFMT) == POSIX_S_IFDIR)
#define POSIX_S_ISCHR(m)  (((m) & POSIX_S_IFMT) == POSIX_S_IFCHR)
#define POSIX_S_ISFIFO(m) (((m) & POSIX_S_IFMT) == POSIX_S_IFIFO)
#define POSIX_S_ISSOCK(m) (((m) & POSIX_S_IFMT) == POSIX_S_IFSOCK)

// Small internal device ids reported in st_dev (no Linux dev_t major/minor
// encoding is promised by this simple kernel).
#define POSIX_DEV_BKFS     1u
#define POSIX_DEV_INITRD   2u
#define POSIX_DEV_CONSOLE  3u
#define POSIX_DEV_PIPE     4u
#define POSIX_DEV_SOCKET   5u
#define POSIX_DEV_IPC      6u

// ---------------------------------------------------------------------------
// Clocks, lseek, getrandom
// ---------------------------------------------------------------------------
#define POSIX_CLOCK_REALTIME            0
#define POSIX_CLOCK_MONOTONIC           1
#define POSIX_CLOCK_PROCESS_CPUTIME_ID  2
#define POSIX_CLOCK_THREAD_CPUTIME_ID   3
#define POSIX_CLOCK_MONOTONIC_RAW       4
#define POSIX_CLOCK_REALTIME_COARSE     5
#define POSIX_CLOCK_MONOTONIC_COARSE    6
#define POSIX_CLOCK_BOOTTIME            7
#define POSIX_CLOCK_REALTIME_ALARM      8
#define POSIX_CLOCK_BOOTTIME_ALARM      9
#define POSIX_TIMER_ABSTIME             1

#define POSIX_SEEK_SET  0
#define POSIX_SEEK_CUR  1
#define POSIX_SEEK_END  2
#define POSIX_SEEK_DATA 3
#define POSIX_SEEK_HOLE 4

#define POSIX_GRND_NONBLOCK 0x0001u
#define POSIX_GRND_RANDOM   0x0002u
#define POSIX_GRND_INSECURE 0x0004u
#define POSIX_GRND_ALL      (POSIX_GRND_NONBLOCK | POSIX_GRND_RANDOM | \
                             POSIX_GRND_INSECURE)

// ELF auxiliary vector (Linux generic values). The kernel builds a
// Linux-compatible initial stack so a stock libc startup (musl's _start) can
// read argc/argv/envp/auxv without any per-libc glue.
#define POSIX_AT_NULL      0
#define POSIX_AT_PHDR      3
#define POSIX_AT_PHENT     4
#define POSIX_AT_PHNUM     5
#define POSIX_AT_PAGESZ    6
#define POSIX_AT_BASE      7
#define POSIX_AT_ENTRY     9
#define POSIX_AT_UID       11
#define POSIX_AT_EUID      12
#define POSIX_AT_GID       13
#define POSIX_AT_EGID      14
#define POSIX_AT_PLATFORM  15
#define POSIX_AT_HWCAP     16
#define POSIX_AT_CLKTCK    17
#define POSIX_AT_SECURE    23
#define POSIX_AT_RANDOM    25
#define POSIX_AT_HWCAP2    26
#define POSIX_AT_EXECFN    31

typedef struct {
    uint64_t a_type;
    uint64_t a_val;
} posix_auxv_t;

// openat(2)/access(2) constants (Linux generic values).
#define POSIX_AT_FDCWD            (-100)
#define POSIX_AT_SYMLINK_NOFOLLOW 0x100
#define POSIX_AT_REMOVEDIR        0x200
#define POSIX_AT_EACCESS          0x200
#define POSIX_AT_EMPTY_PATH       0x1000

#define POSIX_F_OK 0
#define POSIX_X_OK 1
#define POSIX_W_OK 2
#define POSIX_R_OK 4

// open(2) flags (asm-generic/AArch64 values; note that O_TRUNC/O_EXCL differ
// from the kernel's internal legacy encoding used by the raw open syscall).
#define POSIX_O_ACCMODE   00000003
#define POSIX_O_RDONLY    00000000
#define POSIX_O_WRONLY    00000001
#define POSIX_O_RDWR      00000002
#define POSIX_O_CREAT     00000100
#define POSIX_O_EXCL      00000200
#define POSIX_O_NOCTTY    00000400
#define POSIX_O_TRUNC     00001000
#define POSIX_O_APPEND    00002000
#define POSIX_O_NONBLOCK  00004000
#define POSIX_O_DSYNC     00010000
// aarch64 (arm64) UAPI values, matching musl's bits/fcntl.h.
#define POSIX_O_DIRECT    0200000
#define POSIX_O_LARGEFILE 0400000
#define POSIX_O_DIRECTORY 040000
#define POSIX_O_NOFOLLOW  0100000
#define POSIX_O_NOATIME   01000000
#define POSIX_O_CLOEXEC   02000000

// fcntl(2) commands and FD_CLOEXEC.
#define POSIX_F_DUPFD          0
#define POSIX_F_GETFD          1
#define POSIX_F_SETFD          2
#define POSIX_F_GETFL          3
#define POSIX_F_SETFL          4
#define POSIX_F_GETLK          5
#define POSIX_F_SETLK          6
#define POSIX_F_SETLKW         7
#define POSIX_F_SETOWN         8
#define POSIX_F_GETOWN         9
#define POSIX_F_DUPFD_CLOEXEC  1030
#define POSIX_FD_CLOEXEC       1

// ioctl(2) requests used by libc (isatty/tcgetattr/winsize) and the termios
// structures they exchange.
#define POSIX_TCGETS      0x5401
#define POSIX_TCSETS      0x5402
#define POSIX_TCSETSW     0x5403
#define POSIX_TCSETSF     0x5404
#define POSIX_TCFLSH      0x540B
#define POSIX_TIOCGPGRP   0x540F
#define POSIX_TIOCSPGRP   0x5410
#define POSIX_TIOCGWINSZ  0x5413
#define POSIX_TIOCSWINSZ  0x5414
#define POSIX_FIONREAD    0x541B
#define POSIX_FIONBIO     0x5421

#define POSIX_NCCS 19

// asm-generic termios (36 bytes on AArch64).
typedef struct {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[POSIX_NCCS];
} posix_termios_t;

typedef struct {
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
} posix_winsize_t;

// mmap/mprotect constants (Linux AArch64 values).
#define POSIX_PROT_NONE  0x0
#define POSIX_PROT_READ  0x1
#define POSIX_PROT_WRITE 0x2
#define POSIX_PROT_EXEC  0x4
#define POSIX_MAP_SHARED    0x01
#define POSIX_MAP_PRIVATE   0x02
#define POSIX_MAP_FIXED     0x10
#define POSIX_MAP_ANONYMOUS 0x20
#define POSIX_MAP_ANON      POSIX_MAP_ANONYMOUS
#define POSIX_MAP_NORESERVE 0x4000
#define POSIX_MAP_FAILED    ((void *)(intptr_t)-1)

// ---------------------------------------------------------------------------
// Signals (Linux generic AArch64 numbers, 1..31)
// ---------------------------------------------------------------------------
#define POSIX_SIGHUP     1
#define POSIX_SIGINT     2
#define POSIX_SIGQUIT    3
#define POSIX_SIGILL     4
#define POSIX_SIGTRAP    5
#define POSIX_SIGABRT    6
#define POSIX_SIGBUS     7
#define POSIX_SIGFPE     8
#define POSIX_SIGKILL    9
#define POSIX_SIGUSR1   10
#define POSIX_SIGSEGV   11
#define POSIX_SIGUSR2   12
#define POSIX_SIGPIPE   13
#define POSIX_SIGALRM   14
#define POSIX_SIGTERM   15
#define POSIX_SIGSTKFLT 16
#define POSIX_SIGCHLD   17
#define POSIX_SIGCONT   18
#define POSIX_SIGSTOP   19
#define POSIX_SIGTSTP   20
#define POSIX_SIGTTIN   21
#define POSIX_SIGTTOU   22
#define POSIX_SIGURG    23
#define POSIX_SIGXCPU   24
#define POSIX_SIGXFSZ   25
#define POSIX_SIGVTALRM 26
#define POSIX_SIGPROF   27
#define POSIX_SIGWINCH  28
#define POSIX_SIGIO     29
#define POSIX_SIGPWR    30
#define POSIX_SIGSYS    31
#define POSIX_NSIG      32

// Handler sentinels. A real handler is any other non-null user address.
#define POSIX_SIG_DFL   ((void (*)(int))0)
#define POSIX_SIG_IGN   ((void (*)(int))1)
#define POSIX_SIG_ERR   ((void (*)(int))-1)

#define POSIX_SA_NOCLDSTOP 0x00000001u
#define POSIX_SA_NOCLDWAIT 0x00000002u
#define POSIX_SA_SIGINFO   0x00000004u
#define POSIX_SA_ONSTACK   0x08000000u
#define POSIX_SA_RESTART   0x10000000u
#define POSIX_SA_NODEFER   0x40000000u
#define POSIX_SA_RESETHAND 0x80000000u

#define POSIX_SIG_BLOCK   0
#define POSIX_SIG_UNBLOCK 1
#define POSIX_SIG_SETMASK 2

// Kernel sigset ABI: 8-byte bit mask (bit N = signal N), matching the
// `sigsetsize == 8` contract of rt_sigprocmask on Linux AArch64.
typedef struct {
    uint64_t bits;
} posix_sigset_t;

// Kernel sigaction ABI (musl k_sigaction layout): handler, flags, restorer,
// then the 8-byte mask.
typedef struct {
    void    (*handler)(int);
    uint64_t flags;
    void    (*restorer)(void);
    uint64_t mask;
} posix_sigaction_t;

// Resource limits: `getrlimit`/`setrlimit`/`prlimit64` (asm-generic resource
// numbers shared with aarch64).
#define POSIX_RLIM_INFINITY (~0ULL)
#define POSIX_RLIMIT_CPU        0
#define POSIX_RLIMIT_FSIZE      1
#define POSIX_RLIMIT_DATA       2
#define POSIX_RLIMIT_STACK      3
#define POSIX_RLIMIT_CORE       4
#define POSIX_RLIMIT_RSS        5
#define POSIX_RLIMIT_NPROC      6
#define POSIX_RLIMIT_NOFILE     7
#define POSIX_RLIMIT_MEMLOCK    8
#define POSIX_RLIMIT_AS         9
#define POSIX_RLIMIT_LOCKS      10
#define POSIX_RLIMIT_SIGPENDING 11
#define POSIX_RLIMIT_MSGQUEUE   12
#define POSIX_RLIMIT_NICE       13
#define POSIX_RLIMIT_RTPRIO     14
#define POSIX_RLIMIT_RTTIME     15
#define POSIX_RLIMIT_NLIMITS    16

typedef struct {
    uint64_t rlim_cur;
    uint64_t rlim_max;
} posix_rlimit_t;

// Linux AArch64 `struct rusage`: two `timeval`s plus 14 long counters
// (144 bytes). Brainix accounts no CPU time yet, so wait4()/waitid() only ever
// zero it.
typedef struct {
    int64_t ru_utime_s;
    int64_t ru_utime_ns;
    int64_t ru_stime_s;
    int64_t ru_stime_ns;
    int64_t ru_maxrss;
    int64_t ru_ixrss;
    int64_t ru_idrss;
    int64_t ru_isrss;
    int64_t ru_minflt;
    int64_t ru_majflt;
    int64_t ru_nswap;
    int64_t ru_inblock;
    int64_t ru_oublock;
    int64_t ru_msgsnd;
    int64_t ru_msgrcv;
    int64_t ru_nsignals;
    int64_t ru_nvcsw;
    int64_t ru_nivcsw;
} posix_rusage_t;

#define POSIX_RUSAGE_SELF      0
#define POSIX_RUSAGE_CHILDREN  (-1)
#define POSIX_RUSAGE_THREAD    1

// Linux `struct tms` (4 x clock_t; USER_HZ ticks).
#define POSIX_TICKS_PER_SECOND 100
typedef struct {
    int64_t tms_utime;
    int64_t tms_stime;
    int64_t tms_cutime;
    int64_t tms_cstime;
} posix_tms_t;

#define POSIX_PRIO_PROCESS 0
#define POSIX_PRIO_PGRP    1
#define POSIX_PRIO_USER    2

// Linux AArch64 `stack_t` (sigaltstack) flags; the struct itself is
// `posix_stack_t` below. Brainix accepts an alternate stack but does not
// deliver SA_ONSTACK frames, so a query always reports SS_DISABLE.
#define POSIX_SS_ONSTACK     1
#define POSIX_SS_DISABLE     2
#define POSIX_SS_AUTODISARM  (1u << 31)
#define POSIX_MINSIGSTKSZ    2048u

// Linux AArch64 `siginfo_t` (128 bytes). `si_code` values and the SIGCHLD
// sub-codes match asm-generic; `_sifields` is padded to the full 112 bytes so
// a musl program can read the kernel-filled structure directly.
#define POSIX_SI_USER    0
#define POSIX_SI_KERNEL  0x80
#define POSIX_SI_QUEUE   (-1)
#define POSIX_SI_TIMER   (-2)
#define POSIX_SI_MESGQ   (-3)
#define POSIX_SI_ASYNCIO (-4)
#define POSIX_SI_SIGIO   (-5)
#define POSIX_SI_TKILL   (-6)

// wait4()/waitid() options (asm-generic values, shared with aarch64).
#define POSIX_WNOHANG     1
#define POSIX_WUNTRACED   2
#define POSIX_WSTOPPED    POSIX_WUNTRACED
#define POSIX_WEXITED     4
#define POSIX_WCONTINUED  8
#define POSIX_WNOWAIT     0x01000000
#define POSIX_WNOTHREAD   0x20000000
#define POSIX_WALL        0x40000000

// waitid() id types.
#define POSIX_P_ALL       0
#define POSIX_P_PID       1
#define POSIX_P_PGID      2
#define POSIX_P_PIDFD     3

#define POSIX_CLD_EXITED   1
#define POSIX_CLD_KILLED   2
#define POSIX_CLD_DUMPED   3
#define POSIX_CLD_TRAPPED  4
#define POSIX_CLD_STOPPED  5
#define POSIX_CLD_CONTINUED 6

typedef struct {
    int32_t  si_signo;
    int32_t  si_errno;
    int32_t  si_code;
    int32_t  __pad0;
    union {
        struct {
            int32_t  si_pid;
            uint32_t si_uid;
        } _kill;
        struct {
            int32_t  si_pid;
            uint32_t si_uid;
            int32_t  si_status;
            int32_t  __pad;
            uint64_t si_utime;
            uint64_t si_stime;
        } _chld;
        struct {
            void    *si_addr;
        } _fault;
        int32_t _pad[28];
    } _sifields;
} posix_siginfo_t;

// Linux `stack_t` (sigaltstack) and Brainix's compact `ucontext_t` for the
// third SA_SIGINFO argument share this layout. The layout
// is intentionally smaller than Linux's 4 KB-reserved sigcontext; it carries
// the interrupted general registers, SP/PC/PSTATE, and signal mask so a handler
// can inspect the context. A future musl port can grow this without changing
// the siginfo ABI.
typedef struct {
    uint64_t ss_sp;
    int32_t  ss_flags;
    uint32_t __pad;
    uint64_t ss_size;
} posix_stack_t;

typedef struct {
    uint64_t fault_address;
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
} posix_mcontext_t;

typedef struct posix_ucontext {
    uint64_t          uc_flags;
    struct posix_ucontext *uc_link;
    posix_stack_t     uc_stack;
    posix_sigset_t    uc_sigmask;
    uint32_t          __pad;
    posix_mcontext_t  uc_mcontext;
} posix_ucontext_t;

static inline int posix_signal_valid(int sig) {
    return sig >= 1 && sig < POSIX_NSIG;
}

static inline void posix_sigset_empty(posix_sigset_t *set) {
    if (set) set->bits = 0;
}

static inline void posix_sigset_full(posix_sigset_t *set) {
    if (set) set->bits = ~0ULL;
}

static inline int posix_sigset_add(posix_sigset_t *set, int sig) {
    if (!set || !posix_signal_valid(sig)) return -POSIX_EINVAL;
    set->bits |= 1ULL << sig;
    return 0;
}

static inline int posix_sigset_del(posix_sigset_t *set, int sig) {
    if (!set || !posix_signal_valid(sig)) return -POSIX_EINVAL;
    set->bits &= ~(1ULL << sig);
    return 0;
}

static inline int posix_sigset_member(const posix_sigset_t *set, int sig) {
    if (!set || !posix_signal_valid(sig)) return 0;
    return (set->bits & (1ULL << sig)) != 0;
}

// SIGKILL/SIGSTOP can never be blocked.
static inline uint64_t posix_sigset_sanitize(uint64_t bits) {
    return bits & ~((1ULL << POSIX_SIGKILL) | (1ULL << POSIX_SIGSTOP));
}

// Standard unprefixed POSIX/musl names (safe against already-included system
// headers: the values are identical on Linux/musl).
#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME            POSIX_CLOCK_REALTIME
#define CLOCK_MONOTONIC           POSIX_CLOCK_MONOTONIC
#define CLOCK_PROCESS_CPUTIME_ID  POSIX_CLOCK_PROCESS_CPUTIME_ID
#define CLOCK_THREAD_CPUTIME_ID   POSIX_CLOCK_THREAD_CPUTIME_ID
#define CLOCK_MONOTONIC_RAW       POSIX_CLOCK_MONOTONIC_RAW
#endif
#ifndef CLOCK_BOOTTIME
#define CLOCK_BOOTTIME            POSIX_CLOCK_BOOTTIME
#endif
#ifndef TIMER_ABSTIME
#define TIMER_ABSTIME             POSIX_TIMER_ABSTIME
#endif
// Unprefixed O_* names are intentionally left to the libc layer: the Brainix
// raw open syscall still uses its historical internal encoding, so the
// POSIX_-prefixed values above are translated in user/posix.c.
#ifndef AT_NULL
#define AT_NULL          POSIX_AT_NULL
#define AT_PHDR          POSIX_AT_PHDR
#define AT_PHENT         POSIX_AT_PHENT
#define AT_PHNUM         POSIX_AT_PHNUM
#define AT_PAGESZ        POSIX_AT_PAGESZ
#define AT_BASE          POSIX_AT_BASE
#define AT_ENTRY         POSIX_AT_ENTRY
#define AT_UID           POSIX_AT_UID
#define AT_EUID          POSIX_AT_EUID
#define AT_GID           POSIX_AT_GID
#define AT_EGID          POSIX_AT_EGID
#define AT_PLATFORM      POSIX_AT_PLATFORM
#define AT_HWCAP         POSIX_AT_HWCAP
#define AT_CLKTCK        POSIX_AT_CLKTCK
#define AT_SECURE        POSIX_AT_SECURE
#define AT_RANDOM        POSIX_AT_RANDOM
#define AT_EXECFN        POSIX_AT_EXECFN
#endif

#ifndef AT_FDCWD
#define AT_FDCWD         POSIX_AT_FDCWD
#define AT_SYMLINK_NOFOLLOW POSIX_AT_SYMLINK_NOFOLLOW
#define AT_REMOVEDIR     POSIX_AT_REMOVEDIR
#define AT_EACCESS       POSIX_AT_EACCESS
#define AT_EMPTY_PATH    POSIX_AT_EMPTY_PATH
#define F_OK             POSIX_F_OK
#define X_OK             POSIX_X_OK
#define W_OK             POSIX_W_OK
#define R_OK             POSIX_R_OK
#endif
#ifndef F_DUPFD
#define F_DUPFD          POSIX_F_DUPFD
#define F_GETFD          POSIX_F_GETFD
#define F_SETFD          POSIX_F_SETFD
#define F_GETFL          POSIX_F_GETFL
#define F_SETFL          POSIX_F_SETFL
#define F_GETLK          POSIX_F_GETLK
#define F_SETLK          POSIX_F_SETLK
#define F_SETLKW         POSIX_F_SETLKW
#define F_SETOWN         POSIX_F_SETOWN
#define F_GETOWN         POSIX_F_GETOWN
#define F_DUPFD_CLOEXEC  POSIX_F_DUPFD_CLOEXEC
#define FD_CLOEXEC       POSIX_FD_CLOEXEC
#endif
#ifndef POLLIN
#define POLLIN      POSIX_POLLIN
#define POLLPRI     POSIX_POLLPRI
#define POLLOUT     POSIX_POLLOUT
#define POLLERR     POSIX_POLLERR
#define POLLHUP     POSIX_POLLHUP
#define POLLNVAL    POSIX_POLLNVAL
#define POLLRDNORM  POSIX_POLLRDNORM
#define POLLRDBAND  POSIX_POLLRDBAND
#define POLLWRNORM  POSIX_POLLWRNORM
#define POLLWRBAND  POSIX_POLLWRBAND
#define POLLRDHUP   POSIX_POLLRDHUP
#endif
#ifndef DT_UNKNOWN
#define DT_UNKNOWN  POSIX_DT_UNKNOWN
#define DT_FIFO     POSIX_DT_FIFO
#define DT_CHR      POSIX_DT_CHR
#define DT_DIR      POSIX_DT_DIR
#define DT_BLK      POSIX_DT_BLK
#define DT_REG      POSIX_DT_REG
#define DT_LNK      POSIX_DT_LNK
#define DT_SOCK     POSIX_DT_SOCK
#endif
#ifndef TCGETS
#define TCGETS      POSIX_TCGETS
#define TCSETS      POSIX_TCSETS
#define TCSETSW     POSIX_TCSETSW
#define TCSETSF     POSIX_TCSETSF
#define TCFLSH      POSIX_TCFLSH
#define TIOCGPGRP   POSIX_TIOCGPGRP
#define TIOCSPGRP   POSIX_TIOCSPGRP
#define TIOCGWINSZ  POSIX_TIOCGWINSZ
#define TIOCSWINSZ  POSIX_TIOCSWINSZ
#define FIONREAD    POSIX_FIONREAD
#define FIONBIO     POSIX_FIONBIO
#define NCCS        POSIX_NCCS
#endif
#ifndef SEEK_SET
#define SEEK_SET  POSIX_SEEK_SET
#define SEEK_CUR  POSIX_SEEK_CUR
#define SEEK_END  POSIX_SEEK_END
#define SEEK_DATA POSIX_SEEK_DATA
#define SEEK_HOLE POSIX_SEEK_HOLE
#endif
#ifndef S_IFMT
#define S_IFMT   POSIX_S_IFMT
#define S_IFSOCK POSIX_S_IFSOCK
#define S_IFLNK  POSIX_S_IFLNK
#define S_IFREG  POSIX_S_IFREG
#define S_IFBLK  POSIX_S_IFBLK
#define S_IFDIR  POSIX_S_IFDIR
#define S_IFCHR  POSIX_S_IFCHR
#define S_IFIFO  POSIX_S_IFIFO
#define S_ISUID  POSIX_S_ISUID
#define S_ISGID  POSIX_S_ISGID
#define S_ISVTX  POSIX_S_ISVTX
#define S_IRWXU  POSIX_S_IRWXU
#define S_IRWXG  POSIX_S_IRWXG
#define S_IRWXO  POSIX_S_IRWXO
#define S_ISREG(m)  POSIX_S_ISREG(m)
#define S_ISDIR(m)  POSIX_S_ISDIR(m)
#define S_ISCHR(m)  POSIX_S_ISCHR(m)
#define S_ISFIFO(m) POSIX_S_ISFIFO(m)
#define S_ISSOCK(m) POSIX_S_ISSOCK(m)
#endif
#ifndef GRND_NONBLOCK
#define GRND_NONBLOCK POSIX_GRND_NONBLOCK
#define GRND_RANDOM   POSIX_GRND_RANDOM
#define GRND_INSECURE POSIX_GRND_INSECURE
#endif
#ifndef PROT_READ
#define PROT_NONE  POSIX_PROT_NONE
#define PROT_READ  POSIX_PROT_READ
#define PROT_WRITE POSIX_PROT_WRITE
#define PROT_EXEC  POSIX_PROT_EXEC
#endif
#ifndef MAP_SHARED
#define MAP_SHARED    POSIX_MAP_SHARED
#define MAP_PRIVATE   POSIX_MAP_PRIVATE
#define MAP_FIXED     POSIX_MAP_FIXED
#define MAP_ANONYMOUS POSIX_MAP_ANONYMOUS
#define MAP_ANON      POSIX_MAP_ANONYMOUS
#define MAP_NORESERVE POSIX_MAP_NORESERVE
#define MAP_FAILED    POSIX_MAP_FAILED
#endif
#ifndef SIGHUP
#define SIGHUP    POSIX_SIGHUP
#define SIGINT    POSIX_SIGINT
#define SIGQUIT   POSIX_SIGQUIT
#define SIGILL    POSIX_SIGILL
#define SIGTRAP   POSIX_SIGTRAP
#define SIGABRT   POSIX_SIGABRT
#define SIGBUS    POSIX_SIGBUS
#define SIGFPE    POSIX_SIGFPE
#define SIGKILL   POSIX_SIGKILL
#define SIGUSR1   POSIX_SIGUSR1
#define SIGSEGV   POSIX_SIGSEGV
#define SIGUSR2   POSIX_SIGUSR2
#define SIGPIPE   POSIX_SIGPIPE
#define SIGALRM   POSIX_SIGALRM
#define SIGTERM   POSIX_SIGTERM
#define SIGSTKFLT POSIX_SIGSTKFLT
#define SIGCHLD   POSIX_SIGCHLD
#define SIGCONT   POSIX_SIGCONT
#define SIGSTOP   POSIX_SIGSTOP
#define SIGTSTP   POSIX_SIGTSTP
#define SIGTTIN   POSIX_SIGTTIN
#define SIGTTOU   POSIX_SIGTTOU
#define SIGURG    POSIX_SIGURG
#define SIGXCPU   POSIX_SIGXCPU
#define SIGXFSZ   POSIX_SIGXFSZ
#define SIGVTALRM POSIX_SIGVTALRM
#define SIGPROF   POSIX_SIGPROF
#define SIGWINCH  POSIX_SIGWINCH
#define SIGIO     POSIX_SIGIO
#define SIGPWR    POSIX_SIGPWR
#define SIGSYS    POSIX_SIGSYS
#define NSIG      POSIX_NSIG
#define SIG_DFL   POSIX_SIG_DFL
#define SIG_IGN   POSIX_SIG_IGN
#define SIG_ERR   POSIX_SIG_ERR
#define SA_NOCLDSTOP POSIX_SA_NOCLDSTOP
#define SA_NOCLDWAIT POSIX_SA_NOCLDWAIT
#define SA_SIGINFO   POSIX_SA_SIGINFO
#define SA_ONSTACK   POSIX_SA_ONSTACK
#define SA_RESTART   POSIX_SA_RESTART
#define SA_NODEFER   POSIX_SA_NODEFER
#define SA_RESETHAND POSIX_SA_RESETHAND
#define SIG_BLOCK    POSIX_SIG_BLOCK
#define SIG_UNBLOCK  POSIX_SIG_UNBLOCK
#define SIG_SETMASK  POSIX_SIG_SETMASK
#ifndef SI_USER
#define SI_USER     POSIX_SI_USER
#endif
#ifndef SI_KERNEL
#define SI_KERNEL   POSIX_SI_KERNEL
#endif
#ifndef SI_QUEUE
#define SI_QUEUE    POSIX_SI_QUEUE
#endif
#ifndef SI_TIMER
#define SI_TIMER    POSIX_SI_TIMER
#endif
#ifndef SI_MESGQ
#define SI_MESGQ    POSIX_SI_MESGQ
#endif
#ifndef SI_ASYNCIO
#define SI_ASYNCIO  POSIX_SI_ASYNCIO
#endif
#ifndef SI_SIGIO
#define SI_SIGIO    POSIX_SI_SIGIO
#endif
#ifndef SI_TKILL
#define SI_TKILL    POSIX_SI_TKILL
#endif
#ifndef RLIM_INFINITY
#define RLIM_INFINITY POSIX_RLIM_INFINITY
#define RLIMIT_CPU        POSIX_RLIMIT_CPU
#define RLIMIT_FSIZE      POSIX_RLIMIT_FSIZE
#define RLIMIT_DATA       POSIX_RLIMIT_DATA
#define RLIMIT_STACK      POSIX_RLIMIT_STACK
#define RLIMIT_CORE       POSIX_RLIMIT_CORE
#define RLIMIT_RSS        POSIX_RLIMIT_RSS
#define RLIMIT_NPROC      POSIX_RLIMIT_NPROC
#define RLIMIT_NOFILE     POSIX_RLIMIT_NOFILE
#define RLIMIT_MEMLOCK    POSIX_RLIMIT_MEMLOCK
#define RLIMIT_AS         POSIX_RLIMIT_AS
#define RLIMIT_LOCKS      POSIX_RLIMIT_LOCKS
#define RLIMIT_SIGPENDING POSIX_RLIMIT_SIGPENDING
#define RLIMIT_MSGQUEUE   POSIX_RLIMIT_MSGQUEUE
#define RLIMIT_NICE       POSIX_RLIMIT_NICE
#define RLIMIT_RTPRIO     POSIX_RLIMIT_RTPRIO
#define RLIMIT_RTTIME     POSIX_RLIMIT_RTTIME
#define RLIMIT_NLIMITS    POSIX_RLIMIT_NLIMITS
#endif
#ifndef WNOHANG
#define WNOHANG     POSIX_WNOHANG
#define WUNTRACED   POSIX_WUNTRACED
#define WSTOPPED    POSIX_WSTOPPED
#define WEXITED     POSIX_WEXITED
#define WCONTINUED  POSIX_WCONTINUED
#define WNOWAIT     POSIX_WNOWAIT
#define WNOTHREAD   POSIX_WNOTHREAD
#define WALL        POSIX_WALL
#endif
#ifndef P_ALL
#define P_ALL       POSIX_P_ALL
#define P_PID       POSIX_P_PID
#define P_PGID      POSIX_P_PGID
#define P_PIDFD     POSIX_P_PIDFD
#endif
#ifndef CLD_EXITED
#define CLD_EXITED    POSIX_CLD_EXITED
#define CLD_KILLED    POSIX_CLD_KILLED
#define CLD_DUMPED    POSIX_CLD_DUMPED
#define CLD_TRAPPED   POSIX_CLD_TRAPPED
#define CLD_STOPPED   POSIX_CLD_STOPPED
#define CLD_CONTINUED POSIX_CLD_CONTINUED
#endif
#endif

// ---------------------------------------------------------------------------
// Pure helpers (host-testable)
// ---------------------------------------------------------------------------
static inline int posix_clock_supported(int clock_id) {
    return clock_id == POSIX_CLOCK_REALTIME ||
           clock_id == POSIX_CLOCK_MONOTONIC ||
           clock_id == POSIX_CLOCK_MONOTONIC_RAW ||
           clock_id == POSIX_CLOCK_BOOTTIME;
}

static inline int posix_timespec_valid(const posix_timespec_t *ts) {
    if (!ts) return 0;
    return ts->tv_sec >= 0 && ts->tv_nsec >= 0 &&
           ts->tv_nsec < 1000000000LL;
}

static inline int posix_timespec_to_ns(const posix_timespec_t *ts,
                                       uint64_t *out_ns) {
    if (!posix_timespec_valid(ts) || !out_ns) return -POSIX_EINVAL;
    if ((uint64_t)ts->tv_sec > (uint64_t)(INT64_MAX / 1000000000LL))
        return -POSIX_EOVERFLOW;
    uint64_t sec_ns = (uint64_t)ts->tv_sec * 1000000000ULL;
    if (sec_ns > (uint64_t)INT64_MAX - (uint64_t)ts->tv_nsec)
        return -POSIX_EOVERFLOW;
    *out_ns = sec_ns + (uint64_t)ts->tv_nsec;
    return 0;
}

static inline void posix_timespec_from_ns(uint64_t ns,
                                          posix_timespec_t *out) {
    if (!out) return;
    out->tv_sec = (posix_time_t)(ns / 1000000000ULL);
    out->tv_nsec = (int64_t)(ns % 1000000000ULL);
}

// Convert an absolute deadline on a clock whose current value is `clock_now`
// into an absolute deadline on the monotonic clock whose current value is
// `mono_now` (the timescale the scheduler sleeps on). Returns 1 with
// *mono_deadline set, 0 when the deadline has already expired, or -errno.
static inline int posix_abs_deadline_to_mono(uint64_t clock_now,
                                             uint64_t mono_now,
                                             uint64_t abs_ns,
                                             uint64_t *mono_deadline) {
    if (!mono_deadline) return -POSIX_EINVAL;
    if (abs_ns <= clock_now) return 0;
    uint64_t delta = abs_ns - clock_now;
    if (mono_now > UINT64_MAX - delta) return -POSIX_EOVERFLOW;
    *mono_deadline = mono_now + delta;
    return 1;
}

static inline void posix_timespec_from_ticks(uint64_t ticks, uint64_t freq,
                                             posix_timespec_t *out) {
    if (!out) return;
    if (freq == 0) freq = 1;
    // Keep rem*1e9 inside uint64 for sane hardware counter frequencies; the
    // clamp only affects synthetic test frequencies above 1 GHz.
    if (freq > 1000000000ULL) freq = 1000000000ULL;
    uint64_t sec = ticks / freq;
    uint64_t rem = ticks % freq;
    out->tv_sec = (posix_time_t)sec;
    out->tv_nsec = (int64_t)((rem * 1000000000ULL) / freq);
}

// Resolve a POSIX lseek() target from a non-negative current offset, file
// size, signed offset and whence. Returns 0 on success and stores the new
// non-negative offset, or a negative POSIX errno on failure.
static inline int posix_seek_apply(uint64_t current, int64_t size,
                                   int64_t offset, int whence,
                                   int64_t *out_offset) {
    if (!out_offset) return -POSIX_EINVAL;
    if (current > (uint64_t)INT64_MAX) return -POSIX_EOVERFLOW;

    int64_t base;
    if (whence == POSIX_SEEK_SET) {
        base = 0;
    } else if (whence == POSIX_SEEK_CUR) {
        base = (int64_t)current;
    } else if (whence == POSIX_SEEK_END) {
        base = size;
    } else {
        return -POSIX_EINVAL;
    }

    if (offset > 0 && base > INT64_MAX - offset)
        return -POSIX_EOVERFLOW;
    if (offset < 0 && base < INT64_MIN - offset)
        return -POSIX_EOVERFLOW;
    int64_t result = base + offset;
    if (result < 0) return -POSIX_EINVAL;
    *out_offset = result;
    return 0;
}

static inline void posix_stat_clear(posix_stat_t *st) {
    if (!st) return;
    uint8_t *bytes = (uint8_t *)st;
    for (size_t i = 0; i < sizeof(*st); i++) bytes[i] = 0;
}

static inline void posix_stat_set(posix_stat_t *st, uint64_t dev,
                                  uint64_t ino, uint32_t mode,
                                  uint32_t nlink, uint32_t uid, uint32_t gid,
                                  int64_t size) {
    if (!st) return;
    posix_stat_clear(st);
    st->st_dev = dev;
    st->st_ino = ino;
    st->st_mode = mode;
    st->st_nlink = nlink;
    st->st_uid = uid;
    st->st_gid = gid;
    st->st_size = size;
    st->st_blksize = 512;
    st->st_blocks = size > 0 ? (size + 511) / 512 : 0;
}

static inline void posix_stat_set_time(posix_stat_t *st, posix_time_t sec,
                                       int64_t nsec) {
    if (!st) return;
    st->st_atim.tv_sec = sec;
    st->st_atim.tv_nsec = nsec;
    st->st_mtim.tv_sec = sec;
    st->st_mtim.tv_nsec = nsec;
    st->st_ctim.tv_sec = sec;
    st->st_ctim.tv_nsec = nsec;
}

static inline int posix_getrandom_flags_valid(unsigned int flags) {
    return (flags & ~POSIX_GRND_ALL) == 0;
}

// ---------------------------------------------------------------------------
// poll(2) and getdents64(2)
// ---------------------------------------------------------------------------
#define POSIX_POLLIN      0x0001
#define POSIX_POLLPRI     0x0002
#define POSIX_POLLOUT     0x0004
#define POSIX_POLLERR     0x0008
#define POSIX_POLLHUP     0x0010
#define POSIX_POLLNVAL    0x0020
#define POSIX_POLLRDNORM  0x0040
#define POSIX_POLLRDBAND  0x0080
#define POSIX_POLLWRNORM  0x0100
#define POSIX_POLLWRBAND  0x0200
#define POSIX_POLLRDHUP   0x2000

// Events a caller may request. ERR/HUP/NVAL are always reported regardless of
// the requested set, as on Linux.
#define POSIX_POLL_REQUESTED (POSIX_POLLIN | POSIX_POLLPRI | POSIX_POLLOUT | \
                              POSIX_POLLRDNORM | POSIX_POLLRDBAND |         \
                              POSIX_POLLWRNORM | POSIX_POLLWRBAND |         \
                              POSIX_POLLRDHUP)

typedef struct {
    int   fd;
    short events;
    short revents;
} posix_pollfd_t;

#define POSIX_DT_UNKNOWN 0
#define POSIX_DT_FIFO    1
#define POSIX_DT_CHR     2
#define POSIX_DT_DIR     4
#define POSIX_DT_BLK     6
#define POSIX_DT_REG     8
#define POSIX_DT_LNK     10
#define POSIX_DT_SOCK    12

// Linux `struct linux_dirent64`: d_ino, d_off, d_reclen, d_type, d_name[].
// The record is 8-byte aligned; d_reclen covers the whole record.
typedef struct {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
} posix_dirent64_t;

#define POSIX_DIRENT64_NAME_OFF 19

// Total record size for a name of `name_len` bytes (without the NUL), padded
// to the 8-byte alignment the Linux ABI requires.
static inline uint16_t posix_dirent64_reclen(uint32_t name_len) {
    uint32_t raw = POSIX_DIRENT64_NAME_OFF + name_len + 1;
    return (uint16_t)((raw + 7u) & ~7u);
}

// ---------------------------------------------------------------------------
// readv/writev scatter-gather I/O
// ---------------------------------------------------------------------------
#define POSIX_IOV_MAX 1024

typedef struct {
    void  *iov_base;
    size_t iov_len;
} posix_iovec_t;

// User address-space bounds (mirrors the kernel's USER_CODE_BASE/USER_VA_LIMIT).
#define POSIX_USER_CODE_BASE 0x0000000000010000ULL
#define POSIX_USER_VA_LIMIT  0x0000800000000000ULL

// True when [base, base+len) can lie inside the user address space. This does
// not prove the pages are mapped; it only rejects obviously bogus pointers.
static inline int posix_user_range_ok(uint64_t base, size_t len) {
    if (len == 0) return 1;
    if (base < POSIX_USER_CODE_BASE || base >= POSIX_USER_VA_LIMIT) return 0;
    return (uint64_t)len <= POSIX_USER_VA_LIMIT - base;
}

// Validate a scatter-gather vector before any data is transferred. Returns 0
// on success (with *total set to the summed length), -EINVAL for a bad count
// or a null `total`, -EFAULT for a null vector carrying segments, and
// -EOVERFLOW when the summed length exceeds SSIZE_MAX.
static inline int posix_iovec_validate(const posix_iovec_t *iov, int iovcnt,
                                       size_t *total) {
    if (!total) return -POSIX_EINVAL;
    if (iovcnt < 0 || iovcnt > POSIX_IOV_MAX) return -POSIX_EINVAL;
    if (iovcnt == 0) {
        *total = 0;
        return 0;
    }
    if (!iov) return -POSIX_EFAULT;
    size_t sum = 0;
    for (int i = 0; i < iovcnt; i++) {
        if ((uint64_t)iov[i].iov_len > (uint64_t)INT64_MAX - sum)
            return -POSIX_EOVERFLOW;
        sum += iov[i].iov_len;
    }
    *total = sum;
    return 0;
}

// Anonymous private mmap validation. Shared, fixed and file-backed mappings
// are intentionally not supported by the first mmap increment.
static inline int posix_mmap_flags_supported(int flags) {
    if ((flags & ~(POSIX_MAP_PRIVATE | POSIX_MAP_ANONYMOUS |
                   POSIX_MAP_NORESERVE)) != 0)
        return 0;
    return (flags & POSIX_MAP_PRIVATE) && (flags & POSIX_MAP_ANONYMOUS);
}

// File-backed mappings are MAP_PRIVATE only: the kernel snapshots the file
// into private pages, so writes never reach the file and MAP_SHARED (which
// would need a page cache) is rejected.
static inline int posix_mmap_file_flags_supported(int flags) {
    if ((flags & ~(POSIX_MAP_PRIVATE | POSIX_MAP_ANONYMOUS |
                   POSIX_MAP_NORESERVE)) != 0)
        return 0;
    return (flags & POSIX_MAP_PRIVATE) != 0;
}

static inline int posix_mmap_prot_valid(int prot) {
    if (prot & ~(POSIX_PROT_READ | POSIX_PROT_WRITE | POSIX_PROT_EXEC))
        return 0;
    // The kernel's W^X invariant rejects writable+executable user mappings.
    return !((prot & POSIX_PROT_WRITE) && (prot & POSIX_PROT_EXEC));
}

// ------------------------------------------------------------------
// clone(2) flags (Linux AArch64 values).
// ------------------------------------------------------------------
#define POSIX_CLONE_VM              0x00000100
#define POSIX_CLONE_FS              0x00000200
#define POSIX_CLONE_FILES           0x00000400
#define POSIX_CLONE_SIGHAND         0x00000800
#define POSIX_CLONE_PTRACE          0x00002000
#define POSIX_CLONE_VFORK           0x00004000
#define POSIX_CLONE_PARENT          0x00008000
#define POSIX_CLONE_THREAD          0x00010000
#define POSIX_CLONE_NEWNS           0x00020000
#define POSIX_CLONE_SYSVSEM         0x00040000
#define POSIX_CLONE_SETTLS          0x00080000
#define POSIX_CLONE_PARENT_SETTID   0x00100000
#define POSIX_CLONE_CHILD_CLEARTID  0x00200000
#define POSIX_CLONE_DETACHED        0x00400000
#define POSIX_CLONE_UNTRACED        0x00800000
#define POSIX_CLONE_CHILD_SETTID    0x01000000

// The thread flags this kernel implements (musl's pthread_create passes all of
// them except CLONE_CHILD_SETTID, which is accepted too).
#define POSIX_CLONE_THREAD_FLAGS                                            \
    (POSIX_CLONE_VM | POSIX_CLONE_FS | POSIX_CLONE_FILES |                  \
     POSIX_CLONE_SIGHAND | POSIX_CLONE_THREAD | POSIX_CLONE_SYSVSEM |       \
     POSIX_CLONE_SETTLS | POSIX_CLONE_PARENT_SETTID |                       \
     POSIX_CLONE_CHILD_SETTID | POSIX_CLONE_CHILD_CLEARTID |                \
     POSIX_CLONE_DETACHED)

// ------------------------------------------------------------------
// futex(2) operations.
// ------------------------------------------------------------------
#define POSIX_FUTEX_WAIT            0
#define POSIX_FUTEX_WAKE            1
#define POSIX_FUTEX_FD              2
#define POSIX_FUTEX_REQUEUE         3
#define POSIX_FUTEX_CMP_REQUEUE     4
#define POSIX_FUTEX_WAKE_OP         5
#define POSIX_FUTEX_LOCK_PI         6
#define POSIX_FUTEX_UNLOCK_PI       7
#define POSIX_FUTEX_TRYLOCK_PI      8
#define POSIX_FUTEX_WAIT_BITSET     9
#define POSIX_FUTEX_WAKE_BITSET     10
#define POSIX_FUTEX_WAIT_REQUEUE_PI 11
#define POSIX_FUTEX_CMP_REQUEUE_PI  12
#define POSIX_FUTEX_PRIVATE_FLAG    128
#define POSIX_FUTEX_CLOCK_REALTIME  256
#define POSIX_FUTEX_CMD_MASK        127
#define POSIX_FUTEX_BITSET_MATCH_ANY 0xFFFFFFFFu

// Robust futexes: the low 30 bits of the word hold the owner's tid. The
// kernel sets OWNER_DIED when the owner exits without unlocking, and keeps
// WAITERS so the next lock can tell whether a futex wake is needed.
#define POSIX_FUTEX_TID_MASK        0x3FFFFFFFu
#define POSIX_FUTEX_OWNER_DIED      0x40000000u
#define POSIX_FUTEX_WAITERS         0x80000000u

static inline int posix_page_round_up(uint64_t len, uint64_t page_size,
                                      uint64_t *out) {
    if (!out || page_size == 0 || (page_size & (page_size - 1)) != 0)
        return -POSIX_EINVAL;
    if (len > UINT64_MAX - (page_size - 1))
        return -POSIX_EOVERFLOW;
    *out = (len + page_size - 1) & ~(page_size - 1);
    return 0;
}

#endif
