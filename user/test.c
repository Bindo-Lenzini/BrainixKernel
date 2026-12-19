#include "user.h"
#include "libc.h"
#include "vfs.h"
#include <sysinfo_abi.h>

#define IPC_SHARED_TEST_VA 0x30000000ULL
#define IPC_SHARED_ALIAS_VA (IPC_SHARED_TEST_VA + IPC_SHARED_PAGE_SIZE)

// Stress depth. 64 keeps CI/TCG deterministic; the full 260-cycle soak is left
// for a separate nightly/manual stress build.
#define EXEC_CYCLE_COUNT 64
#define REAP_CYCLE_COUNT 64

static int exec_rejects_bad_argv(char *const *argv) {
    int child = fork();
    if (child == 0) {
        exit(exec("whoami.elf", argv) == -1 ? 42 : 43);
    }
    if (child < 0) return 0;

    int status = IPC_EAGAIN;
    while (status == IPC_EAGAIN) {
        status = wait(child);
        if (status == IPC_EAGAIN) yield();
    }
    return status == 42;
}

// Anonymous private mmap arena (Roadmap 2.0 item 3 VM prerequisite for musl).
static int run_posix_mmap_tests(void) {
    int failures = 0;
    unsigned long len = 3UL * 4096UL;
    unsigned char *p = mmap(0, len, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int ok = p != MAP_FAILED;

    if (ok) {
        memset(p, 0x5a, len);
        for (unsigned long i = 0; i < len; i++) {
            if (p[i] != 0x5a) ok = 0;
        }
    }
    if (ok && mprotect(p, len, PROT_READ) != 0) ok = 0;
    if (ok && mprotect(p, len, PROT_READ | PROT_WRITE) != 0) ok = 0;
    if (ok && mprotect(p, len, PROT_NONE) != 0) ok = 0;
    if (ok && mprotect(p, len, PROT_READ | PROT_WRITE) != 0) ok = 0;

    int child = ok ? fork() : -1;
    if (child == 0) {
        p[0] = 0x11;
        p[len - 1] = 0x22;
        exit(p[0] == 0x11 && p[len - 1] == 0x22 ? 0 : 1);
    }
    if (child > 0) {
        int status = IPC_EAGAIN;
        while (status == IPC_EAGAIN) {
            status = wait(child);
            if (status == IPC_EAGAIN) yield();
        }
        if (status != 0 || p[0] != 0x5a || p[len - 1] != 0x5a) ok = 0;
    } else {
        ok = 0;
    }

    if (ok && munmap(p, len) != 0) ok = 0;
    void *q = ok ? mmap(0, 4096, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : MAP_FAILED;
    if (q == MAP_FAILED || q == (void *)p) ok = 0;
    if (ok && munmap(q, 4096) != 0) ok = 0;

    errno = 0;
    void *bad = mmap(0, 4096, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int shared_errno = errno;
    errno = 0;
    void *bad_wx = mmap(0, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int wx_errno = errno;
    errno = 0;
    void *bad_fd = mmap(0, 4096, PROT_READ,
                        MAP_PRIVATE | MAP_ANONYMOUS, 0, 0);
    int fd_errno = errno;
    errno = 0;
    int bad_unmap = munmap((void *)0x10000, 4096);
    int unmap_errno = errno;
    errno = 0;
    int bad_prot = mprotect((void *)0x10000, 4096, PROT_READ);
    int prot_errno = errno;

    if (!(bad == MAP_FAILED && shared_errno == EINVAL &&
          bad_wx == MAP_FAILED && wx_errno == EINVAL &&
          bad_fd == MAP_FAILED && fd_errno == ENODEV &&
          bad_unmap == -1 && unmap_errno == EINVAL &&
          bad_prot == -1 && prot_errno == EINVAL)) {
        ok = 0;
    }

    if (ok) {
        puts("[posix] mmap/munmap/mprotect manage anonymous memory and COW");
    } else {
        puts("[posix] mmap/munmap/mprotect failed");
        failures++;
    }
    return failures;
}

// File-backed MAP_PRIVATE mmap: the mapping is a private snapshot of a BKFS or
// initrd file, so writes never reach the file and MAP_SHARED is rejected.
static int run_posix_mmap_file_tests(void) {
    int bad = 0;
    int fd = openat(AT_FDCWD, "posix-map.tmp",
                    POSIX_O_CREAT | POSIX_O_RDWR | POSIX_O_TRUNC, 0600);
    if (fd < 0) {
        bad |= 1u << 0;
    } else {
        if (write(fd, "ABCDEFGH", 8) != 8) bad |= 1u << 1;
        unsigned char *m = mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
        if (m == MAP_FAILED) {
            bad |= 1u << 2;
        } else {
            if (memcmp(m, "ABCDEFGH", 8) != 0) bad |= 1u << 3;
            if (m[8] != 0 || m[4095] != 0) bad |= 1u << 4;
            unsigned char *w = mmap(0, 4096, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE, fd, 0);
            if (w == MAP_FAILED) {
                bad |= 1u << 5;
            } else {
                w[0] = 'X';
                if (w[0] != 'X') bad |= 1u << 6;
                int f2 = openat(AT_FDCWD, "posix-map.tmp", POSIX_O_RDONLY, 0);
                char b[8];
                if (f2 < 0 || read(f2, b, 8) != 8 ||
                    memcmp(b, "ABCDEFGH", 8) != 0)
                    bad |= 1u << 7;
                if (f2 >= 0) close(f2);
                if (munmap(w, 4096) != 0) bad |= 1u << 8;
            }
            if (munmap(m, 4096) != 0) bad |= 1u << 9;
        }

        int idf = openat(AT_FDCWD, "motd.txt", POSIX_O_RDONLY, 0);
        if (idf < 0) {
            bad |= 1u << 10;
        } else {
            unsigned char *im = mmap(0, 4096, PROT_READ, MAP_PRIVATE, idf, 0);
            if (im == MAP_FAILED) {
                bad |= 1u << 11;
            } else {
                char hb[5];
                if (read(idf, hb, sizeof(hb)) != (long)sizeof(hb) ||
                    memcmp(im, hb, sizeof(hb)) != 0)
                    bad |= 1u << 12;
                if (munmap(im, 4096) != 0) bad |= 1u << 13;
            }
            close(idf);
        }

        errno = 0;
        void *shared = mmap(0, 4096, PROT_READ, MAP_SHARED, fd, 0);
        if (shared != MAP_FAILED || errno != EINVAL) bad |= 1u << 14;
        errno = 0;
        void *unaligned = mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 1);
        if (unaligned != MAP_FAILED || errno != EINVAL) bad |= 1u << 15;
        errno = 0;
        void *nofd = mmap(0, 4096, PROT_READ, MAP_PRIVATE, 900, 0);
        if (nofd != MAP_FAILED || errno != EBADF) bad |= 1u << 16;

        int wfd = openat(AT_FDCWD, "posix-map.tmp", POSIX_O_WRONLY, 0);
        if (wfd < 0) {
            bad |= 1u << 17;
        } else {
            errno = 0;
            void *wo = mmap(0, 4096, PROT_READ, MAP_PRIVATE, wfd, 0);
            if (wo != MAP_FAILED || errno != EACCES) bad |= 1u << 18;
            close(wfd);
        }
        int dfd = openat(AT_FDCWD, "/", POSIX_O_RDONLY | POSIX_O_DIRECTORY, 0);
        if (dfd < 0) {
            bad |= 1u << 19;
        } else {
            errno = 0;
            void *dm = mmap(0, 4096, PROT_READ, MAP_PRIVATE, dfd, 0);
            if (dm != MAP_FAILED || errno != ENODEV) bad |= 1u << 20;
            close(dfd);
        }
        close(fd);
    }
    (void)__bk_unlinkat(AT_FDCWD, "posix-map.tmp", 0);

    if (bad == 0) {
        puts("[posix] file-backed mmap snapshots files privately and rejects shared mappings");
        return 0;
    }
    printf("[posix] file-backed mmap failed: bad=0x%x\n", bad);
    return 1;
}

// Real threads: clone(CLONE_VM|CLONE_THREAD) shares the address space, the
// fd table and the CSpace, and futex provides the wait/wake pair the C library
// builds mutexes and joins on. The stacks live in .bss, so the threads only
// need the shared mm.
#define THREAD_STACK_SIZE 16384
static unsigned char g_thread_stacks[2][THREAD_STACK_SIZE]
    __attribute__((aligned(16)));
static volatile int g_thread_counter;
static volatile int g_thread_futex_word;
// PARENT_SETTID and CHILD_CLEARTID use different words: the parent must be
// able to read its own word after the child has already exited and cleared the
// join word, so checking the shared one would race.
static volatile int g_thread_settids[2];
static volatile int g_thread_tid_words[2];
static volatile int g_thread_ids[2];
static volatile int g_thread_seen_pid[2];

// Regression helper: wakes a futex word after a short delay so the waiter's
// blocking FUTEX_WAIT ends in EAGAIN while its deadline is still in the future.
static unsigned char g_thread_late_stack[THREAD_STACK_SIZE]
    __attribute__((aligned(16)));
static volatile int g_thread_late_word;
static volatile int g_thread_late_word2;

static void late_waker_thread(void *arg) {
    (void)arg;
    posix_timespec_t ts = {0, 20000000};
    (void)__bk_nanosleep(&ts, 0);
    __atomic_store_n(&g_thread_late_word, 1, __ATOMIC_SEQ_CST);
    (void)__bk_futex((void *)&g_thread_late_word, POSIX_FUTEX_WAKE, 1,
                     0, 0, 0);
    exit(0);
}

static void thread_main(void *arg) {
    int idx = (int)(uintptr_t)arg;
    g_thread_ids[idx] = (int)__bk_gettid();
    g_thread_seen_pid[idx] = (int)__bk_getpid();
    __atomic_add_fetch(&g_thread_counter, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_thread_futex_word, 1, __ATOMIC_SEQ_CST);
    (void)__bk_futex((void *)&g_thread_futex_word, POSIX_FUTEX_WAKE, 1,
                     0, 0, 0);
    // SYS_exit (not exit_group): only this thread leaves the group.
    exit(7 + idx);
}

static int run_posix_thread_tests(void) {
    int bad = 0;
    int pid = (int)__bk_getpid();
    g_thread_counter = 0;
    g_thread_futex_word = 0;

    for (int i = 0; i < 2; i++) {
        g_thread_settids[i] = 0;
        g_thread_tid_words[i] = 0;
        g_thread_ids[i] = 0;
        g_thread_seen_pid[i] = 0;
        unsigned char *top = g_thread_stacks[i] + THREAD_STACK_SIZE;
        long tid = __bk_thread_create(thread_main, (void *)(uintptr_t)i,
                                      top, 0,
                                      (int *)&g_thread_settids[i],
                                      (int *)&g_thread_tid_words[i]);
        if (tid <= 0) {
            bad |= 1u << i;
            break;
        }
        if (g_thread_settids[i] != (int)tid) bad |= 1u << (4 + i);
    }

    // Wait for both threads through the shared futex word. Every wakeup is
    // re-checked, so a spurious wake or a timeout just retries.
    for (int round = 0; round < 200 &&
         __atomic_load_n(&g_thread_counter, __ATOMIC_SEQ_CST) < 2; round++) {
        posix_timespec_t ts = {0, 5000000};
        long r = __bk_futex((void *)&g_thread_futex_word, POSIX_FUTEX_WAIT, 0,
                            &ts, 0, 0);
        if (r != -POSIX_EAGAIN && r != -POSIX_ETIMEDOUT && r != -POSIX_EINTR)
            break;
    }
    if (__atomic_load_n(&g_thread_counter, __ATOMIC_SEQ_CST) != 2)
        bad |= 1u << 8;

    // Join through CLONE_CHILD_CLEARTID: the exiting thread zeroes its tid
    // word and wakes the futex parked on it.
    for (int i = 0; i < 2; i++) {
        for (int round = 0; round < 400 && g_thread_tid_words[i] != 0; round++) {
            int tid = g_thread_tid_words[i];
            posix_timespec_t ts = {0, 5000000};
            long r = __bk_futex((void *)&g_thread_tid_words[i],
                                POSIX_FUTEX_WAIT, (uint32_t)tid, &ts, 0, 0);
            if (r != -POSIX_EAGAIN && r != -POSIX_ETIMEDOUT &&
                r != -POSIX_EINTR)
                break;
        }
        if (g_thread_tid_words[i] != 0) bad |= 1u << (12 + i);
        if (g_thread_ids[i] <= 0 || g_thread_ids[i] == pid)
            bad |= 1u << (16 + i);
        if (g_thread_seen_pid[i] != pid) bad |= 1u << (18 + i);
    }

    // No waiters left: FUTEX_WAKE reports 0.
    if (__bk_futex((void *)&g_thread_futex_word, POSIX_FUTEX_WAKE, 1, 0, 0, 0)
        != 0)
        bad |= 1u << 20;
    // A value mismatch is EAGAIN; a short timeout is ETIMEDOUT.
    if (__bk_futex((void *)&g_thread_futex_word, POSIX_FUTEX_WAIT, 0, 0, 0, 0)
        != -POSIX_EAGAIN)
        bad |= 1u << 21;
    posix_timespec_t ts = {0, 1000000};
    if (__bk_futex((void *)&g_thread_futex_word, POSIX_FUTEX_WAIT, 1, &ts,
                   0, 0) != -POSIX_ETIMEDOUT)
        bad |= 1u << 22;
    // Bad alignment and an unknown operation are rejected.
    if (__bk_futex((void *)((uintptr_t)&g_thread_futex_word + 1),
                   POSIX_FUTEX_WAKE, 1, 0, 0, 0) != -POSIX_EINVAL)
        bad |= 1u << 23;

    // Regression: a futex call that ends without blocking must drop its
    // deadline. Here a 100 ms wait is woken after 20 ms and retries into
    // EAGAIN; the following 500 ms wait on another word must sleep its full
    // timeout instead of inheriting the first call's (now past) deadline and
    // returning ETIMEDOUT after a few milliseconds.
    g_thread_late_word = 0;
    g_thread_late_word2 = 1;
    int late_tid_word = 0;
    long late_tid = __bk_thread_create(late_waker_thread, 0,
                                       g_thread_late_stack + THREAD_STACK_SIZE,
                                       0, &late_tid_word, &late_tid_word);
    if (late_tid <= 0) {
        bad |= 1u << 24;
    } else {
        posix_timespec_t first_ts = {0, 100000000};
        (void)__bk_futex((void *)&g_thread_late_word, POSIX_FUTEX_WAIT, 0,
                         &first_ts, 0, 0);
        posix_timespec_t start, end;
        (void)clock_gettime(CLOCK_MONOTONIC, &start);
        posix_timespec_t second_ts = {0, 500000000};
        long r2 = __bk_futex((void *)&g_thread_late_word2, POSIX_FUTEX_WAIT, 1,
                             &second_ts, 0, 0);
        (void)clock_gettime(CLOCK_MONOTONIC, &end);
        uint64_t elapsed = (uint64_t)(end.tv_sec - start.tv_sec) *
                               1000000000ull +
                           (uint64_t)(end.tv_nsec - start.tv_nsec);
        if (r2 != -POSIX_ETIMEDOUT || elapsed < 300000000ull)
            bad |= 1u << 25;
    }

    if (bad == 0) {
        puts("[posix] threads share the address space; futex wait/wake, CLEARTID join and timeouts work");
        return 0;
    }
    printf("[posix] threads/futex failed: bad=0x%x\n", bad);
    return 1;
}

// Robust futexes: when a thread dies still owning a robust mutex, the kernel
// walks the thread's robust list, leaves FUTEX_OWNER_DIED in the lock word
// and wakes a waiter. This is how pthread_mutex_lock reports EOWNERDEAD.
typedef struct {
    uint64_t head;      // first list entry (or &head itself when empty)
    int64_t  offset;    // &lock - &entry
    uint64_t pending;
} robust_list_head_t;

typedef struct {
    uint64_t next;
    volatile uint32_t lock;
} robust_mutex_t;

static unsigned char g_robust_stack[THREAD_STACK_SIZE]
    __attribute__((aligned(16)));
static robust_list_head_t g_robust_head;
static robust_mutex_t g_robust_mutex;
static volatile int g_robust_ready;
static volatile int g_robust_set_ret;
static volatile int g_robust_exited;

static void robust_owner_thread(void *arg) {
    (void)arg;
    uint32_t tid = (uint32_t)__bk_gettid();
    // Prepend the mutex to the robust list and publish the head.
    g_robust_mutex.next = (uint64_t)(uintptr_t)&g_robust_head.head;
    g_robust_head.head = (uint64_t)(uintptr_t)&g_robust_mutex.next;
    g_robust_head.offset = (int64_t)((uintptr_t)&g_robust_mutex.lock -
                                     (uintptr_t)&g_robust_mutex.next);
    g_robust_head.pending = 0;
    g_robust_set_ret = (int)__bk_set_robust_list(&g_robust_head,
                                                 sizeof(g_robust_head));

    __atomic_store_n(&g_robust_mutex.lock, tid, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_robust_ready, 1, __ATOMIC_SEQ_CST);
    (void)__bk_futex((void *)&g_robust_ready, POSIX_FUTEX_WAKE, 1, 0, 0, 0);
    // Hold the lock briefly so the waiter below is registered before exit.
    posix_timespec_t ts = {0, 50000000};
    (void)__bk_nanosleep(&ts, 0);
    __atomic_store_n(&g_robust_exited, 1, __ATOMIC_SEQ_CST);
    exit(0); // dies holding g_robust_mutex
}

static int run_posix_robust_futex_tests(void) {
    int bad = 0;
    g_robust_ready = 0;
    g_robust_set_ret = 0;
    g_robust_exited = 0;
    g_robust_mutex.next = 0;
    g_robust_mutex.lock = 0;

    unsigned char *top = g_robust_stack + THREAD_STACK_SIZE;
    int tid_word = 0;
    long tid = __bk_thread_create(robust_owner_thread, 0, top, 0,
                                  &tid_word, &tid_word);
    if (tid <= 0) return 1;

    for (int round = 0; round < 200 &&
         __atomic_load_n(&g_robust_ready, __ATOMIC_SEQ_CST) == 0; round++) {
        posix_timespec_t ts = {0, 5000000};
        (void)__bk_futex((void *)&g_robust_ready, POSIX_FUTEX_WAIT, 0, &ts,
                         0, 0);
    }
    if (!__atomic_load_n(&g_robust_ready, __ATOMIC_SEQ_CST)) bad |= 1u;

    // Block on the owned word; the owner's death must set FUTEX_OWNER_DIED
    // and wake this waiter (EAGAIN is also correct if the death raced ahead).
    posix_timespec_t ts = {1, 0};
    long r = __bk_futex((void *)&g_robust_mutex.lock, POSIX_FUTEX_WAIT,
                        (uint32_t)tid, &ts, 0, 0);
    uint32_t word = __atomic_load_n(&g_robust_mutex.lock, __ATOMIC_SEQ_CST);
    if (r != 0 && r != -POSIX_EAGAIN) bad |= 1u << 1;
    if ((word & POSIX_FUTEX_OWNER_DIED) == 0) bad |= 1u << 2;
    if ((word & POSIX_FUTEX_TID_MASK) != 0) bad |= 1u << 3;

    // Join the dead thread through CLEARTID.
    for (int round = 0; round < 400 && tid_word != 0; round++) {
        posix_timespec_t jt = {0, 5000000};
        (void)__bk_futex((void *)&tid_word, POSIX_FUTEX_WAIT,
                         (uint32_t)tid_word, &jt, 0, 0);
    }
    if (tid_word != 0) bad |= 1u << 4;

    if (bad == 0) {
        puts("[posix] robust futex: an owner's death leaves FUTEX_OWNER_DIED and wakes the waiter");
        return 0;
    }
    printf("[posix] robust futex failed: bad=0x%x word=0x%x r=%d set=%d exit=%d tid=%d\n",
           bad, word, (int)r, g_robust_set_ret, g_robust_exited, (int)tid);
    return 1;
}

// POSIX signals: handler install/invoke, masking, kill, SIGKILL termination and
// SIGCHLD on child exit. Handlers only touch volatile counters.
static volatile int g_sig_usr1;
static volatile int g_sig_usr2;
static volatile int g_sig_chld;
static volatile int g_sig_eintr;
static volatile int g_sig_restart;
static volatile int g_sig_siginfo;
static volatile int g_si_signo;
static volatile int g_si_code;
static volatile int g_si_pid;
static volatile int g_si_uid;
static volatile int g_si_uc_ok;
static volatile int g_chld_pid;
static volatile int g_chld_status;
static volatile int g_chld_code;

static void sig_usr1_handler(int signo) {
    if (signo == SIGUSR1) g_sig_usr1++;
    else g_sig_usr1 += 100;
}
static void sig_usr2_handler(int signo) { (void)signo; g_sig_usr2++; }
static void sig_chld_handler(int signo, posix_siginfo_t *si, void *ctx) {
    (void)signo;
    (void)ctx;
    g_sig_chld++;
    if (si) {
        g_chld_pid = si->_sifields._chld.si_pid;
        g_chld_status = si->_sifields._chld.si_status;
        g_chld_code = si->si_code;
    }
}
static void sig_eintr_handler(int signo) { (void)signo; g_sig_eintr++; }
static void sig_restart_handler(int signo) { (void)signo; g_sig_restart++; }
static void sig_siginfo_handler(int signo, posix_siginfo_t *si, void *ctx) {
    g_sig_siginfo++;
    g_si_signo = signo;
    if (si) {
        g_si_code = si->si_code;
        g_si_pid = si->_sifields._kill.si_pid;
        g_si_uid = (int)si->_sifields._kill.si_uid;
    }
    posix_ucontext_t *uc = (posix_ucontext_t *)ctx;
    g_si_uc_ok = uc && uc->uc_mcontext.pc != 0 &&
                 uc->uc_mcontext.sp != 0;
}

static int wait_child(int child) {
    int status = IPC_EAGAIN;
    while (status == IPC_EAGAIN) {
        status = wait(child);
        if (status == IPC_EAGAIN) yield();
    }
    return status;
}

// Telemetry / introspection ABI (SYS_SYSINFO, SYS_PROCINFO, SYS_CAPINFO).
// The calls are read-only: the summary, a process-table entry, and one slot of
// *this* task's CSpace. Out-of-range or short-buffer requests must be refused
// with a negative errno.
static int run_sysinfo_tests(void) {
    int ok = 1;
    brainix_sysinfo_t info;
    memset(&info, 0, sizeof(info));
    long r = brainix_sysinfo(&info, sizeof(info));
    if (r != 0) {
        printf("[sysinfo] SYS_SYSINFO returned %d\n", (int)r);
        return 1;
    }
    if (info.version != BRAINIX_SYSINFO_VERSION || info.cpu_count == 0 ||
        info.ram_total_bytes == 0 || info.task_count == 0 ||
        info.thread_count < info.task_count)
        ok = 0;

    brainix_proc_t p;
    memset(&p, 0, sizeof(p));
    if (ok && brainix_procinfo(0, &p, sizeof(p)) != 0) ok = 0;
    if (ok && (p.name[0] == 0 || p.threads == 0 || p.state > BRAINIX_PROC_EXITING))
        ok = 0;

    brainix_capinfo_t c;
    memset(&c, 0, sizeof(c));
    if (ok && brainix_capinfo(0, &c, sizeof(c)) != 0) ok = 0;
    // Slot 0 of a task CSpace is its root CAP_TYPE_SERVICE capability (6).
    if (ok && (c.type != 6 || c.rights == 0 || c.generation == 0)) ok = 0;

    // Denials: short buffer, null pointer, unknown process, free slot.
    if (ok && brainix_sysinfo(&info, sizeof(info) - 1) != -EINVAL) ok = 0;
    if (ok && brainix_sysinfo(0, sizeof(info)) != -EINVAL) ok = 0;
    if (ok && brainix_procinfo(0xFFFF, &p, sizeof(p)) != -ENOENT) ok = 0;
    if (ok && brainix_capinfo(63, &c, sizeof(c)) != -ENOENT) ok = 0;

    if (!ok) {
        puts("[sysinfo] telemetry ABI checks failed");
        return 1;
    }
    puts("[sysinfo] summary, process table and CSpace introspection passed");
    return 0;
}

static int run_posix_signal_tests(void) {
    int failures = 0;
    int ok = 1;
    int step = 0;
    posix_sigaction_t sa;

    g_sig_usr1 = 0;
    void (*prev)(int) = signal(SIGUSR1, sig_usr1_handler);
    if (prev == SIG_ERR) ok = 0;
    if (ok && raise(SIGUSR1) != 0) ok = 0;
    if (ok && g_sig_usr1 != 1) ok = 0;
    if (ok && kill(getpid(), SIGUSR1) != 0) ok = 0;
    if (ok && g_sig_usr1 != 2) ok = 0;

    step = 2;
    // Handler must not run on signal()/sigaction() itself.
    (void)signal(SIGUSR1, prev == SIG_ERR ? SIG_DFL : prev);
    if (ok && g_sig_usr1 != 2) ok = 0;

    // Blocked signals stay pending until the mask is cleared.
    g_sig_usr2 = 0;
    (void)signal(SIGUSR2, sig_usr2_handler);
    posix_sigset_t set, oldset;
    posix_sigset_empty(&set);
    (void)posix_sigset_add(&set, SIGUSR2);
    if (ok && sigprocmask(SIG_BLOCK, &set, &oldset) != 0) ok = 0;
    if (ok && raise(SIGUSR2) != 0) ok = 0;
    if (ok && g_sig_usr2 != 0) ok = 0;
    if (ok && sigprocmask(SIG_UNBLOCK, &set, 0) != 0) ok = 0;
    if (ok && g_sig_usr2 != 1) ok = 0;
    if (ok && sigprocmask(SIG_SETMASK, &oldset, 0) != 0) ok = 0;
    (void)signal(SIGUSR2, SIG_DFL);

    step = 3;
    // SIGKILL/SIGSTOP cannot be caught; bad targets/signals are rejected.
    sa.handler = sig_usr1_handler;
    sa.flags = 0;
    sa.restorer = 0;
    sa.mask = 0;
    errno = 0;
    int kill_action = sigaction(SIGKILL, &sa, 0);
    int kill_errno = errno;
    errno = 0;
    int bad_sig = kill(getpid(), 99);
    int bad_sig_errno = errno;
    errno = 0;
    int bad_pid = kill(0x7fffffff, SIGUSR1);
    int bad_pid_errno = errno;
    // A zero target probes the caller's own process group, which exists.
    int group_probe = kill(0, 0);
    if (ok && !(kill_action == -1 && kill_errno == EINVAL &&
                bad_sig == -1 && bad_sig_errno == EINVAL &&
                bad_pid == -1 && bad_pid_errno == ESRCH &&
                group_probe == 0)) {
        printf("[posix] kill checks: sigaction(SIGKILL)=%d/%d kill(99)=%d/%d "
               "kill(bad pid)=%d/%d kill(0,0)=%d\n",
               kill_action, kill_errno, bad_sig, bad_sig_errno,
               bad_pid, bad_pid_errno, group_probe);
        ok = 0;
    }

    step = 4;
    // SIGCHLD is posted with siginfo (pid/status/code) when a child exits.
    g_sig_chld = 0;
    g_chld_pid = -1;
    g_chld_status = -1;
    g_chld_code = -1;
    sa.handler = (void (*)(int))(uintptr_t)sig_chld_handler;
    sa.flags = SA_SIGINFO;
    sa.restorer = 0;
    sa.mask = 0;
    if (sigaction(SIGCHLD, &sa, 0) != 0) ok = 0;
    int child = ok ? fork() : -1;
    if (child == 0) exit(7);
    if (child > 0) {
        int chld_status = wait_child(child);
        if (chld_status != 7) {
            printf("[posix] SIGCHLD: wait status=%d, expected 7\n", chld_status);
            ok = 0;
        }
        for (int i = 0; i < 2000 && g_sig_chld == 0; i++) yield();
        if (g_sig_chld == 0 || g_chld_pid != child ||
            g_chld_status != 7 || g_chld_code != CLD_EXITED) {
            printf("[posix] SIGCHLD: handler=%d pid=%d/%d status=%d code=%d\n",
                   g_sig_chld, g_chld_pid, child, g_chld_status, g_chld_code);
            ok = 0;
        }
    } else {
        printf("[posix] SIGCHLD: fork failed (%d)\n", child);
        ok = 0;
    }
    (void)signal(SIGCHLD, SIG_DFL);

    step = 5;
    // SA_SIGINFO passes a siginfo_t and a compact ucontext_t.
    g_sig_siginfo = 0;
    g_si_signo = -1;
    g_si_code = -1;
    g_si_pid = -1;
    g_si_uid = -1;
    g_si_uc_ok = 0;
    sa.handler = (void (*)(int))(uintptr_t)sig_siginfo_handler;
    sa.flags = SA_SIGINFO;
    sa.restorer = 0;
    sa.mask = 0;
    if (sigaction(SIGUSR1, &sa, 0) != 0) ok = 0;
    if (ok && kill(getpid(), SIGUSR1) != 0) ok = 0;
    if (ok && (g_sig_siginfo != 1 || g_si_signo != SIGUSR1 ||
               g_si_code != SI_USER || g_si_pid != (int)getpid() ||
               g_si_uid != (int)geteuid() || !g_si_uc_ok)) {
        printf("[posix] siginfo: count=%d signo=%d code=%d pid=%d/%d "
               "uid=%d/%d ucontext=%d\n",
               g_sig_siginfo, g_si_signo, g_si_code, g_si_pid, (int)getpid(),
               g_si_uid, (int)geteuid(), g_si_uc_ok);
        ok = 0;
    }
    (void)signal(SIGUSR1, SIG_DFL);

    step = 6;
    // A caught signal interrupts a blocking nanosleep with EINTR, and the
    // handler runs before the wrapper returns.
    g_sig_eintr = 0;
    sa.handler = sig_eintr_handler;
    sa.flags = 0;
    sa.restorer = 0;
    sa.mask = 0;
    if (sigaction(SIGUSR1, &sa, 0) != 0) ok = 0;
    // Handshake: the child only starts its delay once the parent has sent the
    // go byte, so the signal cannot be delivered before nanosleep() begins.
    int sync_fds[2] = {-1, -1};
    if (ok && ipc_pair(sync_fds) != 0) {
        printf("[posix] EINTR: ipc_pair failed (%d/%d)\n",
               sync_fds[0], sync_fds[1]);
        ok = 0;
    }
    child = ok ? fork() : -1;
    if (child == 0) {
        close(sync_fds[1]);
        char go[1];
        (void)ipc_recv_wait(sync_fds[0], go, sizeof(go));
        posix_timespec_t delay = {0, 200000000LL};
        (void)nanosleep(&delay, 0);
        (void)kill(getppid(), SIGUSR1);
        exit(0);
    }
    if (child > 0) {
        close(sync_fds[0]);
        (void)ipc_send(sync_fds[1], "g", 1);
        close(sync_fds[1]);
        posix_timespec_t req = {1, 0};
        posix_timespec_t rem = {-1, -1};
        errno = 0;
        int sleep_ret = nanosleep(&req, &rem);
        int sleep_errno = errno;
        if (sleep_ret != -1 || sleep_errno != EINTR || g_sig_eintr != 1) {
            printf("[posix] EINTR: nanosleep ret=%d errno=%d handler=%d\n",
                   sleep_ret, sleep_errno, g_sig_eintr);
            ok = 0;
        }
        // POSIX fills `rem` with the unslept time when a relative sleep is
        // interrupted (the child fires after 200 ms of a 1 s request).
        if (rem.tv_sec != 0 || rem.tv_nsec <= 0 ||
            rem.tv_nsec >= 1000000000LL) {
            printf("[posix] EINTR: nanosleep rem=%d.%09d\n",
                   (int)rem.tv_sec, (int)rem.tv_nsec);
            ok = 0;
        }
        if (wait_child(child) != 0) ok = 0;
    } else {
        printf("[posix] EINTR: fork failed (%d)\n", child);
        ok = 0;
    }
    if (sync_fds[0] >= 0) close(sync_fds[0]);
    if (sync_fds[1] >= 0) close(sync_fds[1]);

    // clock_nanosleep reports the error number itself (not -1/errno) and also
    // fills `rem` for a relative sleep.
    g_sig_eintr = 0;
    int sync2_fds[2] = {-1, -1};
    if (ok && ipc_pair(sync2_fds) != 0) {
        printf("[posix] clock_nanosleep: ipc_pair failed (%d/%d)\n",
               sync2_fds[0], sync2_fds[1]);
        ok = 0;
    }
    child = ok ? fork() : -1;
    if (child == 0) {
        close(sync2_fds[1]);
        char go[1];
        (void)ipc_recv_wait(sync2_fds[0], go, sizeof(go));
        posix_timespec_t delay = {0, 200000000LL};
        (void)nanosleep(&delay, 0);
        (void)kill(getppid(), SIGUSR1);
        exit(0);
    }
    if (child > 0) {
        close(sync2_fds[0]);
        (void)ipc_send(sync2_fds[1], "g", 1);
        close(sync2_fds[1]);
        posix_timespec_t req = {1, 0};
        posix_timespec_t rem = {-1, -1};
        errno = 0;
        int cn_ret = clock_nanosleep(CLOCK_MONOTONIC, 0, &req, &rem);
        int cn_errno = errno;
        if (cn_ret != EINTR || cn_errno != 0 || g_sig_eintr != 1) {
            printf("[posix] clock_nanosleep: ret=%d errno=%d handler=%d\n",
                   cn_ret, cn_errno, g_sig_eintr);
            ok = 0;
        }
        if (rem.tv_sec != 0 || rem.tv_nsec <= 0 ||
            rem.tv_nsec >= 1000000000LL) {
            printf("[posix] clock_nanosleep: rem=%d.%09d\n",
                   (int)rem.tv_sec, (int)rem.tv_nsec);
            ok = 0;
        }
        if (wait_child(child) != 0) ok = 0;
    } else {
        printf("[posix] clock_nanosleep: fork failed (%d)\n", child);
        ok = 0;
    }
    if (sync2_fds[0] >= 0) close(sync2_fds[0]);
    if (sync2_fds[1] >= 0) close(sync2_fds[1]);

    step = 7;
    // SA_RESTART restarts a blocking IPC receive after the handler returns.
    g_sig_restart = 0;
    sa.handler = sig_restart_handler;
    sa.flags = SA_RESTART;
    sa.restorer = 0;
    sa.mask = 0;
    if (sigaction(SIGUSR1, &sa, 0) != 0) ok = 0;
    int restart_fds[2] = {-1, -1};
    if (ok && ipc_pair(restart_fds) != 0) {
        printf("[posix] SA_RESTART: ipc_pair failed (%d/%d)\n",
               restart_fds[0], restart_fds[1]);
        ok = 0;
    }
    int go_fds[2] = {-1, -1};
    if (ok && ipc_pair(go_fds) != 0) {
        printf("[posix] SA_RESTART: ipc_pair failed (%d/%d)\n",
               go_fds[0], go_fds[1]);
        ok = 0;
    }
    child = ok ? fork() : -1;
    if (child == 0) {
        close(restart_fds[1]);
        close(go_fds[1]);
        char go[1];
        (void)ipc_recv_wait(go_fds[0], go, sizeof(go));
        posix_timespec_t delay = {0, 50000000LL};
        (void)nanosleep(&delay, 0);
        (void)kill(getppid(), SIGUSR1);
        (void)ipc_send(restart_fds[0], "restart", 7);
        exit(0);
    }
    if (child > 0) {
        close(restart_fds[0]);
        close(go_fds[0]);
        (void)ipc_send(go_fds[1], "g", 1);
        close(go_fds[1]);
        char msg[8] = {0};
        long got = ipc_recv_wait(restart_fds[1], msg, sizeof(msg));
        if (got != 7 || memcmp(msg, "restart", 7) != 0 ||
            g_sig_restart != 1) {
            printf("[posix] SA_RESTART: recv=%d msg=%s handler=%d\n",
                   (int)got, msg, g_sig_restart);
            ok = 0;
        }
        if (wait_child(child) != 0) ok = 0;
    } else {
        printf("[posix] SA_RESTART: fork failed (%d)\n", child);
        ok = 0;
    }
    if (restart_fds[0] >= 0) close(restart_fds[0]);
    if (restart_fds[1] >= 0) close(restart_fds[1]);
    if (go_fds[0] >= 0) close(go_fds[0]);
    if (go_fds[1] >= 0) close(go_fds[1]);
    (void)signal(SIGUSR1, SIG_DFL);

    step = 8;
    // A fatal default action terminates the target with status 128+signo.
    // The child yields forever so it cannot exit on its own before the kill
    // arrives (which would race the SIGKILL test).
    child = ok ? fork() : -1;
    if (child == 0) {
        for (;;) yield();
    }
    if (child > 0) {
        int kret = kill(child, SIGKILL);
        if (kret != 0) {
            // The child never exits on its own, so do not wait for it here.
            printf("[posix] sigkill check: kill=%d\n", kret);
            ok = 0;
        } else {
            int status = wait_child(child);
            if (status != 128 + SIGKILL) {
                printf("[posix] sigkill check: status=%d\n", status);
                ok = 0;
            }
        }
    } else {
        printf("[posix] SIGKILL: fork failed (%d)\n", child);
        ok = 0;
    }

    if (ok) {
        puts("[posix] signals: handler, mask, kill, SIGKILL, SIGCHLD, siginfo, EINTR and SA_RESTART");
    } else {
        printf("[posix] signals failed at step %d\n", step);
        failures++;
    }
    return failures;
}

// Roadmap 2.0 item 3: POSIX/musl ABI foundation. Exercises the new syscalls
// (getpid/getppid, uname, clock_gettime/res, getrandom, nanosleep), stat/fstat
// and lseek over both the VFS proxy (initrd + BKFS backend) and direct paths,
// plus the -errno -> -1/errno wrapper translation in user/posix.c.
// Run test.elf --cloexec-probe <fd> in a child and return its status (or -1).
static int run_cloexec_probe(int fd) {
    char fd_text[12];
    itoa(fd, fd_text);
    char *exec_args[] = {"test.elf", "--cloexec-probe", fd_text, 0};
    int child = fork();
    if (child == 0) {
        exec("test.elf", exec_args);
        exit(1);
    }
    if (child < 0) return -1;
    int status = IPC_EAGAIN;
    while (status == IPC_EAGAIN) {
        status = wait(child);
        if (status == IPC_EAGAIN) yield();
    }
    return status;
}

// The kernel builds a Linux-compatible initial stack. crt0 saves the entry
// SP so this suite can verify argc/argv/envp/auxv without any libc startup.
extern uint64_t __bk_startup_sp;

static int run_startup_tests(void) {
    unsigned bad = 0;
    uint64_t sp = __bk_startup_sp;
    if (sp == 0 || (sp & 0xF) != 0) bad |= 1u << 0;

    const uint64_t *p = (const uint64_t *)(uintptr_t)sp;
    uint64_t argc = p[0];
    const char *const *argv = (const char *const *)(p + 1);
    if (argc == 0 || argc > 16 || argv[argc] != 0) bad |= 1u << 1;
    if (!argv[0] || argv[0][0] == 0) bad |= 1u << 2;

    const char *const *envp = argv + argc + 1;
    if (envp[0] != 0) bad |= 1u << 3;

    const posix_auxv_t *aux = (const posix_auxv_t *)(envp + 1);
    uint64_t pagesz = 0, phdr = 0, phnum = 0, phent = 0, entry = 0;
    uint64_t random = 0, execfn = 0, ids = 0, terminated = 0;
    for (int i = 0; i < 32; i++) {
        uint64_t type = aux[i].a_type;
        if (type == AT_NULL) { terminated = 1; break; }
        if (type == AT_PAGESZ) pagesz = aux[i].a_val;
        else if (type == AT_PHDR) phdr = aux[i].a_val;
        else if (type == AT_PHNUM) phnum = aux[i].a_val;
        else if (type == AT_PHENT) phent = aux[i].a_val;
        else if (type == AT_ENTRY) entry = aux[i].a_val;
        else if (type == AT_RANDOM) random = aux[i].a_val;
        else if (type == AT_EXECFN) execfn = aux[i].a_val;
        else if (type == AT_UID || type == AT_EUID ||
                 type == AT_GID || type == AT_EGID)
            ids++;
    }
    if (!terminated) bad |= 1u << 4;
    if (pagesz != 4096) bad |= 1u << 5;
    if (phent != 56 || phnum == 0) bad |= 1u << 6;
    if (entry == 0) bad |= 1u << 7;
    if (phdr == 0 || ((const uint32_t *)(uintptr_t)phdr)[0] != 1)
        bad |= 1u << 8;      // first program header is PT_LOAD
    if (execfn != (uint64_t)(uintptr_t)argv[0]) bad |= 1u << 9;
    if (ids != 4) bad |= 1u << 10;
    if (random == 0) {
        bad |= 1u << 11;
    } else {
        const uint8_t *r = (const uint8_t *)(uintptr_t)random;
        uint8_t acc = 0;
        for (int i = 0; i < 16; i++) acc |= r[i];
        if (acc == 0) bad |= 1u << 12;
    }

    if (bad == 0) {
        puts("[posix] startup stack carries argc/argv/envp and a valid auxv");
        return 0;
    }
    printf("[posix] startup stack failed: bad=0x%x argc=%d\n", bad,
           (int)argc);
    return 1;
}

// Compare a NUL-terminated dirent name with a literal.
static int name_equals(const char *name, const char *literal) {
    while (*name && *literal && *name == *literal) { name++; literal++; }
    return *name == 0 && *literal == 0;
}

// execve/vfork: the POSIX-shaped image replacement and the suspended-parent
// clone that posix_spawn() builds on.
static int run_posix_exec_tests(void) {
    int bad = 0;

    int c = fork();
    if (c == 0) {
        char *av[] = {"test.elf", "--execve-child", 0};
        char *ev[] = {"BK=1", 0};
        long r = __bk_execve("test.elf", av, ev);
        exit(r == -POSIX_ENOENT ? 50 : 51);
    } else if (c > 0) {
        int st = 0;
        if (wait4(c, &st, 0, 0) != c || ((st >> 8) & 0xff) != 7)
            bad |= 1u;
    } else {
        bad |= 1u;
    }

    // Failure reports -errno and leaves the caller running.
    char *av[] = {"test.elf", 0};
    if (__bk_execve("no-such-exec.elf", av, 0) != -POSIX_ENOENT)
        bad |= 1u << 1;
    if (__bk_execve(0, av, 0) != -POSIX_EFAULT)
        bad |= 1u << 2;

    // vfork: the child shares the address space, execs immediately, and the
    // parent only resumes after that exec. The child must not touch the shared
    // stack (that is the parent's live frame), so its argv lives in static
    // storage and the child does nothing but call execve.
    static char *const vfork_av[] = {"test.elf", "--vfork-child", 0};
    long vp = __bk_clone(POSIX_CLONE_VFORK | POSIX_CLONE_VM | SIGCHLD,
                         0, 0, 0, 0);
    if (vp == 0) {
        __bk_execve("test.elf", (char *const *)vfork_av, 0);
        exit(41);
    } else if (vp > 0) {
        int st = 0;
        int wr = wait4((int)vp, &st, 0, 0);
        if (wr != (int)vp || ((st >> 8) & 0xff) != 9) {
            printf("[posix] vfork wait failed: vp=%d wr=%d st=0x%x errno=%d\n",
                   (int)vp, wr, st, errno);
            bad |= 1u << 3;
        }
    } else {
        bad |= 1u << 3;
    }

    if (bad == 0) {
        puts("[posix] execve replaces the image; vfork suspends the parent until exec");
        return 0;
    }
    printf("[posix] execve/vfork failed: bad=0x%x\n", bad);
    return 1;
}

// Priority-inheritance futexes: the kernel implements the Linux lock-word
// protocol (no real priority boost), which is what musl's PRIO_INHERIT mutexes
// drive through FUTEX_LOCK_PI/UNLOCK_PI/TRYLOCK_PI.
#define PI_THREADS 2
static unsigned char g_pi_stacks[PI_THREADS][THREAD_STACK_SIZE]
    __attribute__((aligned(16)));
static volatile int g_pi_settids[PI_THREADS];
static volatile int g_pi_tid_words[PI_THREADS];
static volatile uint32_t g_pi_word;
static volatile uint32_t g_pi_word2;
static volatile int g_pi_counter;
static volatile int g_pi_err[PI_THREADS];
static volatile int g_pi_iter[PI_THREADS];

static void pi_thread_main(void *arg) {
    int idx = (int)(long)arg;
    for (int i = 0; i < 500; i++) {
        long r;
        do {
            r = __bk_futex((void *)&g_pi_word, POSIX_FUTEX_LOCK_PI,
                           0, 0, 0, 0);
        } while (r == -POSIX_EINTR);
        if (r != 0) { g_pi_err[idx] = (int)r; return; }
        __atomic_add_fetch(&g_pi_counter, 1, __ATOMIC_SEQ_CST);
        g_pi_iter[idx]++;
        r = __bk_futex((void *)&g_pi_word, POSIX_FUTEX_UNLOCK_PI,
                       0, 0, 0, 0);
        if (r != 0) { g_pi_err[idx] = (int)r; return; }
    }
}

static int run_posix_pi_futex_tests(void) {
    int bad = 0;

    // Deterministic owner-protocol checks first, on a private word: the stress
    // threads below would otherwise race these writes. Non-owner unlock is
    // EPERM, a foreign owner makes TRYLOCK_PI EBUSY and self-locking EDEADLK.
    uint32_t self = (uint32_t)__bk_gettid();
    g_pi_word2 = self + 1;
    if (__bk_futex((void *)&g_pi_word2, POSIX_FUTEX_UNLOCK_PI, 0, 0, 0, 0)
        != -POSIX_EPERM)
        bad |= 1u << 7;
    g_pi_word2 = self;
    if (__bk_futex((void *)&g_pi_word2, POSIX_FUTEX_TRYLOCK_PI, 0, 0, 0, 0)
        != -POSIX_EDEADLK)
        bad |= 1u << 8;
    g_pi_word2 = 0x1234;
    if (__bk_futex((void *)&g_pi_word2, POSIX_FUTEX_TRYLOCK_PI, 0, 0, 0, 0)
        != -POSIX_EBUSY)
        bad |= 1u << 9;
    // A free word is acquirable even with FUTEX_WAITERS published, and the
    // unlock leaves that bit behind (a waiter may be about to retry).
    g_pi_word2 = POSIX_FUTEX_WAITERS;
    if (__bk_futex((void *)&g_pi_word2, POSIX_FUTEX_TRYLOCK_PI, 0, 0, 0, 0)
        != 0 ||
        (g_pi_word2 & POSIX_FUTEX_TID_MASK) != self ||
        __bk_futex((void *)&g_pi_word2, POSIX_FUTEX_UNLOCK_PI, 0, 0, 0, 0)
        != 0 ||
        (g_pi_word2 & ~(uint32_t)POSIX_FUTEX_WAITERS) != 0)
        bad |= 1u << 10;
    // The requeue-PI pair stays ENOSYS (documented; musl does not use it).
    g_pi_word2 = 0;
    if (__bk_futex((void *)&g_pi_word2, POSIX_FUTEX_CMP_REQUEUE_PI, 0, 0,
                   (void *)&g_pi_word, 0) != -POSIX_ENOSYS)
        bad |= 1u << 11;

    // Contended stress: two threads hammer one PI lock and must see exactly
    // 500 acquisitions each.
    g_pi_word = 0;
    g_pi_counter = 0;
    for (int i = 0; i < PI_THREADS; i++) {
        g_pi_settids[i] = 0;
        g_pi_tid_words[i] = 0;
        g_pi_err[i] = 0;
        g_pi_iter[i] = 0;
        unsigned char *top = g_pi_stacks[i] + THREAD_STACK_SIZE;
        long tid = __bk_thread_create(pi_thread_main, (void *)(long)i, top, 0,
                                      (int *)&g_pi_settids[i],
                                      (int *)&g_pi_tid_words[i]);
        if (tid <= 0) bad |= 1u << i;
    }
    for (int round = 0; round < 4000; round++) {
        int finished = 1;
        for (int i = 0; i < PI_THREADS; i++) {
            if (g_pi_iter[i] < 500 && g_pi_err[i] == 0) finished = 0;
        }
        if (finished) break;
        yield();
    }
    for (int i = 0; i < PI_THREADS; i++) {
        if (g_pi_iter[i] < 500) bad |= 1u << (4 + i);
    }
    if (g_pi_counter != PI_THREADS * 500) bad |= 1u << 6;

    if (bad == 0) {
        puts("[posix] PI futexes: LOCK_PI/UNLOCK_PI/TRYLOCK_PI and owner checks work");
        return 0;
    }
    printf("[posix] PI futex failed: bad=0x%x word=0x%x counter=%d e0=%d/%d e1=%d/%d\n",
           bad, (unsigned)g_pi_word, g_pi_counter,
           g_pi_err[0], g_pi_iter[0], g_pi_err[1], g_pi_iter[1]);
    return 1;
}

static int run_posix_tests(void) {
    int failures = 0;

    failures += run_startup_tests();

    posix_pid_t self = getpid();
    posix_pid_t parent = getppid();
    int pid_ok = self > 0 && parent > 0 && self != parent;
    int child = fork();
    if (child == 0) {
        int ok = getpid() > 0 && getpid() != self && getppid() == self;
        exit(ok ? 0 : 1);
    }
    if (child > 0) {
        int status = IPC_EAGAIN;
        while (status == IPC_EAGAIN) {
            status = wait(child);
            if (status == IPC_EAGAIN) yield();
        }
        if (status != 0) pid_ok = 0;
    } else {
        pid_ok = 0;
    }
    if (pid_ok) {
        puts("[posix] getpid/getppid match process tree");
    } else {
        puts("[posix] getpid/getppid failed");
        failures++;
    }

    posix_utsname_t uts;
    memset(&uts, 0, sizeof(uts));
    errno = 0;
    if (uname(&uts) == 0 &&
        strcmp(uts.sysname, "Brainix") == 0 &&
        strcmp(uts.release, "0.4") == 0 &&
        strcmp(uts.machine, "aarch64") == 0 &&
        uname((posix_utsname_t *)(uintptr_t)0x20000000ULL) == -1 &&
        errno == EFAULT) {
        puts("[posix] uname reports Brainix/aarch64 and rejects bad pointers");
    } else {
        puts("[posix] uname or EFAULT mapping failed");
        failures++;
    }

    posix_timespec_t realtime;
    posix_timespec_t mono_before;
    posix_timespec_t mono_after;
    posix_timespec_t res;
    errno = 0;
    int clock_bad = clock_gettime(99, &realtime);
    int clock_bad_errno = errno;
    errno = 0;
    int clock_bad_clock = clock_getres(99, &res);
    int clock_res_errno = errno;
    if (clock_gettime(CLOCK_REALTIME, &realtime) == 0 &&
        realtime.tv_sec > 1000000000LL &&
        realtime.tv_nsec >= 0 && realtime.tv_nsec < 1000000000LL &&
        clock_gettime(CLOCK_MONOTONIC, &mono_before) == 0 &&
        mono_before.tv_nsec >= 0 && mono_before.tv_nsec < 1000000000LL &&
        clock_getres(CLOCK_MONOTONIC, &res) == 0 &&
        res.tv_sec == 0 && res.tv_nsec > 0 &&
        res.tv_nsec <= 1000000000LL &&
        clock_getres(CLOCK_REALTIME, 0) == 0 &&
        clock_bad == -1 && clock_bad_errno == EINVAL &&
        clock_bad_clock == -1 && clock_res_errno == EINVAL) {
        puts("[posix] clock_gettime/clock_getres report real time and monotonic");
    } else {
        puts("[posix] clock_gettime/clock_getres failed");
        failures++;
    }

    unsigned char random_a[32];
    unsigned char random_b[32];
    memset(random_a, 0, sizeof(random_a));
    memset(random_b, 0, sizeof(random_b));
    int nonzero = 0;
    long got_a = getrandom(random_a, sizeof(random_a), 0);
    long got_b = getrandom(random_b, sizeof(random_b),
                           GRND_NONBLOCK);
    if (got_a == (long)sizeof(random_a) &&
        got_b == (long)sizeof(random_b)) {
        for (unsigned long i = 0; i < sizeof(random_a); i++) {
            if (random_a[i] != 0) nonzero = 1;
        }
    }
    errno = 0;
    int bad_flags = getrandom(random_a, 4, 0x8u);
    int bad_flags_errno = errno;
    errno = 0;
    int bad_ptr = getrandom(0, 4, 0);
    int bad_ptr_errno = errno;
    if (got_a == (long)sizeof(random_a) &&
        got_b == (long)sizeof(random_b) && nonzero &&
        memcmp(random_a, random_b, sizeof(random_a)) != 0 &&
        getrandom(random_a, 0, 0) == 0 &&
        bad_flags == -1 && bad_flags_errno == EINVAL &&
        bad_ptr == -1 && bad_ptr_errno == EFAULT) {
        puts("[posix] getrandom returns fresh bytes and validates flags/ptr");
    } else {
        puts("[posix] getrandom failed");
        failures++;
    }

    posix_timespec_t sleep_req = {0, 30000000LL};
    errno = 0;
    int sleep_ret = nanosleep(&sleep_req, 0);
    int sleep_errno = errno;
    int mono_ok = clock_gettime(CLOCK_MONOTONIC, &mono_after) == 0;
    long long elapsed_ns = 0;
    if (mono_ok) {
        elapsed_ns = (mono_after.tv_sec - mono_before.tv_sec) * 1000000000LL +
                     (mono_after.tv_nsec - mono_before.tv_nsec);
    }
    posix_timespec_t bad_ts = {0, 1000000000LL};
    posix_timespec_t zero_ts = {0, 0};
    errno = 0;
    int bad_sleep = nanosleep(&bad_ts, 0);
    int bad_sleep_errno = errno;
    errno = 0;
    int null_sleep = nanosleep(0, 0);
    int null_sleep_errno = errno;
    if (sleep_ret == 0 && sleep_errno == 0 && mono_ok &&
        elapsed_ns >= 25000000LL && elapsed_ns < 2000000000LL &&
        nanosleep(&zero_ts, 0) == 0 &&
        bad_sleep == -1 && bad_sleep_errno == EINVAL &&
        null_sleep == -1 && null_sleep_errno == EFAULT) {
        puts("[posix] nanosleep advances CLOCK_MONOTONIC and validates input");
    } else {
        puts("[posix] nanosleep failed");
        failures++;
    }

    // clock_nanosleep: relative, absolute, already-expired, and error returns
    // (POSIX returns the error number directly instead of -1/errno).
    posix_timespec_t cn_req = {0, 20000000LL};
    posix_timespec_t cn_rem = {0, 0};
    errno = 0;
    int cn_rel = clock_nanosleep(CLOCK_MONOTONIC, 0, &cn_req, &cn_rem);
    int cn_rel_errno = errno;
    posix_timespec_t cn_abs_req;
    int cn_abs_ok = clock_gettime(CLOCK_MONOTONIC, &cn_abs_req) == 0;
    if (cn_abs_ok) {
        cn_abs_req.tv_nsec += 20000000LL;
        if (cn_abs_req.tv_nsec >= 1000000000LL) {
            cn_abs_req.tv_nsec -= 1000000000LL;
            cn_abs_req.tv_sec += 1;
        }
    }
    int cn_abs = cn_abs_ok
        ? clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &cn_abs_req, &cn_rem)
        : -1;
    posix_timespec_t cn_after;
    long long cn_elapsed = -1;
    if (cn_abs_ok && clock_gettime(CLOCK_MONOTONIC, &cn_after) == 0) {
        cn_elapsed = (cn_after.tv_sec - cn_abs_req.tv_sec) * 1000000000LL +
                     (cn_after.tv_nsec - cn_abs_req.tv_nsec);
    }
    posix_timespec_t cn_past = {0, 0};
    int cn_past_ret = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME,
                                      &cn_past, 0);
    int cn_bad_clock = clock_nanosleep(CLOCK_PROCESS_CPUTIME_ID, 0, &cn_req, 0);
    int cn_bad_flags = clock_nanosleep(CLOCK_MONOTONIC, 0x2, &cn_req, 0);
    int cn_null = clock_nanosleep(CLOCK_MONOTONIC, 0, 0, 0);
    if (cn_rel == 0 && cn_rel_errno == 0 && cn_abs_ok && cn_abs == 0 &&
        cn_elapsed >= 0 && cn_past_ret == 0 &&
        cn_bad_clock == EINVAL && cn_bad_flags == EINVAL &&
        cn_null == EFAULT) {
        puts("[posix] clock_nanosleep sleeps relative/absolute and validates input");
    } else {
        printf("[posix] clock_nanosleep failed: rel=%d errno=%d abs=%d "
               "elapsed=%lld clock=%d flags=%d null=%d\n",
               cn_rel, cn_rel_errno, cn_abs, cn_elapsed, cn_bad_clock,
               cn_bad_flags, cn_null);
        failures++;
    }

    posix_stat_t st;
    memset(&st, 0, sizeof(st));
    char long_path[160];
    memset(long_path, 'a', sizeof(long_path) - 1);
    long_path[sizeof(long_path) - 1] = 0;
    errno = 0;
    int missing_stat = stat("no-such-posix-file", &st);
    int missing_errno = errno;
    errno = 0;
    int long_stat = stat(long_path, &st);
    int long_errno = errno;
    errno = 0;
    int null_stat = stat(0, &st);
    int null_stat_errno = errno;
    if (stat("hello.txt", &st) == 0 &&
        S_ISREG(st.st_mode) && st.st_size == 55 && st.st_nlink == 1 &&
        (st.st_mode & 0444u) == 0444u &&
        missing_stat == -1 && missing_errno == ENOENT &&
        long_stat == -1 && long_errno == ENAMETOOLONG &&
        null_stat == -1 && null_stat_errno == EFAULT) {
        puts("[posix] stat resolves initrd metadata and maps errors");
    } else {
        puts("[posix] stat failed");
        failures++;
    }

    int initrd_fd = open("hello.txt", O_RDONLY);
    char hello[14];
    memset(hello, 0, sizeof(hello));
    int lseek_ok = initrd_fd >= 0 &&
        fstat(initrd_fd, &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_size == 55 &&
        lseek(initrd_fd, 0, SEEK_END) == 55 &&
        lseek(initrd_fd, 0, SEEK_SET) == 0 &&
        read(initrd_fd, hello, 5) == 5 &&
        lseek(initrd_fd, 7, SEEK_SET) == 7 &&
        read(initrd_fd, hello, 5) == 5 &&
        memcmp(hello, "world", 5) == 0 &&
        lseek(initrd_fd, 2, SEEK_CUR) == 14 &&
        lseek(initrd_fd, 0, SEEK_SET) == 0 &&
        read(initrd_fd, hello, 13) == 13 &&
        memcmp(hello, "Hello, world!", 13) == 0;
    errno = 0;
    int neg_seek = initrd_fd >= 0 ? lseek(initrd_fd, -1, SEEK_SET) : 0;
    int neg_seek_errno = errno;
    errno = 0;
    int bad_whence = initrd_fd >= 0 ? lseek(initrd_fd, 0, 99) : 0;
    int bad_whence_errno = errno;
    errno = 0;
    int bad_fd = fstat(100, &st);
    int bad_fd_errno = errno;
    if (initrd_fd >= 0) close(initrd_fd);
    if (lseek_ok && neg_seek == -1 && neg_seek_errno == EINVAL &&
        bad_whence == -1 && bad_whence_errno == EINVAL &&
        bad_fd == -1 && bad_fd_errno == EBADF) {
        puts("[posix] VFS proxy lseek/fstat work on initrd descriptors");
    } else {
        puts("[posix] VFS proxy lseek/fstat on initrd failed");
        failures++;
    }

    int pipe_fds[2];
    int pipe_ok = 0;
    if (pipe(pipe_fds) == 0) {
        char byte = 1;
        errno = 0;
        int pipe_seek = lseek(pipe_fds[0], 0, SEEK_SET);
        int pipe_seek_errno = errno;
        pipe_ok = pipe_seek == -1 && pipe_seek_errno == ESPIPE &&
                  fstat(pipe_fds[0], &st) == 0 &&
                  S_ISFIFO(st.st_mode) &&
                  write(pipe_fds[1], &byte, 1) == 1;
        close(pipe_fds[0]);
        close(pipe_fds[1]);
    }
    if (pipe_ok) {
        puts("[posix] lseek on a pipe returns ESPIPE and fstat reports FIFO");
    } else {
        puts("[posix] pipe lseek/fstat failed");
        failures++;
    }

    int bkfs_fd = open("posix-abi-test.tmp", O_CREAT | O_RDWR);
    int bkfs_ok = 0;
    if (bkfs_fd >= 0) {
        char payload[6] = {'a', 'b', 'c', 'd', 'e', 'f'};
        char readback[6];
        memset(readback, 0, sizeof(readback));
        int wrote = write(bkfs_fd, payload, sizeof(payload));
        if (wrote == (int)sizeof(payload) &&
            fstat(bkfs_fd, &st) == 0 && S_ISREG(st.st_mode) &&
            st.st_size == 6 && st.st_uid == getuid() &&
            lseek(bkfs_fd, 2, SEEK_SET) == 2 &&
            read(bkfs_fd, readback, 1) == 1 && readback[0] == 'c' &&
            lseek(bkfs_fd, -1, SEEK_END) == 5 &&
            read(bkfs_fd, readback, 1) == 1 && readback[0] == 'f') {
            bkfs_ok = 1;
        }
        close(bkfs_fd);
    }
    if (bkfs_ok && stat("posix-abi-test.tmp", &st) == 0 &&
        S_ISREG(st.st_mode) && st.st_size == 6 &&
        st.st_uid == getuid()) {
        puts("[posix] BKFS stat/fstat/lseek preserve file metadata and offsets");
    } else {
        puts("[posix] BKFS stat/fstat/lseek failed");
        failures++;
    }

    // ftruncate/truncate: exact resize (including zero-filled growth), and
    // fsync/fdatasync/sync descriptor validation.
    unsigned tr_bad = 0;
    int tfd = open("posix-trunc.tmp", O_CREAT | O_RDWR | O_TRUNC);
    if (tfd < 0) {
        tr_bad |= 1u << 0;
    } else {
        char payload[10] = {'A','B','C','D','E','F','G','H','I','J'};
        char tbuf[10];
        posix_stat_t tst;
        if (write(tfd, payload, sizeof(payload)) != (int)sizeof(payload))
            tr_bad |= 1u << 1;
        if (ftruncate(tfd, 4) != 0) tr_bad |= 1u << 2;
        if (fstat(tfd, &tst) != 0 || tst.st_size != 4) tr_bad |= 1u << 3;
        memset(tbuf, 0, sizeof(tbuf));
        if (lseek(tfd, 0, SEEK_SET) != 0 || read(tfd, tbuf, 4) != 4 ||
            memcmp(tbuf, "ABCD", 4) != 0)
            tr_bad |= 1u << 4;
        // Growing the file must expose zeros, not stale block bytes.
        if (ftruncate(tfd, 8) != 0) tr_bad |= 1u << 5;
        if (fstat(tfd, &tst) != 0 || tst.st_size != 8) tr_bad |= 1u << 6;
        memset(tbuf, 0x7f, sizeof(tbuf));
        if (lseek(tfd, 0, SEEK_SET) != 0 || read(tfd, tbuf, 8) != 8 ||
            memcmp(tbuf, "ABCD", 4) != 0)
            tr_bad |= 1u << 7;
        for (int i = 4; i < 8; i++)
            if (tbuf[i] != 0) tr_bad |= 1u << 8;
        if (fsync(tfd) != 0 || fdatasync(tfd) != 0) tr_bad |= 1u << 9;
        if (truncate("posix-trunc.tmp", 2) != 0) tr_bad |= 1u << 10;
        if (stat("posix-trunc.tmp", &tst) != 0 || tst.st_size != 2)
            tr_bad |= 1u << 11;
        if (__bk_ftruncate(tfd, -1) != -EINVAL) tr_bad |= 1u << 12;
        if (__bk_ftruncate(900, 0) != -EBADF) tr_bad |= 1u << 13;
        if (__bk_ftruncate(1, 0) != -EINVAL) tr_bad |= 1u << 14;
        if (__bk_truncate("posix-missing.tmp", 0) != -ENOENT)
            tr_bad |= 1u << 15;
        if (__bk_truncate("motd.txt", 0) != -EROFS) tr_bad |= 1u << 16;
        if (__bk_truncate("/", 0) != -EISDIR) tr_bad |= 1u << 17;
        if (__bk_fsync(900) != -EBADF) tr_bad |= 1u << 18;
        if (__bk_fsync(1) != -EINVAL) tr_bad |= 1u << 19;

        int ro = open("posix-trunc.tmp", O_RDONLY);
        if (ro < 0) {
            tr_bad |= 1u << 20;
        } else {
            if (__bk_ftruncate(ro, 0) != -EINVAL) tr_bad |= 1u << 21;
            close(ro);
        }
        int tp[2];
        if (pipe(tp) != 0) {
            tr_bad |= 1u << 22;
        } else {
            if (__bk_ftruncate(tp[1], 0) != -EINVAL) tr_bad |= 1u << 23;
            close(tp[0]);
            close(tp[1]);
        }
        close(tfd);

        // The same surface through a direct kernel descriptor (openat), not
        // the VFS broker proxy.
        int dfd = openat(AT_FDCWD, "posix-trunc2.tmp",
                         POSIX_O_CREAT | POSIX_O_RDWR | POSIX_O_TRUNC, 0600);
        if (dfd < 0) {
            tr_bad |= 1u << 24;
        } else {
            if (write(dfd, "abcdef", 6) != 6) tr_bad |= 1u << 25;
            if (__bk_ftruncate(dfd, 3) != 0) tr_bad |= 1u << 26;
            if (__bk_fsync(dfd) != 0) tr_bad |= 1u << 27;
            if (fstat(dfd, &tst) != 0 || tst.st_size != 3)
                tr_bad |= 1u << 28;
            close(dfd);
        }
        (void)__bk_unlinkat(AT_FDCWD, "posix-trunc2.tmp", 0);
    }
    (void)__bk_unlinkat(AT_FDCWD, "posix-trunc.tmp", 0);
    sync();
    if (tr_bad == 0) {
        puts("[posix] ftruncate/truncate resize files and fsync validates descriptors");
    } else {
        printf("[posix] truncate/fsync failed: bad=0x%x\n", tr_bad);
        failures++;
    }

    // rename/chmod/chown/utimensat: flat-root rename (with replacement),
    // metadata changes by descriptor and by path, and the no-op timestamp
    // call.
    unsigned mt_bad = 0;
    posix_stat_t mst;
    int mfd = openat(AT_FDCWD, "posix-meta.tmp",
                     POSIX_O_CREAT | POSIX_O_RDWR | POSIX_O_TRUNC, 0600);
    if (mfd < 0) {
        mt_bad |= 1u << 0;
    } else {
        if (write(mfd, "hello", 5) != 5) mt_bad |= 1u << 1;
        if (__bk_fchmod(mfd, 0600) != 0) mt_bad |= 1u << 2;
        if (fstat(mfd, &mst) != 0 || (mst.st_mode & 0777) != 0600)
            mt_bad |= 1u << 3;
        if (__bk_fchmod(mfd, 010000) != -EINVAL) mt_bad |= 1u << 4;
        if (__bk_fchown(mfd, (unsigned)-1, (unsigned)-1) != 0)
            mt_bad |= 1u << 5;
        if (__bk_fchmod(900, 0600) != -EBADF) mt_bad |= 1u << 6;
        if (__bk_fchmod(1, 0600) != -EINVAL) mt_bad |= 1u << 7;
        if (__bk_fchown(900, 0, 0) != -EBADF) mt_bad |= 1u << 8;

        if (__bk_fchmodat(AT_FDCWD, "posix-meta.tmp", 0640, 0) != 0)
            mt_bad |= 1u << 9;
        if (stat("posix-meta.tmp", &mst) != 0 ||
            (mst.st_mode & 0777) != 0640)
            mt_bad |= 1u << 10;
        if (__bk_fchmodat(AT_FDCWD, "posix-meta.tmp", 0640,
                          AT_SYMLINK_NOFOLLOW) != 0)
            mt_bad |= 1u << 11;
        if (__bk_fchmodat(AT_FDCWD, "posix-meta.tmp", 0640, 0x4000) !=
            -EINVAL)
            mt_bad |= 1u << 12;
        if (__bk_fchmodat(AT_FDCWD, "posix-nope.tmp", 0644, 0) != -ENOENT)
            mt_bad |= 1u << 13;

        // rename to a fresh name, then onto an existing file.
        if (__bk_renameat(AT_FDCWD, "posix-meta.tmp", AT_FDCWD,
                          "posix-meta2.tmp") != 0)
            mt_bad |= 1u << 14;
        if (stat("posix-meta.tmp", &mst) != -1 || errno != ENOENT)
            mt_bad |= 1u << 15;
        if (stat("posix-meta2.tmp", &mst) != 0 || mst.st_size != 5)
            mt_bad |= 1u << 16;

        int ofd = openat(AT_FDCWD, "posix-meta3.tmp",
                         POSIX_O_CREAT | POSIX_O_RDWR | POSIX_O_TRUNC, 0600);
        if (ofd < 0) {
            mt_bad |= 1u << 17;
        } else {
            if (write(ofd, "x", 1) != 1) mt_bad |= 1u << 18;
            close(ofd);
            if (__bk_renameat(AT_FDCWD, "posix-meta2.tmp", AT_FDCWD,
                              "posix-meta3.tmp") != 0)
                mt_bad |= 1u << 19;
            if (stat("posix-meta3.tmp", &mst) != 0 || mst.st_size != 5)
                mt_bad |= 1u << 20;
        }

        if (__bk_renameat(AT_FDCWD, "motd.txt", AT_FDCWD, "posix-other.tmp") !=
            -EROFS)
            mt_bad |= 1u << 21;
        if (__bk_renameat(AT_FDCWD, "posix-missing.tmp", AT_FDCWD,
                          "posix-other.tmp") != -ENOENT)
            mt_bad |= 1u << 22;
        if (__bk_renameat(AT_FDCWD, "posix-meta3.tmp", AT_FDCWD, "/") !=
            -EBUSY)
            mt_bad |= 1u << 23;
        if (__bk_renameat2(AT_FDCWD, "posix-meta3.tmp", AT_FDCWD,
                           "posix-meta3.tmp", 1) != -EINVAL)
            mt_bad |= 1u << 24;

        // utimensat: accepted for an existing file, validated otherwise.
        if (__bk_utimensat(AT_FDCWD, "posix-meta3.tmp", 0, 0) != 0)
            mt_bad |= 1u << 25;
        if (__bk_utimensat(AT_FDCWD, "posix-missing.tmp", 0, 0) != -ENOENT)
            mt_bad |= 1u << 26;
        if (__bk_utimensat(AT_FDCWD, "posix-meta3.tmp",
                           (const posix_timespec_t *)1, 0) != -EFAULT)
            mt_bad |= 1u << 27;
        int ufd = openat(AT_FDCWD, "posix-meta3.tmp", POSIX_O_RDONLY, 0);
        if (ufd < 0) {
            mt_bad |= 1u << 28;
        } else {
            if (__bk_utimensat(ufd, 0, 0, AT_EMPTY_PATH) != 0)
                mt_bad |= 1u << 29;
            close(ufd);
        }
        close(mfd);
    }
    (void)__bk_unlinkat(AT_FDCWD, "posix-meta3.tmp", 0);
    (void)__bk_unlinkat(AT_FDCWD, "posix-meta.tmp", 0);
    (void)__bk_unlinkat(AT_FDCWD, "posix-meta2.tmp", 0);
    if (mt_bad == 0) {
        puts("[posix] rename, fchmod/fchown and utimensat manage file metadata");
    } else {
        printf("[posix] metadata syscalls failed: bad=0x%x\n", mt_bad);
        failures++;
    }

    // rusage/times, supplementary groups, sigaltstack, priorities and CPU
    // affinity: the small libc surface a real program queries.
    unsigned sc_bad = 0;
    posix_rusage_t ru;
    posix_tms_t tms;
    if (getrusage(POSIX_RUSAGE_SELF, &ru) != 0) {
        sc_bad |= 1u << 0;
    } else if (ru.ru_utime_s != 0 || ru.ru_utime_ns != 0 ||
               ru.ru_maxrss != 0) {
        sc_bad |= 1u << 1;
    }
    if (getrusage(POSIX_RUSAGE_CHILDREN, &ru) != 0) sc_bad |= 1u << 2;
    if (getrusage(99, &ru) != -1 || errno != EINVAL) sc_bad |= 1u << 3;
    if (getrusage(POSIX_RUSAGE_SELF, 0) != -1 || errno != EFAULT)
        sc_bad |= 1u << 4;

    long ticks = times(&tms);
    if (ticks < 0 || tms.tms_utime != 0) sc_bad |= 1u << 5;
    if (times(0) < 0) sc_bad |= 1u << 6;

    unsigned int grp[2] = {0, 0};
    if (__bk_getgroups(0, 0) != 0) sc_bad |= 1u << 7;
    if (__bk_getgroups(2, grp) != 0) sc_bad |= 1u << 8;
    if (__bk_getgroups(-1, grp) != -EINVAL) sc_bad |= 1u << 9;
    // No groups are copied, so an unmapped list is never touched (as on Linux).
    if (__bk_getgroups(1, (unsigned int *)(uintptr_t)0x20000000ULL) != 0)
        sc_bad |= 1u << 10;
    if (__bk_getgroups(1, 0) != -EFAULT) sc_bad |= 1u << 25;

    posix_stack_t ss, sold;
    ss.ss_sp = 0;
    ss.ss_flags = POSIX_SS_DISABLE;
    ss.ss_size = 0;
    if (sigaltstack(&ss, &sold) != 0) {
        sc_bad |= 1u << 11;
    } else if ((sold.ss_flags & POSIX_SS_DISABLE) == 0) {
        sc_bad |= 1u << 12;
    }
    ss.ss_sp = (uint64_t)(uintptr_t)grp;
    ss.ss_flags = 0;
    ss.ss_size = 4096;
    if (sigaltstack(&ss, 0) != 0) sc_bad |= 1u << 13;
    ss.ss_size = 16;
    if (sigaltstack(&ss, 0) != -1 || errno != EINVAL) sc_bad |= 1u << 14;
    ss.ss_size = 4096;
    ss.ss_flags = 4;
    if (sigaltstack(&ss, 0) != -1 || errno != EINVAL) sc_bad |= 1u << 15;

    if (getpriority(POSIX_PRIO_PROCESS, 0) != 0) sc_bad |= 1u << 16;
    if (getpriority(9, 0) != -1 || errno != EINVAL) sc_bad |= 1u << 17;
    if (setpriority(POSIX_PRIO_PROCESS, 0, 5) != 0) sc_bad |= 1u << 18;
    if (setpriority(POSIX_PRIO_PROCESS, 0, 100) != 0) sc_bad |= 1u << 19;

    unsigned long amask = 0;
    if (sched_getaffinity(0, sizeof(amask), &amask) != (int)sizeof(amask) ||
        amask == 0)
        sc_bad |= 1u << 20;
    if (sched_setaffinity(0, sizeof(amask), &amask) != 0)
        sc_bad |= 1u << 21;
    unsigned long zmask = 0;
    if (sched_setaffinity(0, sizeof(zmask), &zmask) != -1 || errno != EINVAL)
        sc_bad |= 1u << 22;
    if (sched_getaffinity(0, 4, &amask) != -1 || errno != EINVAL)
        sc_bad |= 1u << 23;
    if (sched_getaffinity(99999, sizeof(amask), &amask) != -1 ||
        errno != ESRCH)
        sc_bad |= 1u << 24;
    if (sc_bad == 0) {
        puts("[posix] rusage/times, groups, sigaltstack, priorities and affinity behave");
    } else {
        printf("[posix] small libc calls failed: bad=0x%x\n", sc_bad);
        failures++;
    }

    // statfs/fstatfs capacity reporting plus the namespace calls the flat root
    // cannot satisfy: mkdir/link/symlink, readlinkat and chdir.
    unsigned fs_bad = 0;
    posix_statfs_t fst;
    int fsfd = openat(AT_FDCWD, "posix-fs.tmp",
                      POSIX_O_CREAT | POSIX_O_RDWR | POSIX_O_TRUNC, 0600);
    if (fsfd < 0) {
        fs_bad |= 1u << 0;
    } else {
        if (write(fsfd, "abc", 3) != 3) fs_bad |= 1u << 1;
        if (statfs("/", &fst) != 0) {
            fs_bad |= 1u << 2;
        } else if (fst.f_type != (int64_t)POSIX_STATFS_MAGIC_BKFS ||
                   fst.f_bsize != 512 || fst.f_blocks == 0 ||
                   fst.f_files != 256 ||
                   fst.f_namelen != POSIX_STATFS_NAMELEN) {
            fs_bad |= 1u << 3;
        }
        if (fstatfs(fsfd, &fst) != 0 ||
            fst.f_type != (int64_t)POSIX_STATFS_MAGIC_BKFS)
            fs_bad |= 1u << 4;
        if (fstatfs(1, &fst) != 0 ||
            fst.f_type != (int64_t)POSIX_STATFS_MAGIC_PSEUDO)
            fs_bad |= 1u << 5;
        if (statfs("motd.txt", &fst) != 0 ||
            fst.f_type != (int64_t)POSIX_STATFS_MAGIC_INITRD)
            fs_bad |= 1u << 6;
        if (statfs("posix-fs.tmp", &fst) != 0 ||
            fst.f_type != (int64_t)POSIX_STATFS_MAGIC_BKFS)
            fs_bad |= 1u << 7;
        if (statfs("posix-nope.tmp", &fst) != -1 || errno != ENOENT)
            fs_bad |= 1u << 8;
        if (fstatfs(900, &fst) != -1 || errno != EBADF) fs_bad |= 1u << 9;

        if (__bk_mkdirat(AT_FDCWD, "posix-fs.tmp", 0700) != -EEXIST)
            fs_bad |= 1u << 10;
        if (__bk_mkdirat(AT_FDCWD, "posix-dir.tmp", 0700) != -EOPNOTSUPP)
            fs_bad |= 1u << 11;
        if (__bk_mkdirat(AT_FDCWD, "/", 0700) != -EEXIST)
            fs_bad |= 1u << 12;
        if (__bk_mkdirat(AT_FDCWD, "posix-dir.tmp", 010000) != -EINVAL)
            fs_bad |= 1u << 13;

        if (__bk_linkat(AT_FDCWD, "posix-fs.tmp", AT_FDCWD, "posix-link.tmp",
                        0) != -EOPNOTSUPP)
            fs_bad |= 1u << 14;
        if (__bk_linkat(AT_FDCWD, "posix-nope.tmp", AT_FDCWD,
                        "posix-link.tmp", 0) != -ENOENT)
            fs_bad |= 1u << 15;
        if (__bk_linkat(AT_FDCWD, "motd.txt", AT_FDCWD, "posix-link.tmp", 0) !=
            -EROFS)
            fs_bad |= 1u << 16;
        if (__bk_symlinkat("target", AT_FDCWD, "posix-link.tmp") !=
            -EOPNOTSUPP)
            fs_bad |= 1u << 17;
        if (__bk_symlinkat("target", AT_FDCWD, "posix-fs.tmp") != -EEXIST)
            fs_bad |= 1u << 18;

        char lbuf[16];
        if (__bk_readlinkat(AT_FDCWD, "posix-fs.tmp", lbuf, sizeof(lbuf)) !=
            -EINVAL)
            fs_bad |= 1u << 19;
        if (__bk_readlinkat(AT_FDCWD, "motd.txt", lbuf, sizeof(lbuf)) !=
            -EINVAL)
            fs_bad |= 1u << 20;
        if (__bk_readlinkat(AT_FDCWD, "posix-nope.tmp", lbuf, sizeof(lbuf)) !=
            -ENOENT)
            fs_bad |= 1u << 21;
        if (__bk_readlinkat(AT_FDCWD, "posix-fs.tmp", lbuf, 0) != -EINVAL)
            fs_bad |= 1u << 22;

        if (__bk_chdir("/") != 0) fs_bad |= 1u << 23;
        if (__bk_chdir("posix-fs.tmp") != -ENOTDIR) fs_bad |= 1u << 24;
        if (__bk_chdir("posix-nope.tmp") != -ENOENT) fs_bad |= 1u << 25;
        if (__bk_fchdir(fsfd) != -ENOTDIR) fs_bad |= 1u << 26;
        if (__bk_fchdir(900) != -EBADF) fs_bad |= 1u << 27;
        close(fsfd);
    }
    int fsdfd = openat(AT_FDCWD, "/", POSIX_O_RDONLY | POSIX_O_DIRECTORY, 0);
    if (fsdfd < 0) {
        fs_bad |= 1u << 28;
    } else {
        if (__bk_fchdir(fsdfd) != 0) fs_bad |= 1u << 29;
        close(fsdfd);
    }
    (void)__bk_unlinkat(AT_FDCWD, "posix-fs.tmp", 0);
    if (fs_bad == 0) {
        puts("[posix] statfs reports capacity and the flat root rejects directories and links");
    } else {
        printf("[posix] filesystem/namespace syscalls failed: bad=0x%x\n",
               fs_bad);
        failures++;
    }

    // fcntl/ioctl: descriptor status flags, F_DUPFD, FD_CLOEXEC across exec,
    // and the tty metadata ioctls answered by the kernel console.
    unsigned fc_bad = 0;
    int console_fl = fcntl(1, F_GETFL);
    if (console_fl < 0 || (console_fl & POSIX_O_ACCMODE) != POSIX_O_RDWR ||
        !(console_fl & POSIX_O_LARGEFILE))
        fc_bad |= 1u << 0;
    posix_winsize_t ws;
    memset(&ws, 0, sizeof(ws));
    if (ioctl(1, TIOCGWINSZ, &ws) != 0 || ws.ws_row == 0 || ws.ws_col == 0)
        fc_bad |= 1u << 1;
    posix_termios_t tio;
    memset(&tio, 0, sizeof(tio));
    if (ioctl(1, TCGETS, &tio) != 0 || (tio.c_lflag & 0x2) == 0 ||
        tio.c_cc[6] != 1)
        fc_bad |= 1u << 2;
    errno = 0;
    if (ioctl(1, 0xdeadbeefUL, 0) != -1 || errno != ENOTTY)
        fc_bad |= 1u << 3;

    int fcntl_fd = open("fcntl-test.tmp", O_CREAT | O_TRUNC | O_RDWR);
    if (fcntl_fd < 0) {
        fc_bad |= 1u << 4;
    } else {
        errno = 0;
        if (ioctl(fcntl_fd, TIOCGWINSZ, &ws) != -1 || errno != ENOTTY)
            fc_bad |= 1u << 5;
        errno = 0;
        if (fcntl(100, F_GETFD) != -1 || errno != EBADF)
            fc_bad |= 1u << 6;
        if (fcntl(fcntl_fd, F_GETFD) != 0 ||
            fcntl(fcntl_fd, F_SETFD, FD_CLOEXEC) != 0 ||
            fcntl(fcntl_fd, F_GETFD) != FD_CLOEXEC ||
            fcntl(fcntl_fd, F_SETFD, 0) != 0 ||
            fcntl(fcntl_fd, F_GETFD) != 0)
            fc_bad |= 1u << 7;
        // O_APPEND sends every write to the current EOF regardless of offset.
        int append_w = (int)write(fcntl_fd, "hi", 2);
        int setfl = fcntl(fcntl_fd, F_SETFL, POSIX_O_APPEND);
        int append_fl = fcntl(fcntl_fd, F_GETFL);
        int bang_w = (int)write(fcntl_fd, "!", 1);
        int nb_set = fcntl(fcntl_fd, F_SETFL,
                           POSIX_O_NONBLOCK | POSIX_O_APPEND);
        int nb_fl = fcntl(fcntl_fd, F_GETFL);
        if (append_w != 2 || lseek(fcntl_fd, 0, SEEK_SET) != 0 ||
            setfl != 0 || (append_fl & POSIX_O_APPEND) == 0 ||
            bang_w != 1 || nb_set != 0 ||
            (nb_fl & POSIX_O_NONBLOCK) == 0)
            fc_bad |= 1u << 8;
        char fcbuf[4];
        memset(fcbuf, 0, sizeof(fcbuf));
        int rb = lseek(fcntl_fd, 0, SEEK_SET) == 0
                     ? (int)read(fcntl_fd, fcbuf, 3) : -1;
        if (rb != 3 || memcmp(fcbuf, "hi!", 3) != 0)
            fc_bad |= 1u << 9;
        int dupfd = fcntl(fcntl_fd, F_DUPFD, 10);
        if (dupfd < 10 || dupfd == fcntl_fd || fstat(dupfd, &st) != 0)
            fc_bad |= 1u << 10;
        if (dupfd >= 0) close(dupfd);
        // FD_CLOEXEC closes the descriptor across exec: the control child (no
        // FD_CLOEXEC) still reads hello.txt, the flagged one gets EBADF.
        int probe_fd = open("hello.txt", O_RDONLY);
        if (probe_fd < 0) {
            fc_bad |= 1u << 11;
        } else {
            if (run_cloexec_probe(probe_fd) != 1) fc_bad |= 1u << 12;
            if (fcntl(probe_fd, F_SETFD, FD_CLOEXEC) != 0)
                fc_bad |= 1u << 13;
            else if (run_cloexec_probe(probe_fd) != 0)
                fc_bad |= 1u << 14;
        }
        if (probe_fd >= 0) close(probe_fd);
        close(fcntl_fd);
    }
    if (fc_bad == 0) {
        puts("[posix] fcntl/ioctl manage descriptor flags and tty metadata");
    } else {
        printf("[posix] fcntl/ioctl failed: bad=0x%x fd=%d fl=0x%x\n",
               fc_bad, fcntl_fd, console_fl);
        failures++;
    }

    // readv/writev: scatter-gather through the kernel syscalls (a pipe) and
    // through the VFS broker (a proxy descriptor), plus argument validation.
    unsigned rw_bad = 0;
    int rw_pipe[2] = {-1, -1};
    if (pipe(rw_pipe) != 0) {
        rw_bad |= 1u << 0;
    } else {
        posix_iovec_t wv[3];
        wv[0].iov_base = "scatter";
        wv[0].iov_len = 7;
        wv[1].iov_base = "-";
        wv[1].iov_len = 1;
        wv[2].iov_base = "gather";
        wv[2].iov_len = 6;
        if (writev(rw_pipe[1], wv, 3) != 14) rw_bad |= 1u << 1;
        char seg_a[8];
        char seg_b[16];
        memset(seg_a, 0, sizeof(seg_a));
        memset(seg_b, 0, sizeof(seg_b));
        posix_iovec_t rv[2];
        rv[0].iov_base = seg_a;
        rv[0].iov_len = sizeof(seg_a);
        rv[1].iov_base = seg_b;
        rv[1].iov_len = sizeof(seg_b);
        // The pipe holds 14 bytes: the 8-byte segment fills and the 16-byte one
        // returns the remaining 6, so the short segment ends the vector.
        if (readv(rw_pipe[0], rv, 2) != 14 ||
            memcmp(seg_a, "scatter-", 8) != 0 ||
            memcmp(seg_b, "gather", 6) != 0)
            rw_bad |= 1u << 2;
        // The pipe is blocking by default, so an empty read must sleep rather
        // than fail. Make the descriptor non-blocking for the EAGAIN check.
        int rfl = fcntl(rw_pipe[0], F_GETFL);
        (void)fcntl(rw_pipe[0], F_SETFL, rfl | POSIX_O_NONBLOCK);
        errno = 0;
        if (readv(rw_pipe[0], rv, 1) != -1 || errno != EAGAIN)
            rw_bad |= 1u << 3;
        close(rw_pipe[0]);
        close(rw_pipe[1]);
    }

    int proxy_fd = vfs_open("readv-proxy.tmp", O_CREAT | O_RDWR);
    if (proxy_fd < 0) {
        rw_bad |= 1u << 4;
    } else {
        posix_iovec_t pw[2];
        pw[0].iov_base = "01234567";
        pw[0].iov_len = 8;
        pw[1].iov_base = "89abcdef";
        pw[1].iov_len = 8;
        if (writev(proxy_fd, pw, 2) != 16) rw_bad |= 1u << 5;
        char pa[9];
        char pb[9];
        memset(pa, 0, sizeof(pa));
        memset(pb, 0, sizeof(pb));
        posix_iovec_t pr[2];
        pr[0].iov_base = pa;
        pr[0].iov_len = 8;
        pr[1].iov_base = pb;
        pr[1].iov_len = 8;
        if (lseek(proxy_fd, 0, SEEK_SET) != 0 ||
            readv(proxy_fd, pr, 2) != 16 ||
            memcmp(pa, "01234567", 8) != 0 ||
            memcmp(pb, "89abcdef", 8) != 0)
            rw_bad |= 1u << 6;

        errno = 0;
        if (readv(proxy_fd, pr, -1) != -1 || errno != EINVAL) rw_bad |= 1u << 7;
        errno = 0;
        if (writev(proxy_fd, pr, POSIX_IOV_MAX + 1) != -1 || errno != EINVAL)
            rw_bad |= 1u << 8;
        errno = 0;
        if (writev(proxy_fd, 0, 1) != -1 || errno != EFAULT) rw_bad |= 1u << 9;
        errno = 0;
        if (writev(100, pw, 1) != -1 || errno != EBADF) rw_bad |= 1u << 10;
        posix_iovec_t too_big[2];
        too_big[0].iov_base = pa;
        too_big[0].iov_len = (unsigned long)INT64_MAX;
        too_big[1].iov_base = pa;
        too_big[1].iov_len = 2;
        errno = 0;
        if (readv(proxy_fd, too_big, 2) != -1 || errno != EOVERFLOW)
            rw_bad |= 1u << 11;
        posix_iovec_t null_seg[1];
        null_seg[0].iov_base = 0;
        null_seg[0].iov_len = 4;
        errno = 0;
        if (writev(proxy_fd, null_seg, 1) != -1 || errno != EFAULT)
            rw_bad |= 1u << 12;
        // An empty vector transfers nothing and succeeds.
        if (readv(proxy_fd, pr, 0) != 0 || writev(proxy_fd, pr, 0) != 0)
            rw_bad |= 1u << 13;
        close(proxy_fd);
    }
    if (rw_bad == 0) {
        puts("[posix] readv/writev scatter-gather over pipes and VFS proxies");
    } else {
        printf("[posix] readv/writev failed: bad=0x%x\n", rw_bad);
        failures++;
    }

    // getcwd/access/openat: the flat-root path layer. openat() takes POSIX O_*
    // flags and returns a kernel descriptor (not a VFS proxy).
    unsigned pl_bad = 0;
    char cwd[8];
    memset(cwd, 0, sizeof(cwd));
    char *cwd_ret = getcwd(cwd, sizeof(cwd));
    if (cwd_ret != cwd || cwd[0] != '/' || cwd[1] != 0) pl_bad |= 1u << 0;
    errno = 0;
    if (getcwd(cwd, 1) != 0 || errno != ERANGE) pl_bad |= 1u << 1;
    char *alloc_cwd = getcwd(0, 0);
    if (!alloc_cwd || alloc_cwd[0] != '/' || alloc_cwd[1] != 0)
        pl_bad |= 1u << 2;
    if (access("hello.txt", F_OK) != 0 || access("hello.txt", R_OK) != 0)
        pl_bad |= 1u << 3;
    errno = 0;
    if (access("no-such-file.tmp", F_OK) != -1 || errno != ENOENT)
        pl_bad |= 1u << 4;
    errno = 0;
    if (access("hello.txt", 8) != -1 || errno != EINVAL) pl_bad |= 1u << 5;

    int oat_fd = openat(AT_FDCWD, "openat-test.tmp",
                        POSIX_O_CREAT | POSIX_O_RDWR | POSIX_O_CLOEXEC, 0600);
    if (oat_fd < 3) {
        pl_bad |= 1u << 6;
    } else {
        char oat_buf[8];
        memset(oat_buf, 0, sizeof(oat_buf));
        if (write(oat_fd, "openat!", 7) != 7 ||
            lseek(oat_fd, 0, SEEK_SET) != 0 ||
            read(oat_fd, oat_buf, 7) != 7 ||
            memcmp(oat_buf, "openat!", 7) != 0)
            pl_bad |= 1u << 7;
        if (fstat(oat_fd, &st) != 0 || !S_ISREG(st.st_mode) ||
            (st.st_mode & 0777) != 0600 || st.st_size != 7)
            pl_bad |= 1u << 8;
        if (fcntl(oat_fd, F_GETFD) != FD_CLOEXEC) pl_bad |= 1u << 9;
        close(oat_fd);
        // The created file is owner-rw only: execute permission is denied.
        errno = 0;
        if (access("openat-test.tmp", X_OK) != -1 || errno != EACCES)
            pl_bad |= 1u << 10;
        if (access("openat-test.tmp", R_OK | W_OK) != 0) pl_bad |= 1u << 11;
        // An absolute path ignores dirfd, and the flat namespace strips "/".
        int abs_fd = openat(1, "/openat-test.tmp", POSIX_O_RDONLY, 0);
        if (abs_fd < 3) pl_bad |= 1u << 12;
        if (abs_fd >= 0) close(abs_fd);
        errno = 0;
        if (openat(AT_FDCWD, "openat-test.tmp",
                   POSIX_O_CREAT | POSIX_O_EXCL | POSIX_O_RDWR, 0600) != -1 ||
            errno != EEXIST)
            pl_bad |= 1u << 13;
        errno = 0;
        if (openat(AT_FDCWD, "openat-test.tmp",
                   POSIX_O_RDONLY | POSIX_O_TRUNC, 0) != -1 || errno != EINVAL)
            pl_bad |= 1u << 14;
        errno = 0;
        if (openat(1, "relative-name.tmp", POSIX_O_RDONLY, 0) != -1 ||
            errno != ENOTDIR)
            pl_bad |= 1u << 15;
        errno = 0;
        if (openat(100, "relative-name.tmp", POSIX_O_RDONLY, 0) != -1 ||
            errno != EBADF)
            pl_bad |= 1u << 16;
        errno = 0;
        if (openat(AT_FDCWD, 0, POSIX_O_RDONLY, 0) != -1 || errno != EFAULT)
            pl_bad |= 1u << 17;
        // The flat root is the one directory: a read-only open yields a
        // directory descriptor, while write access is EISDIR.
        int root_fd = openat(AT_FDCWD, "/",
                             POSIX_O_RDONLY | POSIX_O_DIRECTORY, 0);
        if (root_fd < 3) pl_bad |= 1u << 18;
        if (root_fd >= 0) close(root_fd);
        errno = 0;
        if (openat(AT_FDCWD, "/", POSIX_O_WRONLY, 0) != -1 || errno != EISDIR)
            pl_bad |= 1u << 20;
        errno = 0;
        if (openat(AT_FDCWD, "openat-test.tmp", 0x40000000, 0) != -1 ||
            errno != EINVAL)
            pl_bad |= 1u << 19;
    }
    if (pl_bad == 0) {
        puts("[posix] getcwd/access/openat resolve the flat root");
    } else {
        printf("[posix] getcwd/access/openat failed: bad=0x%x\n", pl_bad);
        failures++;
    }

    // POSIX-shaped descriptor syscalls (errno-returning variants) and the
    // fstatat/dup3/pipe2 helpers a stock libc uses.
    unsigned pd_bad = 0;
    // openat() returns a kernel descriptor; the legacy open() would return a
    // VFS proxy that only the broker RPC wrappers understand.
    int pfd = openat(AT_FDCWD, "posix-fd-test.tmp",
                     POSIX_O_CREAT | POSIX_O_TRUNC | POSIX_O_RDWR, 0600);
    if (pfd < 0) {
        pd_bad |= 1u << 0;
    } else {
        char pbuf[8];
        memset(pbuf, 0, sizeof(pbuf));
        if (__bk_posix_write(pfd, "posix", 5) != 5) pd_bad |= 1u << 1;
        if (lseek(pfd, 0, SEEK_SET) != 0) pd_bad |= 1u << 2;
        if (__bk_posix_read(pfd, pbuf, 5) != 5 ||
            memcmp(pbuf, "posix", 5) != 0)
            pd_bad |= 1u << 3;
        if (__bk_posix_read(-1, pbuf, 1) != -EBADF) pd_bad |= 1u << 4;
        if (__bk_posix_write(100, pbuf, 1) != -EBADF) pd_bad |= 1u << 5;
        if (__bk_posix_read(pfd, 0, 1) != -EFAULT) pd_bad |= 1u << 6;
        if (__bk_posix_read(pfd, pbuf, 0) != 0) pd_bad |= 1u << 7;
        if (__bk_set_tid_address(0) != (long)getpid()) pd_bad |= 1u << 8;
        if (__bk_posix_close(pfd) != 0) pd_bad |= 1u << 9;
        if (__bk_posix_close(pfd) != -EBADF) pd_bad |= 1u << 10;
    }

    posix_stat_t pst;
    posix_stat_t sst;
    if (fstatat(AT_FDCWD, "hello.txt", &pst, 0) != 0 ||
        stat("hello.txt", &sst) != 0 || !S_ISREG(pst.st_mode) ||
        pst.st_ino != sst.st_ino || pst.st_size != sst.st_size)
        pd_bad |= 1u << 11;
    errno = 0;
    if (fstatat(AT_FDCWD, "posix-missing.tmp", &pst, 0) != -1 ||
        errno != ENOENT)
        pd_bad |= 1u << 12;
    errno = 0;
    if (fstatat(1, "relative.tmp", &pst, 0) != -1 || errno != ENOTDIR)
        pd_bad |= 1u << 13;
    if (fstatat(AT_FDCWD, "/", &pst, 0) != 0 || !S_ISDIR(pst.st_mode))
        pd_bad |= 1u << 14;
    if (faccessat(AT_FDCWD, "hello.txt", R_OK, 0) != 0)
        pd_bad |= 1u << 23;
    errno = 0;
    if (faccessat(AT_FDCWD, "posix-missing.tmp", F_OK, 0) != -1 ||
        errno != ENOENT)
        pd_bad |= 1u << 24;
    errno = 0;
    if (faccessat(1, "hello.txt", R_OK, 0) != -1 || errno != ENOTDIR)
        pd_bad |= 1u << 25;

    int dp[2] = { -1, -1 };
    if (pipe2(dp, POSIX_O_CLOEXEC | POSIX_O_NONBLOCK) != 0) {
        pd_bad |= 1u << 15;
    } else {
        if (fcntl(dp[0], F_GETFD) != FD_CLOEXEC ||
            fcntl(dp[1], F_GETFD) != FD_CLOEXEC ||
            (fcntl(dp[0], F_GETFL) & POSIX_O_NONBLOCK) == 0 ||
            (fcntl(dp[1], F_GETFL) & POSIX_O_NONBLOCK) == 0)
            pd_bad |= 1u << 16;
        if (write(dp[1], "dup", 3) != 3) pd_bad |= 1u << 17;
        char dbuf[4];
        memset(dbuf, 0, sizeof(dbuf));
        if (read(dp[0], dbuf, 3) != 3 || memcmp(dbuf, "dup", 3) != 0)
            pd_bad |= 1u << 18;
        errno = 0;
        if (dup3(dp[1], dp[1], 0) != -1 || errno != EINVAL)
            pd_bad |= 1u << 19;
        errno = 0;
        if (dup3(dp[1], 9, 0x400000) != -1 || errno != EINVAL)
            pd_bad |= 1u << 20;
        if (dup3(dp[1], 9, POSIX_O_CLOEXEC) != 9) {
            pd_bad |= 1u << 21;
        } else {
            if (fcntl(9, F_GETFD) != FD_CLOEXEC) pd_bad |= 1u << 22;
            close(9);
        }
        close(dp[0]);
        close(dp[1]);
    }
    if (pd_bad == 0) {
        puts("[posix] errno read/write/close, fstatat, dup3 and pipe2");
    } else {
        printf("[posix] posix fd syscalls failed: bad=0x%x\n", pd_bad);
        failures++;
    }

    // Directory enumeration, unlinkat and poll/ppoll over the flat root.
    unsigned dd_bad = 0;
    int dir_fd = openat(AT_FDCWD, "/",
                        POSIX_O_RDONLY | POSIX_O_DIRECTORY, 0);
    if (dir_fd < 3) {
        dd_bad |= 1u << 0;
    } else {
        if (fstat(dir_fd, &st) != 0 || !S_ISDIR(st.st_mode))
            dd_bad |= 1u << 1;
        char ent[512];
        int total_entries = 0, saw_dot = 0, saw_hello = 0, saw_test = 0;
        for (;;) {
            int n = getdents64(dir_fd, ent, sizeof(ent));
            if (n < 0) { dd_bad |= 1u << 2; break; }
            if (n == 0) break;
            int off = 0;
            while (off < n) {
                posix_dirent64_t *d =
                    (posix_dirent64_t *)(void *)(ent + off);
                if (d->d_reclen < 24 || off + d->d_reclen > n) {
                    dd_bad |= 1u << 3;
                    break;
                }
                if (name_equals(d->d_name, ".")) saw_dot = 1;
                if (name_equals(d->d_name, "hello.txt")) saw_hello = 1;
                if (name_equals(d->d_name, "test.elf")) saw_test = 1;
                total_entries++;
                off += d->d_reclen;
            }
            if (dd_bad & (1u << 3)) break;
        }
        if (!saw_dot || !saw_hello || !saw_test || total_entries < 4)
            dd_bad |= 1u << 4;
        char dir_byte[4];
        if (__bk_posix_read(dir_fd, dir_byte, 1) != -EISDIR)
            dd_bad |= 1u << 5;
        close(dir_fd);
    }

    int ufd = openat(AT_FDCWD, "unlink-test.tmp",
                     POSIX_O_CREAT | POSIX_O_RDWR, 0600);
    if (ufd < 3) {
        dd_bad |= 1u << 6;
    } else {
        close(ufd);
        if (unlinkat(AT_FDCWD, "unlink-test.tmp", 0) != 0)
            dd_bad |= 1u << 7;
        errno = 0;
        if (openat(AT_FDCWD, "unlink-test.tmp", POSIX_O_RDONLY, 0) != -1 ||
            errno != ENOENT)
            dd_bad |= 1u << 8;
    }
    errno = 0;
    if (unlinkat(AT_FDCWD, "unlink-test.tmp", 0) != -1 || errno != ENOENT)
        dd_bad |= 1u << 9;
    errno = 0;
    if (unlinkat(AT_FDCWD, "hello.txt", 0) != -1 || errno != EROFS)
        dd_bad |= 1u << 10;
    errno = 0;
    if (unlinkat(AT_FDCWD, "/", 0) != -1 || errno != EISDIR)
        dd_bad |= 1u << 11;
    errno = 0;
    if (unlinkat(1, "relative.tmp", 0) != -1 || errno != ENOTDIR)
        dd_bad |= 1u << 12;

    int pp[2] = { -1, -1 };
    if (pipe2(pp, 0) != 0) {
        dd_bad |= 1u << 13;
    } else {
        posix_pollfd_t pfds[2];
        pfds[0].fd = pp[0];
        pfds[0].events = POLLIN;
        pfds[0].revents = 0x7f;
        pfds[1].fd = pp[1];
        pfds[1].events = POLLOUT;
        pfds[1].revents = 0x7f;
        if (poll(pfds, 2, 0) != 1 || pfds[0].revents != 0 ||
            (pfds[1].revents & POLLOUT) == 0)
            dd_bad |= 1u << 14;
        if (write(pp[1], "p", 1) != 1) dd_bad |= 1u << 15;
        if (poll(pfds, 2, 0) != 2 || (pfds[0].revents & POLLIN) == 0)
            dd_bad |= 1u << 16;
        posix_pollfd_t badfd;
        badfd.fd = 100;
        badfd.events = POLLIN;
        badfd.revents = 0;
        if (poll(&badfd, 1, 0) != 1 || badfd.revents != POLLNVAL)
            dd_bad |= 1u << 17;
        posix_timespec_t zero_ts = { 0, 0 };
        if (ppoll(pfds, 2, &zero_ts, 0) != 2) dd_bad |= 1u << 18;

        int tp[2] = { -1, -1 };
        if (pipe2(tp, 0) != 0) {
            dd_bad |= 1u << 21;
        } else {
            posix_pollfd_t rd;
            rd.fd = tp[0];
            rd.events = POLLIN;
            rd.revents = 0;
            posix_timespec_t ts = { 0, 20000000 };   // 20 ms
            if (ppoll(&rd, 1, &ts, 0) != 0 || rd.revents != 0)
                dd_bad |= 1u << 19;
            close(tp[1]);
            rd.revents = 0;
            if (poll(&rd, 1, 0) != 1 ||
                (rd.revents & (POLLIN | POLLHUP)) == 0)
                dd_bad |= 1u << 20;
            close(tp[0]);
        }
        // A blocking poll(-1) must be woken by a peer's write.
        int bp[2] = { -1, -1 };
        if (pipe2(bp, 0) != 0) {
            dd_bad |= 1u << 22;
        } else {
            int child = fork();
            if (child == 0) {
                close(bp[0]);
                write(bp[1], "w", 1);
                close(bp[1]);
                exit(0);
            }
            close(bp[1]);
            if (child < 0) {
                dd_bad |= 1u << 23;
            } else {
                posix_pollfd_t bpfd;
                bpfd.fd = bp[0];
                bpfd.events = POLLIN;
                bpfd.revents = 0;
                if (poll(&bpfd, 1, -1) != 1 ||
                    (bpfd.revents & POLLIN) == 0)
                    dd_bad |= 1u << 24;
                char wb;
                if (read(bp[0], &wb, 1) != 1 || wb != 'w')
                    dd_bad |= 1u << 25;
                wait_child(child);
            }
            close(bp[0]);
        }
        close(pp[0]);
        close(pp[1]);
    }
    if (dd_bad == 0) {
        puts("[posix] getdents64, unlinkat and poll/ppoll over the flat root");
    } else {
        printf("[posix] directory/poll syscalls failed: bad=0x%x\n", dd_bad);
        failures++;
    }

    // wait4/waitid: the encoded wait status, WNOHANG, the SIGCHLD siginfo_t
    // and signal termination.
    unsigned wt_bad = 0;
    int wc = fork();
    if (wc == 0) exit(7);
    if (wc < 0) {
        wt_bad |= 1u << 0;
    } else {
        int wst = -1;
        if (wait4(wc, &wst, 0, 0) != wc) wt_bad |= 1u << 1;
        if (((wst >> 8) & 0xff) != 7) wt_bad |= 1u << 2;
        errno = 0;
        if (wait4(wc, &wst, 0, 0) != -1 || errno != ECHILD)
            wt_bad |= 1u << 3;
    }

    int hp[2] = { -1, -1 };
    if (pipe2(hp, 0) != 0) {
        wt_bad |= 1u << 4;
    } else {
        int wc2 = fork();
        if (wc2 == 0) {
            close(hp[0]);
            close(hp[1]);
            posix_timespec_t nap = { 0, 50000000 };   // 50 ms
            nanosleep(&nap, 0);
            exit(3);
        }
        close(hp[0]);
        close(hp[1]);
        if (wc2 < 0) {
            wt_bad |= 1u << 5;
        } else {
            int wst = 0x7f;
            if (wait4(wc2, &wst, WNOHANG, 0) != 0 || wst != 0)
                wt_bad |= 1u << 6;
            wst = 0;
            if (wait4(wc2, &wst, 0, 0) != wc2 || ((wst >> 8) & 0xff) != 3)
                wt_bad |= 1u << 7;
        }
    }

    int wc3 = fork();
    if (wc3 == 0) exit(9);
    if (wc3 < 0) {
        wt_bad |= 1u << 8;
    } else {
        posix_siginfo_t si;
        memset(&si, 0, sizeof(si));
        errno = 0;
        if (waitid(P_PID, wc3, &si, WEXITED) != 0) {
            wt_bad |= 1u << 9;
        } else if (si.si_signo != SIGCHLD || si.si_code != CLD_EXITED ||
                   si._sifields._chld.si_pid != wc3 ||
                   si._sifields._chld.si_status != 9) {
            wt_bad |= 1u << 10;
        }
    }

    // A blocking read on an empty pipe sleeps until the writer sends data or
    // closes its end. The kernel reports the empty state as EAGAIN and the
    // dispatcher retries the SVC after a wake, so a stock libc never sees a
    // spurious error on a normal read() handshake.
    {
        int bp[2] = { -1, -1 };
        if (pipe2(bp, 0) != 0) {
            wt_bad |= 1u << 16;
        } else {
            int bpc = fork();
            if (bpc == 0) {
                close(bp[0]);
                posix_timespec_t nap = { 0, 50000000 };
                nanosleep(&nap, 0);
                char c = 'z';
                if (write(bp[1], &c, 1) != 1) exit(1);
                close(bp[1]);
                exit(0);
            }
            if (bpc < 0) {
                wt_bad |= 1u << 16;
                close(bp[0]);
                close(bp[1]);
            } else {
                close(bp[1]);
                char c = 0;
                long r1 = read(bp[0], &c, 1);
                char d = 0;
                long r2 = read(bp[0], &d, 1);
                close(bp[0]);
                int bst = 0;
                if (wait4(bpc, &bst, 0, 0) != bpc) wt_bad |= 1u << 16;
                if (r1 != 1 || c != 'z' || r2 != 0) wt_bad |= 1u << 16;
            }
        }
    }

    // A killed child is reported as WIFSIGNALED: the signal is in the low 7
    // bits of the wait4() status.
    int wc4 = fork();
    if (wc4 == 0) {
        for (;;) yield();
    }
    if (wc4 < 0) {
        wt_bad |= 1u << 11;
    } else {
        if (kill(wc4, SIGTERM) != 0) wt_bad |= 1u << 12;
        int wst = 0;
        if (wait4(wc4, &wst, 0, 0) != wc4 || (wst & 0x7f) != SIGTERM)
            wt_bad |= 1u << 13;
    }

    // clone(SIGCHLD) is the POSIX-shaped fork a stock libc uses.
    long cc = __bk_clone(SIGCHLD, 0, 0, 0, 0);
    if (cc == 0) {
        exit(6);
    } else if (cc < 0) {
        wt_bad |= 1u << 14;
    } else {
        int wst = 0;
        if (wait4((int)cc, &wst, 0, 0) != (int)cc ||
            ((wst >> 8) & 0xff) != 6)
            wt_bad |= 1u << 15;
    }

    // Identity, process groups and resource limits.
    unsigned id_bad = 0;
    if (__bk_getuid() != (long)getuid()) id_bad |= 1u << 0;
    if (__bk_geteuid() != (long)geteuid()) id_bad |= 1u << 1;
    if (__bk_getgid() != (long)getgid()) id_bad |= 1u << 2;
    if (__bk_getegid() != (long)getegid()) id_bad |= 1u << 3;
    if (__bk_gettid() != (long)getpid()) id_bad |= 1u << 4;
    if (__bk_getpgid(0) <= 0) id_bad |= 1u << 5;
    if (__bk_getpgid(0x7fffffff) != -ESRCH) id_bad |= 1u << 6;
    // Process groups: a child inherits its parent's group, setsid() makes it a
    // session leader, and setpgid(0,0) is then a no-op.
    int pgc = fork();
    if (pgc == 0) {
        long sid = __bk_setsid();
        int ok = sid == (long)getpid() &&
                 __bk_getsid(0) == (long)getpid() &&
                 __bk_getpgid(0) == (long)getpid() &&
                 // A session leader cannot change (or re-affirm) its group.
                 __bk_setpgid(0, 0) == -EPERM;
        exit(ok ? 0 : 1);
    } else if (pgc > 0) {
        int st = IPC_EAGAIN;
        while (st == IPC_EAGAIN) { st = wait(pgc); if (st == IPC_EAGAIN) yield(); }
        if (st != 0) id_bad |= 1u << 7;
    } else {
        id_bad |= 1u << 7;
    }
    // A parent may move its own child into a new group before it execs.
    int pgc2 = fork();
    if (pgc2 == 0) {
        for (int i = 0; i < 100000; i++) yield();
        exit(0);
    } else if (pgc2 > 0) {
        if (__bk_setpgid(pgc2, pgc2) != 0 ||
            __bk_getpgid(pgc2) != (long)pgc2)
            id_bad |= 1u << 8;
        int st = IPC_EAGAIN;
        while (st == IPC_EAGAIN) { st = wait(pgc2); if (st == IPC_EAGAIN) yield(); }
    } else {
        id_bad |= 1u << 8;
    }

    posix_rlimit_t rl;
    memset(&rl, 0, sizeof(rl));
    if (__bk_getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur != 16 ||
        rl.rlim_max != 16)
        id_bad |= 1u << 10;
    posix_rlimit_t nl = { 64, 64 };
    if (__bk_setrlimit(RLIMIT_NOFILE, &nl) != 0) id_bad |= 1u << 11;
    posix_rlimit_t old_lim;
    memset(&old_lim, 0, sizeof(old_lim));
    if (__bk_prlimit64(0, RLIMIT_NOFILE, 0, &old_lim) != 0 ||
        old_lim.rlim_max != 16)
        id_bad |= 1u << 12;
    if (__bk_getrlimit(RLIMIT_NLIMITS, &rl) != -EINVAL) id_bad |= 1u << 13;
    if (__bk_getrlimit(RLIMIT_STACK, &rl) != 0 || rl.rlim_cur == 0)
        id_bad |= 1u << 16;
    if (__bk_umask(077) != 022) id_bad |= 1u << 14;
    if (__bk_umask(022) != 077) id_bad |= 1u << 15;

    if (id_bad == 0) {
        puts("[posix] identity, process groups, rlimits and umask");
    } else {
        printf("[posix] identity/rlimit syscalls failed: bad=0x%x\n", id_bad);
        failures++;
    }

    if (wt_bad == 0) {
        puts("[posix] wait4/waitid report exit codes, signals and SIGCHLD info");
    } else {
        printf("[posix] wait4/waitid failed: bad=0x%x\n", wt_bad);
        failures++;
    }

    return failures;
}

static int console_stdio_requires_capability(void) {
    int child = fork();
    if (child == 0) {
        char byte = 0;
        int close_result = close(3);
        long read_result = close_result == 0 ? read(0, &byte, 1) : 0;
        long write_result = close_result == 0 ? write(1, "x", 1) : 0;
        exit(close_result == 0 && read_result == -1 && write_result == -1
                 ? 42 : 43);
    }
    if (child < 0) return 0;

    int status = IPC_EAGAIN;
    while (status == IPC_EAGAIN) {
        status = wait(child);
        if (status == IPC_EAGAIN) yield();
    }
    return status == 42;
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "--cloexec-probe") == 0) {
        int fd = atoi(argv[2]);
        char byte = 0;
        // 1: the descriptor survived exec and still reads; 0: it was closed.
        return read(fd, &byte, 1) == 1 && byte == 'H' ? 1 : 0;
    }

    if (argc == 3 && strcmp(argv[1], "--vfs-read-fd") == 0) {
        int fd = atoi(argv[2]);
        char byte = 0;
        return vfs_fd_control(fd, 0) ==
                (FD_RIGHT_READ | FD_RIGHT_DELEGATE) &&
            fd_restrict(fd, FD_RIGHT_READ | FD_RIGHT_WRITE) == -1 &&
            write(fd, "x", 1) == -1 &&
            read(fd, &byte, 1) == 1 && byte == 'H' ? 0 : 1;
    }

    if (argc == 3 && strcmp(argv[1], "--exec-cycle") == 0) {
        int remaining = atoi(argv[2]);
        if (remaining <= 0) return 0;

        char next_count[12];
        itoa(remaining - 1, next_count);
        char *next_argv[] = {"test.elf", "--exec-cycle", next_count, 0};
        return exec("test.elf", next_argv) == -1 ? 1 : 2;
    }

    // Children of the execve/vfork checks in run_posix_exec_tests().
    if (argc == 2 && strcmp(argv[1], "--execve-child") == 0) return 7;
    if (argc == 2 && strcmp(argv[1], "--vfork-child") == 0) return 9;

    printf("=== security and COW tests ===\n");
    int failures = 0;

    if (getuid() == 1000 && geteuid() == 1000) {
        puts("[cred] unprivileged identity OK");
    } else {
        puts("[cred] unexpected user identity");
        failures++;
    }

    failures += run_posix_tests();
    failures += run_posix_mmap_tests();
    failures += run_posix_mmap_file_tests();
    failures += run_posix_thread_tests();
    failures += run_posix_robust_futex_tests();
    failures += run_posix_exec_tests();
    failures += run_posix_pi_futex_tests();
    failures += run_posix_signal_tests();
    failures += run_sysinfo_tests();

    if (console_stdio_requires_capability()) {
        puts("[console] stdin/stdout require the inherited IPC capability");
    } else {
        puts("[console] stdio was available without its IPC capability");
        failures++;
    }

    char **bad_argv_vector = (char **)(uintptr_t)0x20000000ULL;
    char *bad_argv_string[] = {
        "whoami.elf", (char *)(uintptr_t)0x20000000ULL, 0
    };
    char *unterminated_argv[17];
    for (int i = 0; i < 17; i++) unterminated_argv[i] = "arg";
    char long_argument[128];
    memset(long_argument, 'x', sizeof(long_argument));
    char *long_argv[] = {"whoami.elf", long_argument, 0};
    if (exec_rejects_bad_argv(bad_argv_vector) &&
        exec_rejects_bad_argv(bad_argv_string) &&
        exec_rejects_bad_argv(unterminated_argv) &&
        exec_rejects_bad_argv(long_argv)) {
        puts("[exec] malformed argv rejected at syscall boundary");
    } else {
        puts("[exec] malformed argv was accepted");
        failures++;
    }

    int vfs_initrd_fd = vfs_open("hello.txt", O_RDONLY);
    char vfs_initrd_data[14] = {0};
    int vfs_initrd_ok = vfs_initrd_fd >= 0 &&
        read(vfs_initrd_fd, vfs_initrd_data, sizeof(vfs_initrd_data) - 1) == 13 &&
        memcmp(vfs_initrd_data, "Hello, world!", 13) == 0 &&
        vfs_open("hello.txt", O_WRONLY) == -1 &&
        vfs_open("vfs-missing.tmp", O_RDONLY) == -1;
    int backend_open_denied =
        open_backend("hello.txt", O_RDONLY) == -1;
    int vfs_rights_fds[2] = {-1, -1};
    int vfs_proxy_isolated = vfs_initrd_fd >= 0 &&
        ipc_pair(vfs_rights_fds) == 0 &&
        vfs_fd_control(vfs_rights_fds[0], FD_RIGHT_READ) == -1 &&
        vfs_fd_control(vfs_rights_fds[0], VFS_FD_REGISTER |
                        FD_RIGHT_READ) == -1 &&
        ipc_send_file(vfs_rights_fds[0], "x", 2, vfs_initrd_fd,
                      FD_RIGHT_READ) == -1;
    if (vfs_rights_fds[0] >= 0) close(vfs_rights_fds[0]);
    if (vfs_rights_fds[1] >= 0) close(vfs_rights_fds[1]);
    if (vfs_initrd_fd >= 0) close(vfs_initrd_fd);

    int vfs_bkfs_fd = vfs_open("vfs-broker.tmp",
                               O_CREAT | O_RDWR | O_TRUNC);
    int vfs_bkfs_write = vfs_bkfs_fd >= 0
        ? (int)write(vfs_bkfs_fd, "broker", 7) : -1;
    if (vfs_bkfs_fd >= 0) close(vfs_bkfs_fd);
    vfs_bkfs_fd = vfs_open("vfs-broker.tmp", O_RDONLY);
    char vfs_bkfs_data[8] = {0};
    int vfs_bkfs_ok = vfs_bkfs_fd >= 0 &&
        read(vfs_bkfs_fd, vfs_bkfs_data, sizeof(vfs_bkfs_data) - 1) == 7 &&
        memcmp(vfs_bkfs_data, "broker", 7) == 0;
    if (vfs_bkfs_fd >= 0) close(vfs_bkfs_fd);
    int vfs_exec_fd = vfs_open("hello.txt", O_RDONLY);
    int vfs_exec_ok = 0;
    if (vfs_exec_fd >= 0) {
        char fd_text[12];
        itoa(vfs_exec_fd, fd_text);
        char *exec_args[] = {"test.elf", "--vfs-read-fd", fd_text, 0};
        int child = fork();
        if (child == 0) {
            exec("test.elf", exec_args);
            exit(1);
        }
        if (child > 0) {
            int status = IPC_EAGAIN;
            while (status == IPC_EAGAIN) {
                status = wait(child);
                if (status == IPC_EAGAIN) yield();
            }
            vfs_exec_ok = status == 0;
        }
        close(vfs_exec_fd);
    }
    int vfs_delegate_fd = vfs_open("hello.txt", O_RDONLY);
    int vfs_transport[2] = {-1, -1};
    int vfs_transfer_ok = 0;
    if (vfs_delegate_fd >= 0 &&
        ipc_pair(vfs_transport) == 0) {
        long escalation = ipc_send_vfs(
            vfs_transport[0], "x", 2, vfs_delegate_fd,
            FD_RIGHT_READ | FD_RIGHT_WRITE | FD_RIGHT_DELEGATE);
        long sent = ipc_send_vfs(vfs_transport[0], "file", 5,
                                 vfs_delegate_fd, FD_RIGHT_READ);
        int child = sent == 5 ? fork() : -1;
        if (child == 0) {
            close(vfs_transport[0]);
            close(vfs_delegate_fd);
            int received_fd = -1;
            unsigned int received_rights = 0;
            char message[8];
            long received = ipc_recv_vfs(vfs_transport[1], message,
                                         sizeof(message), &received_fd,
                                         &received_rights);
            char byte = 0;
            int valid = received == 5 &&
                memcmp(message, "file", 5) == 0 &&
                received_fd >= 0 &&
                received_rights == FD_RIGHT_READ &&
                vfs_fd_control(received_fd, 0) == FD_RIGHT_READ &&
                fd_restrict(received_fd,
                            FD_RIGHT_READ | FD_RIGHT_WRITE) == -1 &&
                write(received_fd, "x", 1) == -1 &&
                read(received_fd, &byte, 1) == 1 && byte == 'H';
            if (received_fd >= 0) close(received_fd);
            exit(valid ? 0 : 1);
        } else if (child > 0) {
            close(vfs_transport[1]);
            close(vfs_delegate_fd);
            vfs_delegate_fd = -1;
            int status = IPC_EAGAIN;
            while (status == IPC_EAGAIN) {
                status = wait(child);
                if (status == IPC_EAGAIN) yield();
            }
            vfs_transfer_ok = escalation == -1 && status == 0;
        }
    }
    if (vfs_delegate_fd >= 0) close(vfs_delegate_fd);
    if (vfs_transport[0] >= 0) close(vfs_transport[0]);
    if (vfs_transport[1] >= 0) close(vfs_transport[1]);
    char vfs_large_data[300];
    char vfs_large_result[300] = {0};
    for (int i = 0; i < (int)sizeof(vfs_large_data); i++)
        vfs_large_data[i] = (char)('A' + i % 26);
    int vfs_large_fd = vfs_open("vfs-large.tmp",
                                O_CREAT | O_RDWR | O_TRUNC);
    long vfs_large_first_write = vfs_large_fd >= 0
        ? write(vfs_large_fd, vfs_large_data, sizeof(vfs_large_data)) : -1;
    long vfs_large_second_write = vfs_large_first_write >= 0
        ? write(vfs_large_fd, vfs_large_data + vfs_large_first_write,
                sizeof(vfs_large_data) - (unsigned long)vfs_large_first_write)
        : -1;
    if (vfs_large_fd >= 0) close(vfs_large_fd);
    vfs_large_fd = vfs_open("vfs-large.tmp", O_RDONLY);
    long vfs_large_first_read = vfs_large_fd >= 0
        ? read(vfs_large_fd, vfs_large_result, sizeof(vfs_large_result)) : -1;
    long vfs_large_second_read = vfs_large_first_read >= 0
        ? read(vfs_large_fd, vfs_large_result + vfs_large_first_read,
               sizeof(vfs_large_result) - (unsigned long)vfs_large_first_read)
        : -1;
    long vfs_large_eof = vfs_large_fd >= 0
        ? read(vfs_large_fd, vfs_large_result, 1) : -1;
    if (vfs_large_fd >= 0) close(vfs_large_fd);
    int vfs_chunking_ok = vfs_large_first_write == VFS_IO_DATA_MAX &&
        vfs_large_second_write == 300 - (long)VFS_IO_DATA_MAX &&
        vfs_large_first_read == VFS_IO_DATA_MAX &&
        vfs_large_second_read == 300 - (long)VFS_IO_DATA_MAX &&
        vfs_large_eof == 0 &&
        memcmp(vfs_large_data, vfs_large_result,
               sizeof(vfs_large_data)) == 0;
    int vfs_reopen_ok = 1;
    for (int i = 0; i < 8; i++) {
        int fd = vfs_open("hello.txt", O_RDONLY);
        if (fd < 0 || close(fd) < 0) {
            vfs_reopen_ok = 0;
            break;
        }
    }
    if (vfs_initrd_ok && backend_open_denied && vfs_proxy_isolated &&
        vfs_bkfs_write == 7 && vfs_bkfs_ok && vfs_exec_ok &&
        vfs_transfer_ok &&
        vfs_chunking_ok && vfs_reopen_ok) {
        puts("[vfs] proxy I/O, transfer/attenuation, chunking, EOF, close/reopen, fork/exec and backend isolation passed");
    } else {
        printf("[vfs debug] initrd=%d backend=%d proxy=%d bkfs_write=%d bkfs=%d exec=%d transfer=%d chunk=%d reopen=%d wr=%d/%d rd=%d/%d eof=%d\n",
               vfs_initrd_ok, backend_open_denied, vfs_proxy_isolated,
               vfs_bkfs_write, vfs_bkfs_ok, vfs_exec_ok,
               vfs_transfer_ok, vfs_chunking_ok, vfs_reopen_ok,
               (int)vfs_large_first_write, (int)vfs_large_second_write,
               (int)vfs_large_first_read, (int)vfs_large_second_read,
               (int)vfs_large_eof);
        puts("[vfs] user-space open broker failed");
        failures++;
    }

    int readonly_fd = open("hello.txt", O_RDONLY);
    if (readonly_fd >= 0) {
        char byte;
        vfs_io_request_t unauthorized_write = {
            .magic = VFS_IO_MAGIC,
            .operation = VFS_OP_WRITE,
            .length = 1,
        };
        unauthorized_write.data[0] = 'x';
        int restricted_dup = -1;
        int restrict_ok = write(readonly_fd, "x", 1) == -1 &&
                          read(readonly_fd, &byte, 1) == 1 &&
                          vfs_fd_control(readonly_fd, 0) ==
                              (FD_RIGHT_READ | FD_RIGHT_DELEGATE) &&
                          fd_restrict(readonly_fd, FD_RIGHT_READ) == 0 &&
                          fd_restrict(readonly_fd,
                                      FD_RIGHT_READ | FD_RIGHT_WRITE) == -1 &&
                          ipc_send(readonly_fd, &unauthorized_write,
                                   VFS_IO_HEADER_SIZE + 1) == -1;
        if (restrict_ok) restricted_dup = dup2(readonly_fd, 15);
        if (restrict_ok && restricted_dup == 15 &&
            read(restricted_dup, &byte, 1) == 1 &&
            write(restricted_dup, "x", 1) == -1 &&
            fd_restrict(restricted_dup, FD_RIGHT_READ | FD_RIGHT_WRITE) ==
                -1) {
            puts("[auth] VFS proxy rights deny direct IPC writes and survive dup2");
        } else {
            puts("[auth] file descriptor attenuation or dup2 failed");
            failures++;
        }
        if (restricted_dup >= 0) close(restricted_dup);
        close(readonly_fd);
    } else {
        puts("[auth] initrd read-only open failed");
        failures++;
    }

    if (open("test.elf", O_WRONLY) == -1) {
        puts("[auth] writable initrd open rejected");
    } else {
        puts("[auth] writable initrd open accepted");
        failures++;
    }

    char before_trunc = 0;
    char after_trunc = 0;
    int before_fd = open("test.elf", O_RDONLY);
    int before_ok = before_fd >= 0 && read(before_fd, &before_trunc, 1) == 1;
    if (before_fd >= 0) close(before_fd);

    int trunc_fd = open("test.elf", O_RDONLY | O_TRUNC);
    if (trunc_fd >= 0) close(trunc_fd);
    int after_fd = open("test.elf", O_RDONLY);
    int after_ok = after_fd >= 0 && read(after_fd, &after_trunc, 1) == 1;
    if (after_fd >= 0) close(after_fd);
    if (before_ok && trunc_fd == -1 && after_ok &&
        before_trunc == after_trunc) {
        puts("[auth] O_RDONLY|O_TRUNC rejected without truncation");
    } else {
        puts("[auth] O_RDONLY|O_TRUNC rejection or file integrity failed");
        failures++;
    }

    if (open("hello.txt", (int)0xFFFFFFFFu) == -1) {
        puts("[auth] all-bits-set open flags rejected");
    } else {
        puts("[auth] all-bits-set open flags accepted");
        failures++;
    }

    int owned_fd = open("auth-user.tmp", O_CREAT | O_RDWR);
    if (owned_fd >= 0) {
        int wrote = write(owned_fd, "u", 1) == 1;
        close(owned_fd);
        int chmod_owner = chmod("auth-user.tmp", 0600);
        int chmod_group = chmod("auth-user.tmp", 0200);
        int read_denied = open("auth-user.tmp", O_RDONLY) == -1;
        int write_allowed = open("auth-user.tmp", O_WRONLY);
        if (write_allowed >= 0) close(write_allowed);
        int chmod_restore = chmod("auth-user.tmp", 0640);
        owned_fd = open("auth-user.tmp", O_RDWR);
        int rights_restricted = owned_fd >= 0 &&
            fd_restrict(owned_fd, FD_RIGHT_READ) == 0 &&
            fd_restrict(owned_fd, FD_RIGHT_READ | FD_RIGHT_WRITE) == -1 &&
            vfs_fd_control(owned_fd, FD_RIGHT_READ | FD_RIGHT_WRITE) == -1 &&
            write(owned_fd, "x", 1) == -1;
        int rights_dup = rights_restricted ? dup2(owned_fd, 15) : -1;
        int rights_pid = rights_dup >= 0 ? fork() : -1;
        int inherited_rights_ok = 0;
        if (rights_pid == 0) {
            char child_byte = 0;
            exit(fd_restrict(rights_dup, FD_RIGHT_ALL) == -1 &&
                 vfs_fd_control(rights_dup,
                                FD_RIGHT_READ | FD_RIGHT_WRITE) == -1 &&
                 write(rights_dup, "x", 1) == -1 &&
                 read(rights_dup, &child_byte, 1) == 1 &&
                 child_byte == 'u' ? 0 : 1);
        } else if (rights_pid > 0) {
            int child_status = IPC_EAGAIN;
            while (child_status == IPC_EAGAIN) {
                child_status = wait(rights_pid);
                if (child_status == IPC_EAGAIN) yield();
            }
            inherited_rights_ok = child_status == 0;
        }
        char owned_byte = 0;
        if (wrote && chmod_owner == 0 && chmod_group == 0 &&
            read_denied && write_allowed >= 0 && chmod_restore == 0 &&
            chmod("auth-user.tmp", 010000) == -1 &&
            chown("auth-user.tmp", 2000, -1) == -1 &&
            chown("auth-user.tmp", 65536, -1) == -1 &&
            chown("auth-user.tmp", -1, 1000) == 0 &&
            owned_fd >= 0 && rights_restricted && rights_dup == 15 &&
            rights_pid > 0 && inherited_rights_ok &&
            read(owned_fd, &owned_byte, 1) == 0) {
            puts("[auth] VFS rights attenuation survives dup2 and fork");
        } else {
            puts("[auth] BKFS permissions or fd-right attenuation failed");
            failures++;
        }
        if (rights_dup >= 0) close(rights_dup);
        if (owned_fd >= 0) close(owned_fd);
        if (exec("auth-user.tmp", 0) == -1) {
            puts("[auth] non-executable BKFS file rejected by exec");
        } else {
            puts("[auth] non-executable BKFS file was executed");
            failures++;
        }
    } else {
        puts("[auth] unprivileged BKFS file creation failed");
        failures++;
    }

    unsigned int extra_group = 1000;
    unsigned int groups_out[8] = {0};
    unsigned int *bad_groups = (unsigned int *)(uintptr_t)0x20000000ULL;
    if (getgroups(0, 0) == 0 &&
        getgroups(1, groups_out) == 0 &&
        getgroups(-1, groups_out) == -1 &&
        getgroups(1, bad_groups) == 0 &&
        setgroups(1, &extra_group) == -1 &&
        setgroups(1, bad_groups) == -1 &&
        setgroups(-1, &extra_group) == -1 &&
        setgroups(9, &extra_group) == -1 &&
        getgroups(0, 0) == 0) {
        puts("[cred] group query, pointer/range checks and privilege guard enforced");
    } else {
        puts("[cred] supplementary group validation or privilege guard failed");
        failures++;
    }

    long kernel_read = write(
        1, (const void *)(uintptr_t)0xFFFF000000000000ULL, 1);
    if (kernel_read == -1) {
        puts("[uaccess] kernel address rejected");
    } else {
        puts("[uaccess] kernel address was not rejected");
        failures++;
    }

    int fds[2];
    int pipe_failures = 0;
    for (int i = 0; i < 16; i++) {
        if (pipe((int *)(uintptr_t)0x20000000ULL) == -1) pipe_failures++;
    }
    if (pipe_failures == 16) {
        puts("[uaccess] failed pipe outputs roll back resources");
    } else {
        puts("[uaccess] failed pipe outputs were not rejected");
        failures++;
    }

    if (pipe(fds) == 0) {
        write(fds[1], "x", 1);
        long unmapped_read = read(fds[0], (void *)(uintptr_t)0x20000000ULL, 1);
        if (unmapped_read == -1) {
            puts("[uaccess] unmapped user address rejected");
        } else {
            puts("[uaccess] unmapped user address was not rejected");
            failures++;
        }
        close(fds[0]);
        close(fds[1]);
    } else {
        puts("[uaccess] pipe setup failed");
    }

    int ipc_bad_fds = 0;
    int ipc_fds[2] = {-1, -1};
    int transfer_fds[2] = {-1, -1};
    int invalid_rights_fds[2] = {-1, -1};
    int invalid_rights_rejected =
        ipc_pair_rights(invalid_rights_fds, 0, IPC_RIGHT_ALL) == -1 &&
        ipc_pair_rights(invalid_rights_fds, IPC_RIGHT_ALL | 0x10,
                        IPC_RIGHT_ALL) == -1;
    for (int i = 0; i < 16; i++) {
        if (ipc_pair((int *)(uintptr_t)0x20000000ULL) == -1)
            ipc_bad_fds++;
    }
    int pair_result = ipc_pair(ipc_fds);
    int transfer_pair_result = ipc_pair_rights(
        transfer_fds, IPC_RIGHT_ALL,
        IPC_RIGHT_SEND | IPC_RIGHT_DELEGATE);
    int ipc_ok = ipc_bad_fds == 16 && invalid_rights_rejected &&
                 pair_result == 0 &&
                 transfer_pair_result == 0;
    if (ipc_ok && fd_restrict(ipc_fds[0], 0) != -1) {
        ipc_ok = 0;
        puts("[ipc] file-rights restriction accepted a non-file descriptor");
    }
    if (!invalid_rights_rejected)
        puts("[ipc] invalid endpoint-rights policy was accepted");
    if (ipc_bad_fds != 16) puts("[ipc] invalid-output rollback failed");
    if (pair_result != 0) puts("[ipc] endpoint pair creation failed");
    if (transfer_pair_result != 0)
        puts("[ipc] transfer endpoint pair creation failed");
    if (ipc_ok) {
        char denied_message[8];
        ipc_ok = ipc_recv(transfer_fds[1], denied_message,
                          sizeof(denied_message)) == -1 &&
                 ipc_map(transfer_fds[1],
                         (void *)(uintptr_t)(IPC_SHARED_TEST_VA + 0x1000)) ==
                     -1;
        if (!ipc_ok)
            puts("[ipc] endpoint creation policy did not restrict rights");
    }
    if (ipc_ok) {
        ipc_ok = ipc_map(ipc_fds[0],
                         (void *)(uintptr_t)IPC_SHARED_TEST_VA) == 0 &&
                 ipc_map(ipc_fds[0],
                         (void *)(uintptr_t)IPC_SHARED_TEST_VA) == -1;
        if (!ipc_ok) puts("[ipc] shared page mapping or duplicate rejection failed");
    }
    if (ipc_ok) {
        int ipc_pid = fork();
        if (ipc_pid == 0) {
            close(ipc_fds[0]);
            close(transfer_fds[0]);
            close(transfer_fds[1]);
            volatile uint8_t *shared =
                (volatile uint8_t *)(uintptr_t)IPC_SHARED_TEST_VA;
            volatile uint8_t *alias =
                (volatile uint8_t *)(uintptr_t)IPC_SHARED_ALIAS_VA;
            if (ipc_map(ipc_fds[1],
                        (void *)(uintptr_t)IPC_SHARED_ALIAS_VA) != 0) {
                puts("[ipc child] shared alias mapping failed");
                exit(31);
            }
            while (shared[1] != 1) yield();
            if (alias[0] != 0x53) {
                puts("[ipc child] inherited shared data mismatch");
                exit(32);
            }
            alias[0] = 0x43;
            shared[1] = 2;

            int received_endpoint = -1;
            unsigned int received_rights = 0;
            char transfer_message[16];
            long invalid_fd_output = IPC_EAGAIN;
            char forbidden_message[IPC_MESSAGE_MAX];
            for (int i = 0; i < 10000 &&
                 invalid_fd_output == IPC_EAGAIN; i++) {
                invalid_fd_output = ipc_recv_endpoint(
                    ipc_fds[1], transfer_message, sizeof(transfer_message),
                    (int *)(uintptr_t)0x20000000ULL, &received_rights);
                if (invalid_fd_output == IPC_EAGAIN) yield();
            }
            long invalid_rights_output = ipc_recv_endpoint(
                ipc_fds[1], transfer_message, sizeof(transfer_message),
                &received_endpoint,
                (unsigned int *)(uintptr_t)0x20000000ULL);
            long plain_received = IPC_EAGAIN;
            for (int i = 0; i < 10000 &&
                 plain_received == IPC_EAGAIN; i++) {
                plain_received = ipc_recv(ipc_fds[1], transfer_message,
                                          sizeof(transfer_message));
                if (plain_received == IPC_EAGAIN) yield();
            }
            long transfer_received = IPC_EAGAIN;
            for (int i = 0; i < 10000 &&
                 transfer_received == IPC_EAGAIN; i++) {
                transfer_received = ipc_recv_endpoint(
                    ipc_fds[1], transfer_message, sizeof(transfer_message),
                    &received_endpoint, &received_rights);
                if (transfer_received == IPC_EAGAIN) yield();
            }
            if (invalid_fd_output != -1 || invalid_rights_output != -1 ||
                plain_received != -1 ||
                transfer_received != 6 ||
                memcmp(transfer_message, "grant", 6) != 0 ||
                received_endpoint < 0 ||
                received_rights != IPC_RIGHT_SEND ||
                ipc_recv(received_endpoint, forbidden_message,
                         sizeof(forbidden_message)) != -1 ||
                ipc_map(received_endpoint, (void *)(uintptr_t)
                        (IPC_SHARED_TEST_VA + 0x1000)) != -1 ||
                ipc_send_endpoint(ipc_fds[1], "x", 2, received_endpoint,
                                  IPC_RIGHT_SEND) != -1 ||
                ipc_send(received_endpoint, "granted", 8) != 8) {
                puts("[ipc child] endpoint delegation failed");
                exit(33);
            }
            close(received_endpoint);

            char request[IPC_MESSAGE_MAX];
            long received = IPC_EAGAIN;
            for (int i = 0; i < 10000 && received == IPC_EAGAIN; i++) {
                received = ipc_recv(ipc_fds[1], request, sizeof(request));
                if (received == IPC_EAGAIN) yield();
            }
            long reply = ipc_send(ipc_fds[1], "world", 6);
            if (received != 6 || memcmp(request, "hello", 6) != 0 ||
                reply != 6) {
                printf("[ipc child] received=%d reply=%d\n",
                       (int)received, (int)reply);
                puts("[ipc child] request validation or reply send failed");
                exit(30);
            }
            exit(0);
        } else if (ipc_pid > 0) {
            close(ipc_fds[1]);
            volatile uint8_t *shared =
                (volatile uint8_t *)(uintptr_t)IPC_SHARED_TEST_VA;
            shared[0] = 0x53;
            shared[1] = 1;
            while (shared[1] != 2) yield();
            ipc_ok = shared[0] == 0x43;
            if (!ipc_ok) puts("[ipc] shared alias writes were not visible");

            long escalation_attempt = ipc_send_endpoint(
                ipc_fds[0], "grant", 6, transfer_fds[1], IPC_RIGHT_ALL);
            long transfer_sent = ipc_send_endpoint(
                ipc_fds[0], "grant", 6, transfer_fds[1], IPC_RIGHT_SEND);
            close(transfer_fds[1]);
            char transfer_response[16];
            long transfer_reply = IPC_EAGAIN;
            for (int i = 0; i < 10000 &&
                 transfer_reply == IPC_EAGAIN; i++) {
                transfer_reply = ipc_recv(transfer_fds[0], transfer_response,
                                          sizeof(transfer_response));
                if (transfer_reply == IPC_EAGAIN) yield();
            }
            ipc_ok = ipc_ok && escalation_attempt == -1 &&
                     transfer_sent == 6 &&
                     transfer_reply == 8 &&
                     memcmp(transfer_response, "granted", 8) == 0;
            if (!ipc_ok) puts("[ipc] delegated endpoint was not usable");
            close(transfer_fds[0]);

            long sent = ipc_send(ipc_fds[0], "hello", 6);
            ipc_ok = ipc_ok && sent == 6;
            if (!ipc_ok) puts("[ipc] request send failed");

            char response[IPC_MESSAGE_MAX];
            long received = IPC_EAGAIN;
            for (int i = 0; i < 10000 && received == IPC_EAGAIN; i++) {
                received = ipc_recv(ipc_fds[0],
                                    (void *)(uintptr_t)0x20000000ULL,
                                    sizeof(response));
                if (received == -1) break;
                if (received == IPC_EAGAIN) yield();
            }
            if (received != -1) puts("[ipc] invalid receive did not fail as expected");
            ipc_ok = ipc_ok && received == -1;
            received = IPC_EAGAIN;
            for (int i = 0; i < 10000 && received == IPC_EAGAIN; i++) {
                received = ipc_recv(ipc_fds[0], response, sizeof(response));
                if (received == IPC_EAGAIN) yield();
            }
            int child_status = IPC_EAGAIN;
            for (int i = 0; i < 10000 && child_status == IPC_EAGAIN; i++) {
                child_status = wait(ipc_pid);
                if (child_status == IPC_EAGAIN) yield();
            }
            if (received != 6 || memcmp(response, "world", 6) != 0)
                puts("[ipc] response receive failed");
            if (child_status != 0) puts("[ipc] child exited with an error");
            ipc_ok = ipc_ok && received == 6 &&
                     memcmp(response, "world", 6) == 0 &&
                     child_status == 0;
            close(ipc_fds[0]);
        } else {
            ipc_ok = 0;
            close(ipc_fds[0]);
            close(ipc_fds[1]);
            close(transfer_fds[0]);
            close(transfer_fds[1]);
        }
    }
    if (ipc_ok) {
        puts("[ipc] shared-page alias, IPC, and endpoint delegation passed");
    } else {
        puts("[ipc] endpoint exchange or rollback failed");
        failures++;
    }

    // Prime the parent's writable TLB entry before fork.
    static volatile char shared_buf[4096];

    shared_buf[0]   = 'P';  // parent's mark
    shared_buf[4095] = '!';

    // The gate pipe is created before fork so the child blocks on it until the
    // parent has written 'R' (triggering COW). This replaces the old
    // 50M-iteration busy-loop, which had no guaranteed timing under QEMU/TCG
    // and routinely blew the 90s CI smoke deadline.
    int cow_gate[2];
    int cow_gate_ok = pipe(cow_gate) == 0;
    int pid = cow_gate_ok ? fork() : -1;

    if (pid == 0) {
        close(cow_gate[1]);
        char go = 0;
        long gate_read;
        while ((gate_read = read(cow_gate[0], &go, 1)) == -2) yield();
        if (gate_read != 1) exit(1);
        close(cow_gate[0]);

        char child_view = shared_buf[0];
        printf("[child] parent write isolated: %s\n",
               child_view == 'P' ? "yes" : "no");
        shared_buf[0]   = 'C';
        shared_buf[4095] = '?';
        exit(child_view == 'P' ? 0 : 1);
    } else if (pid > 0) {
        close(cow_gate[0]);
        // This write must COW before the child reads the original byte.
        shared_buf[0] = 'R';

        char go = 1;
        int gate_ok = write(cow_gate[1], &go, 1) == 1;
        close(cow_gate[1]);

        int child_status;
        while ((child_status = wait(pid)) == -2) yield();

        if (gate_ok && child_status == 0 && shared_buf[0] == 'R' &&
            shared_buf[4095] == '!') {
            puts("[parent] COW isolation OK");
        } else {
            puts("[parent] COW isolation FAILED");
            failures++;
        }
    } else {
        if (cow_gate_ok) {
            close(cow_gate[0]);
            close(cow_gate[1]);
        }
        // A fork or gate-pipe failure must count as a failure, not a pass.
        puts(cow_gate_ok ? "fork failed" : "COW gate pipe setup failed");
        failures++;
    }

    int exec_pid = fork();
    if (exec_pid == 0) {
        char exec_count[12];
        itoa(EXEC_CYCLE_COUNT, exec_count);
        char *exec_argv[] = {"test.elf", "--exec-cycle", exec_count, 0};
        if (exec("test.elf", exec_argv) == -1) exit(1);
        exit(2);
    } else if (exec_pid > 0) {
        int exec_status;
        while ((exec_status = wait(exec_pid)) == -2) yield();
        if (exec_status == 0) {
            puts("[exec] repeated exec reclaims address spaces and ASIDs");
        } else {
            puts("[exec] repeated exec failed");
            failures++;
        }
    } else {
        puts("[exec] test fork failed");
        failures++;
    }

    int reap_fds[2];
    if (pipe(reap_fds) == 0) {
        int reap_failures = 0;
        for (int i = 0; i < REAP_CYCLE_COUNT; i++) {
            int reap_pid = fork();
            if (reap_pid == 0) exit(0);
            if (reap_pid < 0) {
                reap_failures++;
                break;
            }

            int reap_status;
            while ((reap_status = wait(reap_pid)) == -2) yield();
            if (reap_status != 0) {
                reap_failures++;
                break;
            }
        }

        char probe = 'R';
        char received = 0;
        if (reap_failures == 0 &&
            (write(reap_fds[1], &probe, 1) != 1 ||
             read(reap_fds[0], &received, 1) != 1 || received != probe)) {
            reap_failures++;
        }
        close(reap_fds[0]);
        close(reap_fds[1]);
        if (reap_failures == 0) {
            puts("[teardown] repeated fork/wait cycles reclaimed task resources");
        } else {
            puts("[teardown] repeated fork/wait cleanup failed");
            failures++;
        }
    } else {
        puts("[teardown] pipe setup failed");
        failures++;
    }

    int fault_pid = fork();
    if (fault_pid == 0) {
        *(volatile uint64_t *)(uintptr_t)0x20000000ULL = 1;
        exit(0);
    } else if (fault_pid > 0) {
        int fault_status;
        while ((fault_status = wait(fault_pid)) == -2) yield();
        if (fault_status != 0 && fault_status != -1) {
            puts("[teardown] faulted child reaped");
        } else {
            puts("[teardown] faulted child was not reaped");
            failures++;
        }
    } else {
        puts("[teardown] fault test fork failed");
        failures++;
    }

    if (failures == 0) puts("BRAINIX_GUEST_SECURITY_OK");
    else puts("BRAINIX_GUEST_SECURITY_FAIL");
    return failures == 0 ? 0 : 1;
}
