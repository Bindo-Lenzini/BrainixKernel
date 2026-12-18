// BrainixKernel musl smoke program.
#define _GNU_SOURCE
//
// Linked against a stock musl 1.2.5 built for aarch64-linux-musl with the
// Brainix syscall table. It exercises the libc startup (TLS, auxv), stdio,
// malloc, the errno-returning descriptor calls, the flat-root path layer,
// directory enumeration (opendir/readdir/getdents64), unlink and poll.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <sched.h>
#include <signal.h>
#include <sys/wait.h>
#include <spawn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// pthreads: clone(CLONE_VM|CLONE_THREAD), mutexes/condvars over futex, and
// CLONE_CHILD_CLEARTID for join. The detached thread exits through
// __unmapself(), which unmaps its own stack before SYS_exit.
static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static volatile int g_counter;
static volatile int g_ids[3];
static volatile int g_detached_done;
static pthread_mutex_t g_robust;
// Priority-inheritance mutex: musl drives it through FUTEX_LOCK_PI and
// FUTEX_UNLOCK_PI, so contention exercises the kernel's PI lock-word protocol.
static pthread_mutex_t g_pi;
static volatile int g_pi_counter;

static void *pi_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < 2000; i++) {
        if (pthread_mutex_lock(&g_pi) != 0) return (void *)1L;
        g_pi_counter++;
        if (pthread_mutex_unlock(&g_pi) != 0) return (void *)2L;
    }
    return 0;
}

// Dies while holding a robust mutex: the kernel's robust-list walk must mark
// the word with FUTEX_OWNER_DIED so the next lock() returns EOWNERDEAD.
static void *robust_worker(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_robust);
    pthread_exit((void *)0x1234L);
    return 0;
}

static void *thread_worker(void *arg) {
    int idx = (int)(long)arg;
    pthread_mutex_lock(&g_mutex);
    g_ids[idx] = (int)gettid();
    g_counter++;
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_mutex);
    return (void *)(long)(100 + idx);
}

static void *detached_worker(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_mutex);
    g_detached_done = 1;
    g_counter++;
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_mutex);
    return 0;
}

int main(int argc, char **argv) {
    // Small child modes used by the execve/posix_spawn/vfork checks below.
    // They let one binary act as both the parent and the freshly exec'd image.
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--exec-child") == 0) {
            const char *e = getenv("BK_TEST");
            return e && strcmp(e, "exec") == 0 ? 7 : 70;
        }
        if (strcmp(argv[i], "--spawn-child") == 0) {
            const char *e = getenv("BK_SPAWN");
            return e && strcmp(e, "spawn") == 0 ? 8 : 80;
        }
        if (strcmp(argv[i], "--vfork-child") == 0)
            return 9;
    }
    char *heap = malloc(64);
    if (!heap) {
        puts("BRAINIX_MUSL_FAIL malloc");
        return 1;
    }
    strcpy(heap, "heap");

    char data[14] = {0};
    int fd = open("/hello.txt", O_RDONLY);
    ssize_t n = fd >= 0 ? read(fd, data, sizeof(data) - 1) : -1;
    if (fd >= 0) close(fd);

    // Directory enumeration: musl's readdir() drives getdents64 through a
    // directory descriptor obtained from openat("/", O_DIRECTORY).
    int entries = 0, saw_hello = 0;
    DIR *dir = opendir("/");
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            entries++;
            if (strcmp(entry->d_name, "hello.txt") == 0) saw_hello = 1;
        }
        closedir(dir);
    }

    // unlinkat() through musl's unlink().
    int unlinked = 0, gone = 0;
    int tmp = open("/musl-unlink.tmp", O_CREAT | O_RDWR | O_TRUNC, 0600);
    if (tmp >= 0) {
        write(tmp, "x", 1);
        close(tmp);
        unlinked = unlink("/musl-unlink.tmp") == 0;
        gone = open("/musl-unlink.tmp", O_RDONLY) < 0;
    }

    // poll() (musl routes it through ppoll) over a pipe.
    int poll_ok = 0;
    int p[2];
    if (pipe(p) == 0) {
        struct pollfd pf;
        pf.fd = p[0];
        pf.events = POLLIN;
        pf.revents = 0;
        int before = poll(&pf, 1, 0);
        if (write(p[1], "z", 1) == 1) {
            pf.revents = 0;
            int after = poll(&pf, 1, 0);
            char c = 0;
            read(p[0], &c, 1);
            poll_ok = before == 0 && after == 1 && (pf.revents & POLLIN) &&
                      c == 'z';
        }
        close(p[0]);
        close(p[1]);
    }

    // fork()/waitpid()/waitid() through musl: clone(SIGCHLD) is a plain
    // process fork, so the child's exit status and SIGCHLD siginfo_t travel
    // back through the wait4/waitid syscalls.
    int wait_ok = 0;
    int status = 0;
    errno = 0;
    if (wait4(-1, &status, WNOHANG, 0) == -1 && errno == ECHILD) {
        pid_t child = fork();
        if (child == 0) _exit(11);
        if (child > 0) {
            pid_t reaped = waitpid(child, &status, 0);
            int reaped_ok = reaped == child && WIFEXITED(status) &&
                            WEXITSTATUS(status) == 11;
            errno = 0;
            int echld = waitpid(child, &status, WNOHANG) == -1 &&
                        errno == ECHILD;

            pid_t child2 = fork();
            if (child2 == 0) _exit(5);
            siginfo_t si;
            int si_ok = 0;
            if (child2 > 0) {
                memset(&si, 0, sizeof(si));
                if (waitid(P_PID, child2, &si, WEXITED) == 0)
                    si_ok = si.si_signo == SIGCHLD &&
                            si.si_code == CLD_EXITED && si.si_status == 5 &&
                            si.si_pid == child2;
            }
            wait_ok = reaped_ok && echld && si_ok;
        }
    }

    // ftruncate/truncate/fsync through musl: exact resize (zero-filled
    // growth), stat() over newfstatat, and descriptor validation.
    int trunc_ok = 0;
    int tf = open("/musl-trunc.tmp", O_CREAT | O_RDWR | O_TRUNC, 0600);
    if (tf >= 0) {
        char tb[8];
        struct stat tst;
        if (write(tf, "ABCDEFGH", 8) == 8 &&
            ftruncate(tf, 3) == 0 &&
            fstat(tf, &tst) == 0 && tst.st_size == 3 &&
            fsync(tf) == 0 && fdatasync(tf) == 0 &&
            lseek(tf, 0, SEEK_SET) == 0 &&
            read(tf, tb, 3) == 3 && memcmp(tb, "ABC", 3) == 0 &&
            ftruncate(tf, 6) == 0 &&
            lseek(tf, 3, SEEK_SET) == 3 &&
            read(tf, tb, 3) == 3 && tb[0] == 0 && tb[1] == 0 &&
            tb[2] == 0 &&
            truncate("/musl-trunc.tmp", 1) == 0 &&
            stat("/musl-trunc.tmp", &tst) == 0 && tst.st_size == 1) {
            trunc_ok = 1;
        }
        close(tf);
        unlink("/musl-trunc.tmp");
    }

    // rename/fchmod/utimensat through musl: metadata on the flat root.
    int meta_ok = 0;
    int mf = open("/musl-meta.tmp", O_CREAT | O_RDWR | O_TRUNC, 0600);
    if (mf >= 0) {
        struct stat mst;
        if (write(mf, "meta", 4) == 4 &&
            fchmod(mf, 0640) == 0 &&
            fstat(mf, &mst) == 0 && (mst.st_mode & 0777) == 0640 &&
            utimensat(AT_FDCWD, "/musl-meta.tmp", 0, 0) == 0 &&
            rename("/musl-meta.tmp", "/musl-meta2.tmp") == 0 &&
            stat("/musl-meta2.tmp", &mst) == 0 && mst.st_size == 4 &&
            (mst.st_mode & 0777) == 0640) {
            errno = 0;
            meta_ok = stat("/musl-meta.tmp", &mst) == -1 && errno == ENOENT;
        }
        close(mf);
        unlink("/musl-meta2.tmp");
    }

    // statfs/fstatfs, chdir and the flat root's namespace limits: mkdir and
    // symlink report EOPNOTSUPP, readlink reports EINVAL for a regular file,
    // and realpath() still resolves an absolute path.
    int fs_ok = 0;
    struct statfs sfs;
    char rbuf[8];
    if (statfs("/", &sfs) == 0 && (unsigned long)sfs.f_type == 0x53464B42ul &&
        sfs.f_bsize == 512 && sfs.f_blocks > 0 &&
        sfs.f_ffree <= sfs.f_files &&
        fstatfs(1, &sfs) == 0 && chdir("/") == 0 &&
        mkdir("/musl-dir.tmp", 0700) == -1 && errno == EOPNOTSUPP &&
        symlink("target", "/musl-link.tmp") == -1 && errno == EOPNOTSUPP &&
        readlink("/hello.txt", rbuf, sizeof(rbuf)) == -1 && errno == EINVAL &&
        fchdir(1) == -1 && errno == ENOTDIR) {
        char *resolved = realpath("/hello.txt", 0);
        fs_ok = resolved != NULL && strcmp(resolved, "/hello.txt") == 0;
        free(resolved);
    }

    // File-backed MAP_PRIVATE mmap: the mapping is a private snapshot of the
    // file (zero past EOF) and MAP_SHARED is rejected.
    int map_ok = 0;
    int mfd = open("/hello.txt", O_RDONLY);
    if (mfd >= 0) {
        char expect[64];
        ssize_t en = read(mfd, expect, sizeof(expect));
        char *m = mmap(0, 4096, PROT_READ, MAP_PRIVATE, mfd, 0);
        if (en > 0 && m != MAP_FAILED) {
            map_ok = memcmp(m, expect, (size_t)en) == 0 && m[en] == 0 &&
                     m[4095] == 0 && munmap(m, 4096) == 0;
            if (map_ok) {
                errno = 0;
                void *shared = mmap(0, 4096, PROT_READ, MAP_SHARED, mfd, 0);
                map_ok = shared == MAP_FAILED && errno == EINVAL;
            }
        }
        close(mfd);
    }

    // rusage/times, supplementary groups, sigaltstack, priorities and CPU
    // affinity through musl.
    int sys_ok = 0;
    struct rusage ru;
    struct tms tms;
    stack_t altss;
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    if (getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_maxrss == 0 &&
        getrusage(RUSAGE_CHILDREN, &ru) == 0 &&
        times(&tms) != (clock_t)-1 && tms.tms_utime == 0 &&
        getgroups(0, 0) == 0 &&
        sigaltstack(0, &altss) == 0 && (altss.ss_flags & SS_DISABLE) &&
        getpriority(PRIO_PROCESS, 0) == 0 &&
        setpriority(PRIO_PROCESS, 0, 5) == 0 &&
        sched_getaffinity(0, sizeof(cpus), &cpus) >= 0 &&
        sched_setaffinity(0, sizeof(cpus), &cpus) == 0) {
        sys_ok = 1;
    }

    // Identity, process groups, umask and resource limits through musl. The
    // process starts in its parent's group, then setsid() makes it a session
    // and group leader (the test binary is launched by the shell, so it is not
    // already a leader).
    int id_ok = 0;
    struct rlimit rl;
    if (getuid() == geteuid() && getgid() == getegid() &&
        gettid() == getpid() && getpgid(0) > 0 && getsid(0) > 0 &&
        setsid() == getpid() &&
        getpgid(0) == getpid() && getsid(0) == getpid() &&
        // POSIX/Linux: a session leader cannot move itself into another
        // group, so this must fail with EPERM.
        setpgid(0, 0) == -1 && errno == EPERM &&
        getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur >= 3 &&
        setrlimit(RLIMIT_NOFILE, &rl) == 0) {
        errno = 0;
        id_ok = getrlimit(RLIMIT_NLIMITS, &rl) == -1 && errno == EINVAL &&
                umask(077) == 022 && umask(022) == 077;
    }

    // Real threads through musl's pthread_create: the workers run in the same
    // address space, mutex/condvar are futex-based, join reaps the CLEARTID
    // word, and a detached thread unmaps its own stack on exit.
    int pthread_ok = 0;
    pthread_t th[2];
    pthread_t dth;
    pthread_attr_t dattr;
    int created = 0;
    int pid = (int)getpid();
    if (pthread_create(&th[0], 0, thread_worker, (void *)0L) == 0) {
        created++;
        if (pthread_create(&th[1], 0, thread_worker, (void *)1L) == 0)
            created++;
    }
    if (created == 2 && pthread_attr_init(&dattr) == 0) {
        if (pthread_attr_setdetachstate(&dattr, PTHREAD_CREATE_DETACHED) == 0 &&
            pthread_create(&dth, &dattr, detached_worker, 0) == 0)
            created++;
        pthread_attr_destroy(&dattr);
    }
    if (created == 3) {
        pthread_mutex_lock(&g_mutex);
        while (g_counter < 3) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 2;
            if (pthread_cond_timedwait(&g_cond, &g_mutex, &ts) == ETIMEDOUT)
                break;
        }
        pthread_mutex_unlock(&g_mutex);

        void *r0 = 0, *r1 = 0;
        int j0 = pthread_join(th[0], &r0);
        int j1 = pthread_join(th[1], &r1);
        // Give the detached thread time to reach __unmapself()/SYS_exit.
        for (int i = 0; i < 200 && g_counter < 3; i++)
            sched_yield();
        pthread_ok = g_counter == 3 && g_detached_done &&
                     j0 == 0 && j1 == 0 &&
                     (long)r0 == 100 && (long)r1 == 101 &&
                     g_ids[0] > 0 && g_ids[1] > 0 &&
                     g_ids[0] != g_ids[1] && g_ids[0] != pid &&
                     g_ids[1] != pid;
    }

    // Robust mutex: a thread dies holding it, and the next lock must observe
    // the kernel's FUTEX_OWNER_DIED through EOWNERDEAD.
    int robust_ok = 0;
    pthread_mutexattr_t rattr;
    if (pthread_mutexattr_init(&rattr) == 0) {
        if (pthread_mutexattr_setrobust(&rattr, PTHREAD_MUTEX_ROBUST) == 0 &&
            pthread_mutex_init(&g_robust, &rattr) == 0) {
            pthread_t rth;
            if (pthread_create(&rth, 0, robust_worker, 0) == 0) {
                void *rr = 0;
                if (pthread_join(rth, &rr) == 0 && (long)rr == 0x1234L) {
                    int rc = pthread_mutex_lock(&g_robust);
                    if (rc == EOWNERDEAD &&
                        pthread_mutex_consistent(&g_robust) == 0) {
                        if (pthread_mutex_unlock(&g_robust) == 0)
                            robust_ok = 1;
                    } else if (rc == 0) {
                        pthread_mutex_unlock(&g_robust);
                    }
                }
            }
        }
        pthread_mutexattr_destroy(&rattr);
    }

    // execve through musl: the child's CLOEXEC pipe write end disappears on a
    // successful exec, and the new image's exit code carries the env marker.
    int exec_ok = 0;
    {
        int ep[2];
        if (pipe2(ep, O_CLOEXEC) == 0) {
            pid_t p = fork();
            if (p == 0) {
                close(ep[0]);
                char *av[] = {"hello.elf", "--exec-child", 0};
                char *ev[] = {"BK_TEST=exec", 0};
                execve("hello.elf", av, ev);
                _exit(99);
            }
            if (p > 0) {
                close(ep[1]);
                char b;
                ssize_t r = read(ep[0], &b, 1);
                int st = 0;
                exec_ok = r == 0 && waitpid(p, &st, 0) == p &&
                          WIFEXITED(st) && WEXITSTATUS(st) == 7;
            }
            close(ep[0]);
        }
    }

    // posix_spawn: musl builds it on clone(CLONE_VM|CLONE_VFORK|SIGCHLD) and
    // execve, so this exercises the vfork path and the envp stack layout.
    int spawn_ok = 0;
    {
        pid_t sp = -1;
        char *av[] = {"hello.elf", "--spawn-child", 0};
        char *ev[] = {"BK_SPAWN=spawn", 0};
        if (posix_spawn(&sp, "hello.elf", 0, 0, av, ev) == 0 && sp > 0) {
            int st = 0;
            spawn_ok = waitpid(sp, &st, 0) == sp && WIFEXITED(st) &&
                       WEXITSTATUS(st) == 8;
        }
    }

    // Raw vfork(): the child shares the address space, execs immediately, and
    // the parent is suspended until then.
    int vfork_ok = 0;
    {
        pid_t p = vfork();
        if (p == 0) {
            char *av[] = {"hello.elf", "--vfork-child", 0};
            execve("hello.elf", av, 0);
            _exit(98);
        }
        if (p > 0) {
            int st = 0;
            vfork_ok = waitpid(p, &st, 0) == p && WIFEXITED(st) &&
                       WEXITSTATUS(st) == 9;
        }
    }

    // PI mutex: two threads contend through FUTEX_LOCK_PI/FUTEX_UNLOCK_PI.
    int pi_ok = 0;
    {
        pthread_mutexattr_t pa;
        if (pthread_mutexattr_init(&pa) == 0 &&
            pthread_mutexattr_setprotocol(&pa, PTHREAD_PRIO_INHERIT) == 0 &&
            pthread_mutex_init(&g_pi, &pa) == 0) {
            pthread_t a, b;
            if (pthread_create(&a, 0, pi_worker, 0) == 0 &&
                pthread_create(&b, 0, pi_worker, 0) == 0) {
                void *ra = 0, *rb = 0;
                int ja = pthread_join(a, &ra);
                int jb = pthread_join(b, &rb);
                pi_ok = ja == 0 && jb == 0 && ra == 0 && rb == 0 &&
                        g_pi_counter == 4000;
            }
            pthread_mutex_destroy(&g_pi);
        }
        pthread_mutexattr_destroy(&pa);
    }

    printf("BRAINIX_MUSL_OK argv0=%s pid=%d heap=%s file=%s n=%d "
           "dir=%d/%d unlink=%d/%d poll=%d wait=%d id=%d trunc=%d "
           "meta=%d fs=%d map=%d sys=%d pthread=%d robust=%d "
           "exec=%d spawn=%d vfork=%d pi=%d\n",
           argv[0], (int)getpid(), heap, data, (int)n,
           entries, saw_hello, unlinked, gone, poll_ok, wait_ok, id_ok,
           trunc_ok, meta_ok, fs_ok, map_ok, sys_ok, pthread_ok, robust_ok,
           exec_ok, spawn_ok, vfork_ok, pi_ok);
    free(heap);
    return (n == 13 && strcmp(data, "Hello, world!") == 0 &&
            entries >= 3 && saw_hello && unlinked && gone && poll_ok &&
            wait_ok && id_ok && trunc_ok && meta_ok && fs_ok && map_ok &&
            sys_ok && pthread_ok && robust_ok && exec_ok && spawn_ok &&
            vfork_ok && pi_ok)
        ? 0 : 2;
}
