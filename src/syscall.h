// BrainixKernel — syscall.h
#ifndef BRAINIX_SYSCALL_H
#define BRAINIX_SYSCALL_H

#include <stdint.h>

#define SYS_WRITE    0
#define SYS_EXIT     1
#define SYS_YIELD    2
#define SYS_READ     3
#define SYS_CLOSE    5
#define SYS_BRK      6
#define SYS_EXEC     7
#define SYS_FORK     8
#define SYS_WAIT     9
#define SYS_READDIR  10
#define SYS_PIPE     11
#define SYS_DUP2     12
#define SYS_SOCKET   13
#define SYS_SENDTO   14
#define SYS_RECVFROM 15
#define SYS_BIND     16
#define SYS_CONNECT  17
#define SYS_SEND     18
#define SYS_RECV     19
#define SYS_IPC_PAIR 20
#define SYS_IPC_SEND 21
#define SYS_IPC_RECV 22
#define SYS_GETUID   23
#define SYS_GETEUID  24
#define SYS_GETGID   25
#define SYS_GETEGID  26
#define SYS_GETGROUPS 27
#define SYS_SETGROUPS 28
#define SYS_CHMOD     29
#define SYS_CHOWN     30
#define SYS_IPC_MAP   31
#define SYS_IPC_SEND_WAIT 32
#define SYS_IPC_RECV_WAIT 33
#define SYS_IPC_SEND_ENDPOINT 34
#define SYS_IPC_RECV_ENDPOINT 35
#define SYS_IPC_PAIR_RIGHTS 36
#define SYS_FD_RESTRICT 37
#define SYS_IPC_SEND_FILE 38
#define SYS_IPC_RECV_FILE 39
#define SYS_OPEN_BACKEND  40
#define SYS_VFS_FD        41
#define SYS_IPC_SEND_VFS  42
#define SYS_IPC_RECV_VFS  43
#define SYS_CAP_DERIVE    44
#define SYS_CAP_REVOKE    45
#define SYS_CAP_DELETE    46
#define SYS_CAP_RIGHTS    47
#define SYS_DEV_ACCESS    48
#define SYS_CRYPTO_GEN    49
#define SYS_CRYPTO_MAC    50
#define SYS_CRYPTO_VERIFY 51
#define SYS_CRYPTO_ENCRYPT 52
#define SYS_CRYPTO_DECRYPT 53
#define SYS_CRYPTO_DESTROY 54
#define SYS_SBUF_CREATE    55
#define SYS_SBUF_MAP       56
#define SYS_SBUF_UNMAP     57
#define SYS_SBUF_ACCESS    58
#define SYS_SBUF_DESTROY   59
#define SYS_GETCPU         60
#define SYS_DEV_MAP        61
#define SYS_DEV_UNMAP      62
#define SYS_DEV_IRQ_REGISTER 63
#define SYS_DEV_IRQ_COUNT  64
#define SYS_SERVICE_GEN    65
#define SYS_CAP_FIND       66
#define SYS_DEV_LOG        67
#define SYS_NET_RING_REGISTER 68
#define SYS_NET_CTRL_GET     69
#define SYS_BLK_RING_REGISTER 70
#define SYS_BLK_CTRL_GET     71
#define SYS_CAP_FIND_N       72
#define SYS_INPUT_CTRL_GET   73
#define SYS_INPUT_RING_REGISTER 74
#define SYS_GPU_CTRL_GET     75
#define SYS_GPU_RING_REGISTER 76
// Present a compositor-owned buffer through gpud's atomic KMS backend
// (GPUD_REQ_KMS). args: (gpu_present_req_t *req, uint32_t len).
#define SYS_GPU_PRESENT      80
// Map the kernel-owned framebuffer (g_fb, the GUI's desktop root surface)
// read-only into the caller's address space, so the compositor can composite
// the desktop into its WSI image. args: (void *va, uint64_t len). len must
// equal the fb size; gated on CAP_TYPE_MMIO.
#define SYS_GPU_FB_MAP        81
// Zero-copy IPC ring channel (Roadmap 2.0 item 1). See src/ipc_ring.h and
// include/ipc_ring_proto.h. CREATE mints producer/consumer endpoint
// capabilities into the caller's CSpace; MAP installs the shared ring window;
// INFO/NOTIFY/WAIT/DESTROY are gated on those capabilities.
#define SYS_IPC_RING_CREATE   82
#define SYS_IPC_RING_MAP      83
#define SYS_IPC_RING_UNMAP    84
#define SYS_IPC_RING_INFO     85
#define SYS_IPC_RING_NOTIFY   86
#define SYS_IPC_RING_WAIT     87
#define SYS_IPC_RING_DESTROY  88
// POSIX/musl ABI foundation (Roadmap 2.0 item 3). New syscalls return a
// negative POSIX errno (-errno) on failure; getpid/getppid return the id.
#define SYS_GETPID            89
#define SYS_GETPPID           90
#define SYS_LSEEK             91
#define SYS_STAT              92
#define SYS_FSTAT             93
#define SYS_UNAME             94
#define SYS_CLOCK_GETTIME     95
#define SYS_CLOCK_GETRES      96
#define SYS_GETRANDOM         97
#define SYS_NANOSLEEP         98
// Anonymous private mmap arena (Roadmap 2.0 item 3 VM prerequisite for musl).
#define SYS_MMAP              99
#define SYS_MUNMAP            100
#define SYS_MPROTECT          101
// POSIX signals (Roadmap 2.0 item 3).
#define SYS_RT_SIGACTION      102
#define SYS_RT_SIGPROCMASK    103
#define SYS_KILL              104
#define SYS_RT_SIGRETURN      105
// clock_nanosleep (Roadmap 2.0 item 3); returns the error number itself.
#define SYS_CLOCK_NANOSLEEP   106
// fcntl/ioctl (Roadmap 2.0 item 3): descriptor flags, tty metadata.
#define SYS_FCNTL             107
#define SYS_IOCTL             108
// readv/writev (Roadmap 2.0 item 3): scatter-gather I/O.
#define SYS_READV             109
#define SYS_WRITEV            110
// getcwd/access/openat (Roadmap 2.0 item 3): path layer over the flat root.
#define SYS_GETCWD            111
#define SYS_ACCESS            112
#define SYS_OPENAT            113
// POSIX-shaped descriptor/process syscalls for a stock libc (Roadmap 2.0
// item 3, musl port). Unlike the legacy calls these return -errno.
#define SYS_POSIX_READ        114
#define SYS_POSIX_WRITE       115
#define SYS_POSIX_CLOSE       116
#define SYS_EXIT_GROUP        117
#define SYS_FSTATAT           118
#define SYS_SET_TID_ADDRESS   119
#define SYS_DUP3              120
#define SYS_PIPE2             121
// Linux-compat surface a stock libc (musl) references unconditionally.
#define SYS_DUP               122
#define SYS_TKILL             123
#define SYS_FUTEX             124
#define SYS_GETITIMER         125
#define SYS_SETITIMER         126
#define SYS_SET_ROBUST_LIST   127
#define SYS_GET_ROBUST_LIST   274
#define SYS_SCHED_SETSCHEDULER 128
#define SYS_SCHED_GETSCHEDULER 129
#define SYS_SCHED_GETPARAM    130
#define SYS_RT_SIGQUEUEINFO   131
#define SYS_FACCESSAT         132
// Directory and readiness surface (Roadmap 2.0 item 3): the flat root as a
// directory descriptor, entry enumeration, removal, and poll/ppoll.
#define SYS_GETDENTS64        133
#define SYS_UNLINKAT          134
#define SYS_POLL              135
#define SYS_PPOLL             136
// Child-exit reporting for a stock libc: wait4() carries the encoded status,
// waitid() the full SIGCHLD siginfo_t.
#define SYS_WAIT4             137
#define SYS_WAITID            138
// POSIX clone(): a plain process fork (SIGCHLD, no shared VM) for a stock
// libc's fork(); threads need the futex layer.
#define SYS_CLONE             139
// Identity, process groups and resource limits a stock libc queries early.
// POSIX-shaped identity calls (140-143) are distinct from the legacy 23-26
// numbers, which keep their historical return conventions.
#define SYS_POSIX_GETUID      140
#define SYS_POSIX_GETEUID     141
#define SYS_POSIX_GETGID      142
#define SYS_POSIX_GETEGID     143
#define SYS_GETTID            144
#define SYS_GETPGID           145
#define SYS_SETPGID           146
#define SYS_SETSID            147
#define SYS_GETSID            148
#define SYS_GETRLIMIT         149
#define SYS_SETRLIMIT         150
#define SYS_PRLIMIT64         151
#define SYS_UMASK             152
// File write-back: resize through a descriptor or a path, and flush.
#define SYS_FTRUNCATE         153
#define SYS_TRUNCATE          154
#define SYS_FSYNC             155
#define SYS_FDATASYNC         156
#define SYS_SYNC              157
// File metadata: rename and ownership/permission changes by path or descriptor,
// plus the timestamp call (BKFS keeps no timestamps, so it validates only).
#define SYS_RENAMEAT          158
#define SYS_RENAMEAT2         159
#define SYS_FCHMOD            160
#define SYS_FCHMODAT          161
#define SYS_FCHOWN            162
#define SYS_FCHOWNAT          163
#define SYS_UTIMENSAT         164
// Filesystem/namespace completeness: capacity reporting, directory and link
// creation (unsupported on the flat root), symlink reads and chdir.
#define SYS_STATFS            165
#define SYS_FSTATFS           166
#define SYS_MKDIRAT           167
#define SYS_LINKAT            168
#define SYS_SYMLINKAT         169
#define SYS_READLINKAT        170
#define SYS_CHDIR             171
#define SYS_FCHDIR            172
// Small libc surface a real program queries: rusage/times, supplementary
// groups, sigaltstack and scheduling priorities/affinity.
#define SYS_GETRUSAGE         173
#define SYS_TIMES             174
#define SYS_POSIX_GETGROUPS   175
#define SYS_SIGALTSTACK       176
#define SYS_GETPRIORITY       177
#define SYS_SETPRIORITY       178
#define SYS_SCHED_GETAFFINITY 179
#define SYS_SCHED_SETAFFINITY 180
// execve(2) with an explicit environment and POSIX -errno returns; vfork is
// clone(CLONE_VM|CLONE_VFORK), so no separate syscall number is needed.
#define SYS_EXECVE            181
#define SYS_DRV_CRASH_ARM     77
#define SYS_DRV_CRASH_POLL    78
#define SYS_CAP_PA            79
// Hardware SMMU stage-2 fault-injection gate (test-only): arm a KMS present
// with an out-of-window PA, then poll for a real SMMU fault + gpud restart.
#define SYS_SMMU_FAULT_ARM    182
#define SYS_SMMU_FAULT_POLL   183
// Telemetry and read-only introspection (structures in <sysinfo_abi.h>).
#define SYS_SYSINFO           184
#define SYS_PROCINFO          185
#define SYS_CAPINFO           186
// Framebuffer damage/geometry (compositor damage tracking).
#define SYS_FB_INFO           187
#define SYS_BLK_WAIT          188

void syscall_console_configure(int ipc_idx);
uint64_t syscall_dispatch(uint64_t sp);

#endif
