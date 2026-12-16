// BrainixKernel — libc.h
// Минимальная libc для user-программ.
// Реализация — user/libc.c. Никакой аллокации: всё на статике.

#ifndef USER_LIBC_H
#define USER_LIBC_H

#include <stdint.h>
#include <posix_abi.h>

// ---------- errno / POSIX ----------
extern int errno;

int64_t lseek(int fd, int64_t offset, int whence);
int     stat(const char *path, posix_stat_t *st);
int     fstat(int fd, posix_stat_t *st);
int     uname(posix_utsname_t *buf);
int     clock_gettime(int clock_id, posix_timespec_t *ts);
int     clock_getres(int clock_id, posix_timespec_t *res);
long    getrandom(void *buf, unsigned long len, unsigned int flags);
int     nanosleep(const posix_timespec_t *req, posix_timespec_t *rem);
// Like Linux/musl, returns the error number directly (no errno).
int     clock_nanosleep(int clock_id, int flags,
                        const posix_timespec_t *req,
                        posix_timespec_t *rem);
int     fcntl(int fd, int cmd, ...);
int     ioctl(int fd, unsigned long request, ...);
long    readv(int fd, const posix_iovec_t *iov, int iovcnt);
long    writev(int fd, const posix_iovec_t *iov, int iovcnt);
char   *getcwd(char *buf, size_t size);
int     access(const char *path, int mode);
int     openat(int dirfd, const char *path, int flags, ...);
int     fstatat(int dirfd, const char *path, posix_stat_t *st, int flags);
int     dup3(int oldfd, int newfd, int flags);
int     pipe2(int fds[2], int flags);
int     faccessat(int dirfd, const char *path, int mode, int flags);
int     getdents64(int fd, void *buf, unsigned long count);
int     unlinkat(int dirfd, const char *path, int flags);
int     poll(posix_pollfd_t *fds, unsigned long nfds, int timeout);
int     ppoll(posix_pollfd_t *fds, unsigned long nfds,
              const posix_timespec_t *ts, const void *mask);
posix_pid_t wait4(posix_pid_t pid, int *status, int options, void *rusage);
int     waitid(int idtype, int id, posix_siginfo_t *info, int options);
int     ftruncate(int fd, int64_t length);
int     truncate(const char *path, int64_t length);
int     fsync(int fd);
int     fdatasync(int fd);
void    sync(void);
int     rename(const char *old_path, const char *new_path);
int     renameat(int olddirfd, const char *old_path, int newdirfd,
                 const char *new_path);
int     fchmod(int fd, unsigned int mode);
int     fchmodat(int dirfd, const char *path, unsigned int mode, int flags);
int     fchown(int fd, unsigned int uid, unsigned int gid);
int     fchownat(int dirfd, const char *path, unsigned int uid,
                 unsigned int gid, int flags);
int     utimensat(int dirfd, const char *path,
                  const posix_timespec_t times[2], int flags);
int     statfs(const char *path, posix_statfs_t *st);
int     fstatfs(int fd, posix_statfs_t *st);
int     mkdir(const char *path, unsigned int mode);
int     mkdirat(int dirfd, const char *path, unsigned int mode);
int     link(const char *old_path, const char *new_path);
int     linkat(int olddirfd, const char *old_path, int newdirfd,
               const char *new_path, int flags);
int     symlink(const char *target, const char *link_path);
int     symlinkat(const char *target, int newdirfd, const char *link_path);
long    readlink(const char *path, char *buf, unsigned long size);
long    readlinkat(int dirfd, const char *path, char *buf, unsigned long size);
int     chdir(const char *path);
int     fchdir(int fd);
int     getrusage(int who, posix_rusage_t *ru);
long    times(posix_tms_t *tms);
int     sigaltstack(const posix_stack_t *ss, posix_stack_t *old);
int     getpriority(int which, int who);
int     setpriority(int which, int who, int prio);
int     sched_getaffinity(int pid, unsigned long size, unsigned long *mask);
int     sched_setaffinity(int pid, unsigned long size,
                          const unsigned long *mask);
posix_pid_t getpid(void);
posix_pid_t getppid(void);
void   *mmap(void *addr, unsigned long len, int prot, int flags, int fd,
             int64_t offset);
int     munmap(void *addr, unsigned long len);
int     mprotect(void *addr, unsigned long len, int prot);
int     sigaction(int signo, const posix_sigaction_t *act,
                  posix_sigaction_t *old);
int     sigprocmask(int how, const posix_sigset_t *set, posix_sigset_t *old);
int     kill(posix_pid_t pid, int signo);
int     raise(int signo);
void  (*signal(int signo, void (*handler)(int)))(int);

// ---------- string.h ----------
unsigned long strlen(const char *s);
int   strcmp(const char *a, const char *b);
int   strncmp(const char *a, const char *b, unsigned long n);
char *strcpy(char *dst, const char *src);
char *strncpy(char *dst, const char *src, unsigned long n);
char *strcat(char *dst, const char *src);

void *memcpy(void *dst, const void *src, unsigned long n);
void *memset(void *dst, int c, unsigned long n);
int   memcmp(const void *a, const void *b, unsigned long n);

// ---------- stdlib.h ----------
int   atoi(const char *s);
void  itoa(int v, char *buf);          // buf >= 12 байт
void  utoa_hex(uint64_t v, char *buf); // buf >= 17 байт, "0x..."
uint16_t htons(uint16_t v);
uint16_t ntohs(uint16_t v);
uint32_t htonl(uint32_t v);
uint32_t ntohl(uint32_t v);
void *malloc(unsigned long size);
void  free(void *ptr);

// ---------- stdio.h ----------
void  putchar(int c);
void  puts(const char *s);

// Подмножество printf: %s %d %u %x %c %% %p.
// %p — печатает 16 hex-цифр без "0x".
void  printf(const char *fmt, ...);

#endif
