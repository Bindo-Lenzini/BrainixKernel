// BrainixKernel — user.h
#ifndef USER_H
#define USER_H

#include <stdint.h>
#include "ipc_ring_proto.h"
#include <posix_abi.h>

#define SYS_WRITE   0
#define SYS_EXIT    1
#define SYS_YIELD   2
#define SYS_READ    3
#define SYS_CLOSE   5
#define SYS_BRK     6
#define SYS_EXEC    7
#define SYS_FORK    8
#define SYS_WAIT    9
#define SYS_READDIR 10
#define SYS_PIPE    11
#define SYS_DUP2    12
#define SYS_SOCKET   13
#define SYS_SENDTO   14
#define SYS_RECVFROM 15
#define SYS_BIND     16
#define SYS_CONNECT  17
#define SYS_IPC_PAIR 20
#define SYS_IPC_SEND 21
#define SYS_IPC_RECV 22
#define SYS_IPC_MAP  31
#define SYS_IPC_SEND_WAIT 32
#define SYS_IPC_RECV_WAIT 33
#define SYS_IPC_SEND_ENDPOINT 34
#define SYS_IPC_RECV_ENDPOINT 35
#define SYS_IPC_PAIR_RIGHTS 36
#define SYS_FD_RESTRICT 37
#define FD_RIGHT_READ   0x01
#define FD_RIGHT_WRITE  0x02
#define FD_RIGHT_DELEGATE 0x04
#define FD_RIGHT_ALL    0x07
#define SYS_IPC_SEND_FILE 38
#define SYS_IPC_RECV_FILE 39
#define SYS_OPEN_BACKEND  40
#define SYS_VFS_FD        41
#define SYS_IPC_SEND_VFS  42
#define SYS_IPC_RECV_VFS  43
#define IPC_EAGAIN   (-2)
#define IPC_MESSAGE_MAX 256
#define IPC_SHARED_PAGE_SIZE 4096
#define IPC_RIGHT_SEND     0x01
#define IPC_RIGHT_RECEIVE  0x02
#define IPC_RIGHT_MAP      0x04
#define IPC_RIGHT_DELEGATE 0x08
#define IPC_RIGHT_ALL      0x0f
#define SYS_GETUID   23
#define SYS_GETEUID  24
#define SYS_GETGID   25
#define SYS_GETEGID  26
#define SYS_GETGROUPS 27
#define SYS_SETGROUPS 28
#define SYS_CHMOD     29
#define SYS_CHOWN     30

// POSIX/musl ABI foundation (Roadmap 2.0 item 3).
#define SYS_GETPID         89
#define SYS_GETPPID        90
#define SYS_LSEEK          91
#define SYS_STAT           92
#define SYS_FSTAT          93
#define SYS_UNAME          94
#define SYS_CLOCK_GETTIME  95
#define SYS_CLOCK_GETRES   96
#define SYS_GETRANDOM      97
#define SYS_NANOSLEEP      98
#define SYS_MMAP           99
#define SYS_MUNMAP         100
#define SYS_MPROTECT       101
#define SYS_RT_SIGACTION   102
#define SYS_RT_SIGPROCMASK 103
#define SYS_KILL           104
#define SYS_RT_SIGRETURN   105
#define SYS_CLOCK_NANOSLEEP 106
#define SYS_FCNTL          107
#define SYS_IOCTL          108
#define SYS_READV          109
#define SYS_WRITEV         110
#define SYS_GETCWD         111
#define SYS_ACCESS         112
#define SYS_OPENAT         113
#define SYS_POSIX_READ     114
#define SYS_POSIX_WRITE    115
#define SYS_POSIX_CLOSE    116
#define SYS_EXIT_GROUP     117
#define SYS_FSTATAT        118
#define SYS_SET_TID_ADDRESS 119
#define SYS_DUP3           120
#define SYS_PIPE2          121
#define SYS_SET_ROBUST_LIST 127
#define SYS_FACCESSAT      132
#define SYS_GETDENTS64     133
#define SYS_UNLINKAT       134
#define SYS_POLL           135
#define SYS_PPOLL          136

#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

#define O_RDONLY  0x00
#define O_WRONLY  0x01
#define O_RDWR    0x02
#define O_CREAT   0x40
#define O_TRUNC   0x80

// Legacy raw syscall sentinel returned by wait()/read()/write() on blocking
// channels. POSIX errno names come from <posix_abi.h> (EAGAIN == 11).
#define BK_EAGAIN (-2)

long write(int fd, const void *buf, unsigned long n);
long read (int fd, void *buf, unsigned long n);
void exit  (int code);
int  open  (const char *name, int flags);
int  close (int fd);
int  fd_restrict(int fd, unsigned int rights);
int  chmod (const char *path, unsigned int mode);
int  chown (const char *path, int uid, int gid);
int  getgroups(int size, unsigned int groups[]);
int  setgroups(int count, const unsigned int groups[]);
void yield (void);
void *brk  (void *new_end);
int  exec  (const char *path, char *const argv[]);
int  fork  (void);
int  wait  (int pid);
int  readdir(int idx, char *buf, int max);
int  pipe  (int fds[2]);
int  ipc_pair(int fds[2]);
int  ipc_pair_rights(int fds[2], unsigned int first_rights,
                     unsigned int second_rights);
long ipc_send(int fd, const void *message, unsigned long len);
long ipc_recv(int fd, void *message, unsigned long capacity);
long ipc_send_wait(int fd, const void *message, unsigned long len);
long ipc_recv_wait(int fd, void *message, unsigned long capacity);
long ipc_send_endpoint(int fd, const void *message, unsigned long len,
                       int transfer_fd, unsigned int transfer_rights);
long ipc_recv_endpoint(int fd, void *message, unsigned long capacity,
                       int *received_fd, unsigned int *received_rights);
long ipc_send_file(int fd, const void *message, unsigned long len,
                   int transfer_fd, unsigned int transfer_rights);
long ipc_recv_file(int fd, void *message, unsigned long capacity,
                   int *received_fd, unsigned int *received_rights);
long ipc_send_vfs(int fd, const void *message, unsigned long len,
                  int transfer_fd, unsigned int transfer_rights);
long ipc_recv_vfs(int fd, void *message, unsigned long capacity,
                  int *received_fd, unsigned int *received_rights);
long sbuf_create(unsigned long len, unsigned int rights,
                 unsigned int *out_cap_idx);
long sbuf_map(unsigned int cap_idx, void *va, unsigned long offset,
              unsigned long len, unsigned int access_right);
long sbuf_unmap(void *va);
long sbuf_access(unsigned int cap_idx, unsigned long offset,
                 unsigned long len, unsigned int access_right);
long sbuf_destroy(unsigned int cap_idx);
// Zero-copy IPC ring (Roadmap 2.0): create mints producer (out_caps[0]) and
// consumer (out_caps[1]) endpoint capabilities; map installs the shared
// ring window at a page-aligned VA; wait blocks until the end can make
// progress (returns 1), the peer closed and no data remains (-7), or another
// negative error; notify rings the peer's doorbell.
long ipc_ring_create(unsigned int entries, unsigned int slot_size,
                     unsigned int out_caps[2]);
long ipc_ring_map(unsigned int cap_idx, void *va);
long ipc_ring_unmap(void *va);
long ipc_ring_info(unsigned int cap_idx, ipc_ring_info_t *info);
long ipc_ring_notify(unsigned int cap_idx);
long ipc_ring_wait(unsigned int cap_idx);
long ipc_ring_destroy(unsigned int cap_idx);
#define IPC_RING_WAIT_READY  1
#define IPC_RING_WAIT_CLOSED (-7)
int  getcpu(void);
long dev_map(unsigned int cap_idx, void *va, unsigned long offset,
             unsigned long len, unsigned int access_right);
long dev_unmap(void *va, unsigned long len);
long dev_irq_register(unsigned int cap_idx);
long dev_irq_count(void);
long service_gen(void);
long cap_find(unsigned int type);
long cap_find_n(unsigned int type, unsigned int index);
long cap_pa(unsigned int cap_idx, unsigned long offset,
            unsigned long len, unsigned int access_right);
long cap_derive(unsigned int cap_idx, unsigned int rights);
long cap_revoke(unsigned int cap_idx);
long cap_delete(unsigned int cap_idx);
long cap_rights(unsigned int cap_idx);
long dev_log(const void *buf, unsigned long len);
long net_ring_register(unsigned long ring_pa, const void *mac);
long net_ctrl_get(void *buf, unsigned long len);
long blk_ring_register(unsigned long ring_pa, unsigned long capacity);
long blk_ctrl_get(void *buf, unsigned long len);
long input_ring_register(unsigned long ring_pa);
long input_ctrl_get(void *buf, unsigned long len);
long gpu_ring_register(unsigned long ring_pa);
long gpu_ctrl_get(void *buf, unsigned long len);
// Present a compositor-owned buffer through gpud's atomic KMS backend
// (GPUD_REQ_KMS): gpud scans out the buffer at req->fb_pa (req->resource_id
// caches the virtio-gpu resource) and flushes the damage rect. Returns 0 on
// success, -1 on error.
long gpu_present(void *req, unsigned long len);
// Map the kernel-owned framebuffer (the GUI's desktop root surface) read-only
// into the caller at `va` (len = fb size). The compositor uses this to
// composite the desktop into its WSI image. Returns 0 on success, -1 on error.
long gpu_fb_map(void *va, unsigned long len);
long drv_crash_arm(void);
long drv_crash_poll(void);
long smmu_fault_arm(void);
long smmu_fault_poll(void);
long brainix_sysinfo(void *out, unsigned long len);
long brainix_procinfo(unsigned int index, void *out, unsigned long len);
long brainix_capinfo(unsigned int slot, void *out, unsigned long len);
long fb_get_info(void *out, unsigned long len, int consume);
long blk_wait(unsigned long expected, unsigned long timeout_ns);
int  ipc_map(int fd, void *address);
int  dup2  (int oldfd, int newfd);
int  socket(int domain, int type, int protocol);
int  bind  (int fd, unsigned short port_be);
int  connect(int fd, const unsigned char ip[4], unsigned short port_host);
long send   (int fd, const void *buf, unsigned long len);
long recv   (int fd, void *buf, unsigned long len);
long sendto(int fd, const void *buf, unsigned long len,
            unsigned short dst_port_be, const unsigned char dst_ip[4]);
long recvfrom(int fd, void *buf, unsigned long len,
              unsigned short *src_port_be, unsigned char src_ip[4]);

// Raw POSIX ABI syscalls (return value or negative POSIX errno). POSIX
// wrappers with errno translation live in user/posix.c (declared in libc.h).
long __bk_getpid(void);
long __bk_getppid(void);
long __bk_lseek(int fd, long offset, int whence);
long __bk_stat(const char *path, posix_stat_t *st);
long __bk_fstat(int fd, posix_stat_t *st);
long __bk_uname(posix_utsname_t *buf);
long __bk_clock_gettime(int clock_id, posix_timespec_t *ts);
long __bk_clock_getres(int clock_id, posix_timespec_t *res);
long __bk_getrandom(void *buf, unsigned long len, unsigned int flags);
long __bk_nanosleep(const posix_timespec_t *req, posix_timespec_t *rem);
long __bk_clock_nanosleep(int clock_id, int flags,
                          const posix_timespec_t *req, posix_timespec_t *rem);
long __bk_fcntl(int fd, int cmd, unsigned long arg);
long __bk_ioctl(int fd, unsigned long request, unsigned long arg);
long __bk_readv(int fd, const posix_iovec_t *iov, int iovcnt);
long __bk_writev(int fd, const posix_iovec_t *iov, int iovcnt);
long __bk_getcwd(char *buf, unsigned long size);
long __bk_access(const char *path, int mode);
long __bk_openat(int dirfd, const char *path, int flags, unsigned long mode);
long __bk_posix_read(int fd, void *buf, unsigned long len);
long __bk_posix_write(int fd, const void *buf, unsigned long len);
long __bk_posix_close(int fd);
long __bk_fstatat(int dirfd, const char *path, posix_stat_t *st, int flags);
long __bk_set_tid_address(void *tid);
long __bk_dup3(int oldfd, int newfd, int flags);
long __bk_pipe2(int *fds, int flags);
long __bk_faccessat(int dirfd, const char *path, int mode, int flags);
long __bk_getdents64(int fd, void *buf, unsigned long count);
long __bk_unlinkat(int dirfd, const char *path, int flags);
long __bk_poll(void *fds, unsigned long nfds, int timeout);
long __bk_ppoll(void *fds, unsigned long nfds, const void *ts,
                const void *mask);
long __bk_clone(int flags, void *stack, int *ptid, void *tls,
                int *ctid);
// execve(2): returns -errno on failure; on success the image is replaced.
long __bk_execve(const char *path, char *const *argv, char *const *envp);
// Thread creation helper: the child calls fn(arg) on stack_top and exits with
// SYS_exit when fn returns. Returns the child tid to the parent, 0 in the child.
long __bk_thread_create(void (*fn)(void *), void *arg, void *stack_top,
                        void *tls, int *ptid, int *ctid);
long __bk_futex(void *uaddr, int op, uint32_t val,
                const posix_timespec_t *timeout, void *uaddr2, uint32_t val3);
long __bk_set_robust_list(void *head, unsigned long len);
long __bk_getuid(void);
long __bk_geteuid(void);
long __bk_getgid(void);
long __bk_getegid(void);
long __bk_gettid(void);
long __bk_getpgid(int pid);
long __bk_setpgid(int pid, int pgid);
long __bk_setsid(void);
long __bk_getsid(int pid);
long __bk_getrlimit(int resource, posix_rlimit_t *lim);
long __bk_setrlimit(int resource, const posix_rlimit_t *lim);
long __bk_prlimit64(int pid, int resource, const posix_rlimit_t *new_lim,
                    posix_rlimit_t *old_lim);
long __bk_umask(int mask);
long __bk_ftruncate(int fd, int64_t length);
long __bk_truncate(const char *path, int64_t length);
long __bk_fsync(int fd);
long __bk_fdatasync(int fd);
long __bk_sync(void);
long __bk_renameat(int olddirfd, const char *old_path, int newdirfd,
                   const char *new_path);
long __bk_renameat2(int olddirfd, const char *old_path, int newdirfd,
                    const char *new_path, int flags);
long __bk_fchmod(int fd, unsigned int mode);
long __bk_fchmodat(int dirfd, const char *path, unsigned int mode, int flags);
long __bk_fchown(int fd, unsigned int uid, unsigned int gid);
long __bk_fchownat(int dirfd, const char *path, unsigned int uid,
                   unsigned int gid, int flags);
long __bk_utimensat(int dirfd, const char *path,
                    const posix_timespec_t times[2], int flags);
long __bk_statfs(const char *path, posix_statfs_t *st);
long __bk_fstatfs(int fd, posix_statfs_t *st);
long __bk_mkdirat(int dirfd, const char *path, unsigned int mode);
long __bk_linkat(int olddirfd, const char *old_path, int newdirfd,
                 const char *new_path, int flags);
long __bk_symlinkat(const char *target, int newdirfd, const char *link_path);
long __bk_readlinkat(int dirfd, const char *path, char *buf, int size);
long __bk_chdir(const char *path);
long __bk_fchdir(int fd);
long __bk_getrusage(int who, posix_rusage_t *ru);
long __bk_times(posix_tms_t *tms);
long __bk_getgroups(int size, unsigned int *list);
long __bk_sigaltstack(const posix_stack_t *ss, posix_stack_t *old);
long __bk_getpriority(int which, int who);
long __bk_setpriority(int which, int who, int prio);
long __bk_sched_getaffinity(int pid, unsigned long size,
                            unsigned long *mask);
long __bk_sched_setaffinity(int pid, unsigned long size,
                            const unsigned long *mask);
long __bk_wait4(int pid, int *status, int options, void *rusage);
long __bk_waitid(int idtype, int id, posix_siginfo_t *info, int options);
long __bk_mmap(void *addr, unsigned long len, int prot, int flags, int fd,
               long offset);
long __bk_munmap(void *addr, unsigned long len);
long __bk_mprotect(void *addr, unsigned long len, int prot);
long __bk_rt_sigaction(int signo, const posix_sigaction_t *act,
                       posix_sigaction_t *old, unsigned long sigsetsize);
long __bk_rt_sigprocmask(int how, const posix_sigset_t *set,
                         posix_sigset_t *old, unsigned long sigsetsize);
long __bk_kill(long pid, int signo);
// User-space sigreturn trampoline (assembly): handler returns into it, it
// issues SYS_RT_SIGRETURN with the signal frame pointer in x0.
void __bk_sigreturn_trampoline(void);

// Credentials (uid/gid) — inline stubs.
static inline long __bk_syscall0(long nr) {
    register long x0 __asm__("x0");
    register long x8 __asm__("x8") = nr;
    __asm__ volatile ("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    return x0;
}
static inline long getuid(void)  { return __bk_syscall0(SYS_GETUID); }
static inline long geteuid(void) { return __bk_syscall0(SYS_GETEUID); }
static inline long getgid(void)  { return __bk_syscall0(SYS_GETGID); }
static inline long getegid(void) { return __bk_syscall0(SYS_GETEGID); }

#define AF_INET    2
#define SOCK_DGRAM 2
#define SOCK_STREAM 1

#endif
