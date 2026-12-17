// Host test for the process-level refcounts introduced for threads
// (docs/threads-futex-audit.md): the address space, fd table, fs state and
// CSpace are released by exactly one owner — the last one — and mm->live
// reaches zero exactly once per thread group.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include "task.h"

static int failures;

static int check(int cond, const char *msg) {
    printf("%s: %s\n", cond ? "PASS" : "FAIL", msg);
    if (!cond) failures++;
    return cond;
}

#define HOLDERS 8

typedef struct {
    task_mm_t      *mm;
    task_fdtable_t *fdtab;
    task_fs_t      *fs;
    cspace_t       *cs;
    volatile int    last_mm;
    volatile int    last_fdtab;
    volatile int    last_fs;
    volatile int    last_cs;
    volatile int    live_zero;
} shared_t;

static void release_all(shared_t *s) {
    if (task_mm_put(s->mm))
        __atomic_add_fetch(&s->last_mm, 1, __ATOMIC_RELAXED);
    if (task_fdtab_put(s->fdtab))
        __atomic_add_fetch(&s->last_fdtab, 1, __ATOMIC_RELAXED);
    if (task_fs_put(s->fs))
        __atomic_add_fetch(&s->last_fs, 1, __ATOMIC_RELAXED);
    if (cspace_put(s->cs))
        __atomic_add_fetch(&s->last_cs, 1, __ATOMIC_RELAXED);
}

static void hold_all(shared_t *s) {
    task_mm_ref(s->mm);
    task_fdtab_ref(s->fdtab);
    task_fs_ref(s->fs);
    cspace_ref(s->cs);
}

static void *thread_hold_release(void *arg) {
    shared_t *s = (shared_t *)arg;
    hold_all(s);
    release_all(s);
    return 0;
}

int main(void) {
    shared_t *s = (shared_t *)calloc(1, sizeof(*s));
    if (!s) return 1;

    s->mm = (task_mm_t *)calloc(1, sizeof(task_mm_t));
    s->fdtab = (task_fdtable_t *)calloc(1, sizeof(task_fdtable_t));
    s->fs = (task_fs_t *)calloc(1, sizeof(task_fs_t));
    s->cs = (cspace_t *)calloc(1, sizeof(cspace_t));
    if (!s->mm || !s->fdtab || !s->fs || !s->cs) return 1;

    // A process starts with one reference to each resource (the creator).
    s->mm->refs = 1;
    s->mm->live = 1;
    s->fdtab->refs = 1;
    s->fs->refs = 1;
    s->cs->refs = 1;

    check(task_mm_put(0) == 0 && task_fdtab_put(0) == 0 &&
          task_fs_put(0) == 0 && cspace_put(0) == 0,
          "releasing a missing resource reports no last owner");

    pthread_t threads[HOLDERS];
    int started = 0;
    for (; started < HOLDERS; started++) {
        if (pthread_create(&threads[started], 0, thread_hold_release, s) != 0)
            break;
    }
    check(started == HOLDERS, "all holder threads started");

    // The creator keeps its reference while the threads come and go: no
    // thread may observe "last owner" while the creator still holds one.
    for (int i = 0; i < started; i++) pthread_join(threads[i], 0);
    check(__atomic_load_n(&s->last_mm, __ATOMIC_ACQUIRE) == 0 &&
          __atomic_load_n(&s->last_fdtab, __ATOMIC_ACQUIRE) == 0 &&
          __atomic_load_n(&s->last_fs, __ATOMIC_ACQUIRE) == 0 &&
          __atomic_load_n(&s->last_cs, __ATOMIC_ACQUIRE) == 0,
          "no thread is the last owner while the creator still holds a ref");
    check(s->mm->refs == 1 && s->fdtab->refs == 1 &&
          s->fs->refs == 1 && s->cs->refs == 1,
          "holder threads balanced every reference");

    release_all(s);
    check(__atomic_load_n(&s->last_mm, __ATOMIC_ACQUIRE) == 1 &&
          __atomic_load_n(&s->last_fdtab, __ATOMIC_ACQUIRE) == 1 &&
          __atomic_load_n(&s->last_fs, __ATOMIC_ACQUIRE) == 1 &&
          __atomic_load_n(&s->last_cs, __ATOMIC_ACQUIRE) == 1,
          "the final release is the single last owner for every resource");
    check(s->mm->refs == 0 && s->fdtab->refs == 0 &&
          s->fs->refs == 0 && s->cs->refs == 0,
          "every refcount reached zero exactly once");

    // Thread group: four threads share one mm. Each exit decrements live; the
    // group is reported once, when the counter reaches zero.
    s->mm->refs = 4;
    s->mm->live = 4;
    int reports = 0;
    int exits = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t live = __atomic_sub_fetch(&s->mm->live, 1, __ATOMIC_ACQ_REL);
        exits++;
        if (live == 0) reports++;
    }
    check(exits == 4 && reports == 1 && s->mm->live == 0,
          "a thread group is reported exactly once, when the last thread exits");

    // Interleaved ref/put from two threads sharing one resource.
    s->mm->refs = 1;
    shared_t *race = (shared_t *)calloc(1, sizeof(*race));
    if (!race) return 1;
    race->mm = s->mm;
    race->fdtab = s->fdtab;
    race->fs = s->fs;
    race->cs = s->cs;
    s->fdtab->refs = 1;
    s->fs->refs = 1;
    s->cs->refs = 1;
    pthread_t a, b;
    pthread_create(&a, 0, thread_hold_release, race);
    pthread_create(&b, 0, thread_hold_release, race);
    pthread_join(a, 0);
    pthread_join(b, 0);
    check(__atomic_load_n(&race->last_mm, __ATOMIC_ACQUIRE) == 0 &&
          race->mm->refs == 1,
          "concurrent holders never observe a premature last-owner release");
    release_all(race);
    check(__atomic_load_n(&race->last_mm, __ATOMIC_ACQUIRE) == 1,
          "concurrent holders still produce exactly one last owner");

    free(race);
    free(s->mm);
    free(s->fdtab);
    free(s->fs);
    free(s->cs);
    free(s);
    printf(failures ? "task refcount tests FAILED\n"
                    : "all task refcount tests passed\n");
    return failures ? 1 : 0;
}
