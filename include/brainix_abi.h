// BrainixKernel — brainix_abi.h
//
// The frozen user/kernel ABI contract (Roadmap 2.0 item 6).
//
// This header is the authoritative table for the syscall numbers and the
// capability constants a user program or libc may rely on. The kernel and
// userland implementation headers (src/syscall.h, user/user.h) are checked
// against it by scripts/check-abi.sh, and scripts/abi-frozen.txt pins the
// table for release-to-release diffs.
//
// Stability policy
// ----------------
// * A syscall number, once published in a released ABI version, is never
//   reused for a different operation.
// * New syscalls are appended with a new number and a minor version bump.
// * A breaking change to an existing call's semantics or a published struct
//   layout requires a major version bump and a migration note in docs/ABI.md.
// * The legacy calls (0-88) keep their historical return conventions:
//   (uint64_t)-1 / -2. The POSIX-shaped calls (89+) return a negative errno,
//   except clock_nanosleep, which returns the error number itself.
//
// Keep this header freestanding: it must compile for both the kernel and the
// userland (no libc, no kernel-private types).

#ifndef BRAINIX_ABI_H
#define BRAINIX_ABI_H

#include <stdint.h>
#include <posix_abi.h>
#include <ipc_ring_proto.h>

// Capability rights/types and service authority structures are published in
// <cap.h> and <service.h>. They are deliberately not included here: userland
// wrappers in user/user.h use the same names (cap_derive/cap_revoke/...) with
// a different signature, and the two declarations cannot coexist in one
// translation unit. scripts/check-abi.sh still verifies that the capability
// constants in <cap.h> match the frozen snapshot.

// Version of the published ABI. Bump MAJOR for a breaking change, MINOR for a
// backward-compatible addition, PATCH for documentation/errata only.
#define BRAINIX_ABI_VERSION_MAJOR 2
#define BRAINIX_ABI_VERSION_MINOR 3
#define BRAINIX_ABI_VERSION_PATCH 0
#define BRAINIX_ABI_VERSION \
    ((BRAINIX_ABI_VERSION_MAJOR << 16) | BRAINIX_ABI_VERSION_MINOR)

// Highest syscall number defined below (the table is sparse: Linux-compatible
// numbers such as SYS_GET_ROBUST_LIST = 274 sit above the Brainix range).
#define BRAINIX_ABI_SYS_MAX 274

// Return-convention markers, for documentation and static analysis.
#define BRAINIX_ABI_RET_LEGACY  0   // (uint64_t)-1 / IPC_EAGAIN on failure
#define BRAINIX_ABI_RET_ERRNO   1   // negative -errno on failure
#define BRAINIX_ABI_RET_DIRECT  2   // returns the error number itself

// ------------------------------------------------------------------
// Syscall numbers (frozen).
// ------------------------------------------------------------------
#define SYS_WRITE                0
#define SYS_EXIT                 1
#define SYS_YIELD                2
#define SYS_READ                 3
#define SYS_CLOSE                5
#define SYS_BRK                  6
#define SYS_EXEC                 7
#define SYS_FORK                 8
#define SYS_WAIT                 9
#define SYS_READDIR              10
#define SYS_PIPE                 11
#define SYS_DUP2                 12
#define SYS_SOCKET               13
#define SYS_SENDTO               14
#define SYS_RECVFROM             15
#define SYS_BIND                 16
#define SYS_CONNECT              17
#define SYS_SEND                 18
#define SYS_RECV                 19
#define SYS_IPC_PAIR             20
#define SYS_IPC_SEND             21
#define SYS_IPC_RECV             22
#define SYS_GETUID               23
#define SYS_GETEUID              24
#define SYS_GETGID               25
#define SYS_GETEGID              26
#define SYS_GETGROUPS            27
#define SYS_SETGROUPS            28
#define SYS_CHMOD                29
#define SYS_CHOWN                30
#define SYS_IPC_MAP              31
#define SYS_IPC_SEND_WAIT        32
#define SYS_IPC_RECV_WAIT        33
#define SYS_IPC_SEND_ENDPOINT    34
#define SYS_IPC_RECV_ENDPOINT    35
#define SYS_IPC_PAIR_RIGHTS      36
#define SYS_FD_RESTRICT          37
#define SYS_IPC_SEND_FILE        38
#define SYS_IPC_RECV_FILE        39
#define SYS_OPEN_BACKEND         40
#define SYS_VFS_FD               41
#define SYS_IPC_SEND_VFS         42
#define SYS_IPC_RECV_VFS         43
#define SYS_CAP_DERIVE           44
#define SYS_CAP_REVOKE           45
#define SYS_CAP_DELETE           46
#define SYS_CAP_RIGHTS           47
#define SYS_DEV_ACCESS           48
#define SYS_CRYPTO_GEN           49
#define SYS_CRYPTO_MAC           50
#define SYS_CRYPTO_VERIFY        51
#define SYS_CRYPTO_ENCRYPT       52
#define SYS_CRYPTO_DECRYPT       53
#define SYS_CRYPTO_DESTROY       54
#define SYS_SBUF_CREATE          55
#define SYS_SBUF_MAP             56
#define SYS_SBUF_UNMAP           57
#define SYS_SBUF_ACCESS          58
#define SYS_SBUF_DESTROY         59
#define SYS_GETCPU               60
#define SYS_DEV_MAP              61
#define SYS_DEV_UNMAP            62
#define SYS_DEV_IRQ_REGISTER     63
#define SYS_DEV_IRQ_COUNT        64
#define SYS_SERVICE_GEN          65
#define SYS_CAP_FIND             66
#define SYS_DEV_LOG              67
#define SYS_NET_RING_REGISTER    68
#define SYS_NET_CTRL_GET         69
#define SYS_BLK_RING_REGISTER    70
#define SYS_BLK_CTRL_GET         71
#define SYS_CAP_FIND_N           72
#define SYS_INPUT_CTRL_GET       73
#define SYS_INPUT_RING_REGISTER  74
#define SYS_GPU_CTRL_GET         75
#define SYS_GPU_RING_REGISTER    76
#define SYS_DRV_CRASH_ARM        77
#define SYS_DRV_CRASH_POLL       78
#define SYS_CAP_PA               79
#define SYS_GPU_PRESENT          80
#define SYS_GPU_FB_MAP           81
#define SYS_IPC_RING_CREATE      82
#define SYS_IPC_RING_MAP         83
#define SYS_IPC_RING_UNMAP       84
#define SYS_IPC_RING_INFO        85
#define SYS_IPC_RING_NOTIFY      86
#define SYS_IPC_RING_WAIT        87
#define SYS_IPC_RING_DESTROY     88
#define SYS_GETPID               89
#define SYS_GETPPID              90
#define SYS_LSEEK                91
#define SYS_STAT                 92
#define SYS_FSTAT                93
#define SYS_UNAME                94
#define SYS_CLOCK_GETTIME        95
#define SYS_CLOCK_GETRES         96
#define SYS_GETRANDOM            97
#define SYS_NANOSLEEP            98
#define SYS_MMAP                 99
#define SYS_MUNMAP               100
#define SYS_MPROTECT             101
#define SYS_RT_SIGACTION         102
#define SYS_RT_SIGPROCMASK       103
#define SYS_KILL                 104
#define SYS_RT_SIGRETURN         105
#define SYS_CLOCK_NANOSLEEP      106
#define SYS_FCNTL                107
#define SYS_IOCTL                108
#define SYS_READV                109
#define SYS_WRITEV               110
#define SYS_GETCWD               111
#define SYS_ACCESS               112
#define SYS_OPENAT               113
#define SYS_POSIX_READ           114
#define SYS_POSIX_WRITE          115
#define SYS_POSIX_CLOSE          116
#define SYS_EXIT_GROUP           117
#define SYS_FSTATAT              118
#define SYS_SET_TID_ADDRESS      119
#define SYS_DUP3                 120
#define SYS_PIPE2                121
#define SYS_DUP                  122
#define SYS_TKILL                123
#define SYS_FUTEX                124
#define SYS_GETITIMER            125
#define SYS_SETITIMER            126
#define SYS_SET_ROBUST_LIST      127
#define SYS_SCHED_SETSCHEDULER   128
#define SYS_SCHED_GETSCHEDULER   129
#define SYS_SCHED_GETPARAM       130
#define SYS_RT_SIGQUEUEINFO      131
#define SYS_FACCESSAT            132
#define SYS_GETDENTS64           133
#define SYS_UNLINKAT             134
#define SYS_POLL                 135
#define SYS_PPOLL                136
#define SYS_WAIT4                137
#define SYS_WAITID               138
#define SYS_CLONE                139
#define SYS_POSIX_GETUID         140
#define SYS_POSIX_GETEUID        141
#define SYS_POSIX_GETGID         142
#define SYS_POSIX_GETEGID        143
#define SYS_GETTID               144
#define SYS_GETPGID              145
#define SYS_SETPGID              146
#define SYS_SETSID               147
#define SYS_GETSID               148
#define SYS_GETRLIMIT            149
#define SYS_SETRLIMIT            150
#define SYS_PRLIMIT64            151
#define SYS_UMASK                152
#define SYS_FTRUNCATE            153
#define SYS_TRUNCATE             154
#define SYS_FSYNC                155
#define SYS_FDATASYNC            156
#define SYS_SYNC                 157
#define SYS_RENAMEAT             158
#define SYS_RENAMEAT2            159
#define SYS_FCHMOD               160
#define SYS_FCHMODAT             161
#define SYS_FCHOWN               162
#define SYS_FCHOWNAT             163
#define SYS_UTIMENSAT            164
#define SYS_STATFS               165
#define SYS_FSTATFS              166
#define SYS_MKDIRAT              167
#define SYS_LINKAT               168
#define SYS_SYMLINKAT            169
#define SYS_READLINKAT           170
#define SYS_CHDIR                171
#define SYS_FCHDIR               172
#define SYS_GETRUSAGE            173
#define SYS_TIMES                174
#define SYS_POSIX_GETGROUPS      175
#define SYS_SIGALTSTACK          176
#define SYS_GETPRIORITY          177
#define SYS_SETPRIORITY          178
#define SYS_SCHED_GETAFFINITY    179
#define SYS_SCHED_SETAFFINITY    180
#define SYS_EXECVE               181
#define SYS_SMMU_FAULT_ARM       182
#define SYS_SMMU_FAULT_POLL      183
// Telemetry / read-only introspection (BKOS System Monitor and the Crypto
// Vault & Capabilities window). See <sysinfo_abi.h>.
#define SYS_SYSINFO              184
#define SYS_PROCINFO             185
#define SYS_CAPINFO              186
// Framebuffer damage/geometry for the EL0 compositor (see <fb_abi.h>).
#define SYS_FB_INFO              187
#define SYS_BLK_WAIT             188
#define SYS_GET_ROBUST_LIST      274

#endif // BRAINIX_ABI_H
