// BrainixKernel — user/posix.c
// POSIX wrappers over the raw syscall ABI (Roadmap 2.0 item 3).
// New kernel syscalls return a negative POSIX errno on failure; these wrappers
// translate that into the standard -1 return with `errno` set.

#include <stdarg.h>
#include "user.h"
#include "libc.h"
#include "vfs.h"

int errno;

static int posix_result(long ret) {
    if (ret < 0) {
        long code = -ret;
        errno = (code > 0 && code < 4096) ? (int)code : POSIX_EIO;
        return -1;
    }
    return (int)ret;
}

int64_t lseek(int fd, int64_t offset, int whence) {
    long rights = vfs_fd_control(fd, 0);
    if (rights >= 0) {
        int64_t result = 0;
        long ret = vfs_file_lseek(fd, offset, whence, &result);
        if (ret < 0) {
            posix_result(ret);
            return -1;
        }
        return result;
    }
    long ret = __bk_lseek(fd, (long)offset, whence);
    if (ret < 0) {
        posix_result(ret);
        return -1;
    }
    return ret;
}

int stat(const char *path, posix_stat_t *st) {
    return posix_result(__bk_stat(path, st));
}

int fstat(int fd, posix_stat_t *st) {
    long rights = vfs_fd_control(fd, 0);
    if (rights >= 0) {
        long ret = vfs_file_fstat(fd, st);
        if (ret < 0) return posix_result(ret);
        return 0;
    }
    return posix_result(__bk_fstat(fd, st));
}

int uname(posix_utsname_t *buf) {
    return posix_result(__bk_uname(buf));
}

int clock_gettime(int clock_id, posix_timespec_t *ts) {
    return posix_result(__bk_clock_gettime(clock_id, ts));
}

int clock_getres(int clock_id, posix_timespec_t *res) {
    return posix_result(__bk_clock_getres(clock_id, res));
}

long getrandom(void *buf, unsigned long len, unsigned int flags) {
    long ret = __bk_getrandom(buf, len, flags);
    if (ret < 0) {
        posix_result(ret);
        return -1;
    }
    return ret;
}

int nanosleep(const posix_timespec_t *req, posix_timespec_t *rem) {
    return posix_result(__bk_nanosleep(req, rem));
}

// POSIX: clock_nanosleep() returns the error number itself instead of -1/errno.
int clock_nanosleep(int clock_id, int flags, const posix_timespec_t *req,
                    posix_timespec_t *rem) {
    long ret = __bk_clock_nanosleep(clock_id, flags, req, rem);
    return ret < 0 ? (int)-ret : 0;
}

// fcntl/ioctl are variadic like their POSIX prototypes; a missing argument is
// read as 0 (only F_GETFD/F_GETFL and no-argument ioctls omit it).
int fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    unsigned long arg = va_arg(ap, unsigned long);
    va_end(ap);
    return posix_result(__bk_fcntl(fd, cmd, arg));
}

int ioctl(int fd, unsigned long request, ...) {
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    return posix_result(__bk_ioctl(fd, request, (unsigned long)arg));
}

// VFS proxy descriptors have no kernel fd, so readv/writev walk the vector in
// userland and send each segment through the broker RPC in read()/write().
static long iovec_via_vfs(int fd, const posix_iovec_t *iov, int iovcnt,
                          int is_write) {
    size_t done = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len == 0) continue;
        if (!posix_user_range_ok((uint64_t)(uintptr_t)iov[i].iov_base,
                                 iov[i].iov_len)) {
            if (done != 0) break;
            errno = EFAULT;
            return -1;
        }
        long r = is_write ? write(fd, iov[i].iov_base, iov[i].iov_len)
                          : read(fd, iov[i].iov_base, iov[i].iov_len);
        if (r < 0) {
            if (done != 0) break;
            return -1;
        }
        done += (size_t)r;
        if ((size_t)r < iov[i].iov_len) break;
    }
    return (long)done;
}

static long iovec_io(int fd, const posix_iovec_t *iov, int iovcnt, int is_write) {
    size_t total = 0;
    int valid = posix_iovec_validate(iov, iovcnt, &total);
    if (valid < 0) {
        errno = -valid;
        return -1;
    }
    if (vfs_fd_control(fd, 0) >= 0)
        return iovec_via_vfs(fd, iov, iovcnt, is_write);
    return posix_result(is_write ? __bk_writev(fd, iov, iovcnt)
                                 : __bk_readv(fd, iov, iovcnt));
}

long readv(int fd, const posix_iovec_t *iov, int iovcnt) {
    return iovec_io(fd, iov, iovcnt, 0);
}

long writev(int fd, const posix_iovec_t *iov, int iovcnt) {
    return iovec_io(fd, iov, iovcnt, 1);
}

char *getcwd(char *buf, size_t size) {
    if (!buf) {
        if (size == 0) size = 2;
        buf = (char *)malloc(size);
        if (!buf) {
            errno = ENOMEM;
            return 0;
        }
    }
    long ret = __bk_getcwd(buf, size);
    if (ret < 0) {
        errno = (int)-ret;
        return 0;
    }
    return buf;
}

int access(const char *path, int mode) {
    return posix_result(__bk_access(path, mode));
}

// openat() takes POSIX O_* flags (the raw legacy open keeps its historical
// encoding); a missing mode argument is read as 0.
int openat(int dirfd, const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    unsigned long mode = va_arg(ap, unsigned long);
    va_end(ap);
    return posix_result(__bk_openat(dirfd, path, flags, mode));
}

int fstatat(int dirfd, const char *path, posix_stat_t *st, int flags) {
    return posix_result(__bk_fstatat(dirfd, path, st, flags));
}

int dup3(int oldfd, int newfd, int flags) {
    return posix_result(__bk_dup3(oldfd, newfd, flags));
}

int pipe2(int fds[2], int flags) {
    return posix_result(__bk_pipe2(fds, flags));
}

int faccessat(int dirfd, const char *path, int mode, int flags) {
    return posix_result(__bk_faccessat(dirfd, path, mode, flags));
}

int getdents64(int fd, void *buf, unsigned long count) {
    return posix_result(__bk_getdents64(fd, buf, count));
}

int unlinkat(int dirfd, const char *path, int flags) {
    return posix_result(__bk_unlinkat(dirfd, path, flags));
}

int poll(posix_pollfd_t *fds, unsigned long nfds, int timeout) {
    return posix_result(__bk_poll(fds, nfds, timeout));
}

int ppoll(posix_pollfd_t *fds, unsigned long nfds,
          const posix_timespec_t *ts, const void *mask) {
    return posix_result(__bk_ppoll(fds, nfds, ts, mask));
}

posix_pid_t wait4(posix_pid_t pid, int *status, int options, void *rusage) {
    return (posix_pid_t)posix_result(__bk_wait4((int)pid, status, options,
                                                rusage));
}

int waitid(int idtype, int id, posix_siginfo_t *info, int options) {
    return posix_result(__bk_waitid(idtype, id, info, options));
}

int ftruncate(int fd, int64_t length) {
    long rights = vfs_fd_control(fd, 0);
    if (rights >= 0) {
        if (!(rights & FD_RIGHT_WRITE)) {
            errno = POSIX_EINVAL;
            return -1;
        }
        return posix_result(vfs_file_ftruncate(fd, length));
    }
    return posix_result(__bk_ftruncate(fd, length));
}

int truncate(const char *path, int64_t length) {
    return posix_result(__bk_truncate(path, length));
}

int fsync(int fd) {
    long rights = vfs_fd_control(fd, 0);
    if (rights >= 0) return posix_result(vfs_file_fsync(fd));
    return posix_result(__bk_fsync(fd));
}

int fdatasync(int fd) {
    long rights = vfs_fd_control(fd, 0);
    if (rights >= 0) return posix_result(vfs_file_fsync(fd));
    return posix_result(__bk_fdatasync(fd));
}

void sync(void) {
    (void)__bk_sync();
}

int renameat(int olddirfd, const char *old_path, int newdirfd,
             const char *new_path) {
    return posix_result(__bk_renameat(olddirfd, old_path, newdirfd, new_path));
}

int rename(const char *old_path, const char *new_path) {
    return renameat(AT_FDCWD, old_path, AT_FDCWD, new_path);
}

int fchmod(int fd, unsigned int mode) {
    return posix_result(__bk_fchmod(fd, mode));
}

int fchmodat(int dirfd, const char *path, unsigned int mode, int flags) {
    return posix_result(__bk_fchmodat(dirfd, path, mode, flags));
}

int fchown(int fd, unsigned int uid, unsigned int gid) {
    return posix_result(__bk_fchown(fd, uid, gid));
}

int fchownat(int dirfd, const char *path, unsigned int uid, unsigned int gid,
             int flags) {
    return posix_result(__bk_fchownat(dirfd, path, uid, gid, flags));
}

int utimensat(int dirfd, const char *path, const posix_timespec_t times[2],
              int flags) {
    return posix_result(__bk_utimensat(dirfd, path, times, flags));
}

int statfs(const char *path, posix_statfs_t *st) {
    return posix_result(__bk_statfs(path, st));
}

int fstatfs(int fd, posix_statfs_t *st) {
    return posix_result(__bk_fstatfs(fd, st));
}

int mkdirat(int dirfd, const char *path, unsigned int mode) {
    return posix_result(__bk_mkdirat(dirfd, path, mode));
}

int mkdir(const char *path, unsigned int mode) {
    return mkdirat(AT_FDCWD, path, mode);
}

int linkat(int olddirfd, const char *old_path, int newdirfd,
           const char *new_path, int flags) {
    return posix_result(__bk_linkat(olddirfd, old_path, newdirfd, new_path,
                                    flags));
}

int link(const char *old_path, const char *new_path) {
    return linkat(AT_FDCWD, old_path, AT_FDCWD, new_path, 0);
}

int symlinkat(const char *target, int newdirfd, const char *link_path) {
    return posix_result(__bk_symlinkat(target, newdirfd, link_path));
}

int symlink(const char *target, const char *link_path) {
    return symlinkat(target, AT_FDCWD, link_path);
}

long readlinkat(int dirfd, const char *path, char *buf, unsigned long size) {
    if (size > 0x7FFFFFFFul) size = 0x7FFFFFFFul;
    return posix_result(__bk_readlinkat(dirfd, path, buf, (int)size));
}

long readlink(const char *path, char *buf, unsigned long size) {
    return readlinkat(AT_FDCWD, path, buf, size);
}

int chdir(const char *path) {
    return posix_result(__bk_chdir(path));
}

int fchdir(int fd) {
    return posix_result(__bk_fchdir(fd));
}

int getrusage(int who, posix_rusage_t *ru) {
    return posix_result(__bk_getrusage(who, ru));
}

long times(posix_tms_t *tms) {
    return (long)__bk_times(tms);
}

int sigaltstack(const posix_stack_t *ss, posix_stack_t *old) {
    return posix_result(__bk_sigaltstack(ss, old));
}

int getpriority(int which, int who) {
    long ret = __bk_getpriority(which, who);
    if (ret < 0) return posix_result(ret);
    // The kernel reports 20 - nice, as Linux does.
    return (int)(ret - 20);
}

int setpriority(int which, int who, int prio) {
    return posix_result(__bk_setpriority(which, who, prio));
}

int sched_getaffinity(int pid, unsigned long size, unsigned long *mask) {
    return posix_result(__bk_sched_getaffinity(pid, size, mask));
}

int sched_setaffinity(int pid, unsigned long size,
                      const unsigned long *mask) {
    return posix_result(__bk_sched_setaffinity(pid, size, mask));
}

posix_pid_t getpid(void) {
    long ret = __bk_getpid();
    if (ret < 0) {
        posix_result(ret);
        return -1;
    }
    return (posix_pid_t)ret;
}

posix_pid_t getppid(void) {
    long ret = __bk_getppid();
    if (ret < 0) {
        posix_result(ret);
        return -1;
    }
    return (posix_pid_t)ret;
}

void *mmap(void *addr, unsigned long len, int prot, int flags, int fd,
           int64_t offset) {
    long ret = __bk_mmap(addr, len, prot, flags, fd, (long)offset);
    if (ret < 0) {
        posix_result(ret);
        return MAP_FAILED;
    }
    return (void *)(uintptr_t)ret;
}

int munmap(void *addr, unsigned long len) {
    return posix_result(__bk_munmap(addr, len));
}

int mprotect(void *addr, unsigned long len, int prot) {
    return posix_result(__bk_mprotect(addr, len, prot));
}

int sigaction(int signo, const posix_sigaction_t *act,
              posix_sigaction_t *old) {
    posix_sigaction_t kact;
    const posix_sigaction_t *kp = 0;
    if (act) {
        kact = *act;
        // Real handlers must return through the user-space sigreturn
        // trampoline; the kernel rejects a caught signal without one.
        if ((uintptr_t)act->handler > 1)
            kact.restorer = __bk_sigreturn_trampoline;
        kp = &kact;
    }
    return posix_result(__bk_rt_sigaction(signo, kp, old,
                                          sizeof(uint64_t)));
}

int sigprocmask(int how, const posix_sigset_t *set, posix_sigset_t *old) {
    return posix_result(__bk_rt_sigprocmask(how, set, old,
                                            sizeof(uint64_t)));
}

int kill(posix_pid_t pid, int signo) {
    return posix_result(__bk_kill((long)pid, signo));
}

int raise(int signo) {
    return kill(getpid(), signo);
}

void (*signal(int signo, void (*handler)(int)))(int) {
    posix_sigaction_t act;
    posix_sigaction_t old;
    act.handler = handler;
    act.flags = 0;
    act.restorer = __bk_sigreturn_trampoline;
    act.mask = 0;
    if (sigaction(signo, &act, &old) != 0)
        return POSIX_SIG_ERR;
    return old.handler;
}
