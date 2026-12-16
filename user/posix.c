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
