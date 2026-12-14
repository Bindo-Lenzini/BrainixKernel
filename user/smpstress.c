// user/smpstress.c
//
// SMP multi-core stress harness. Spawns a set of worker tasks; each worker
// loops getcpu()+yield() a bounded number of times and returns, as its exit
// code, the bitmask of distinct CPUs it was scheduled on. The parent reaps all
// workers, unions the masks, and asserts that the union spans at least two
// distinct CPUs -- i.e. that at least one AP actually executed a task, proving
// AP task scheduling is live (not parked). Prints BRAINIX_SMP_STRESS_OK on
// success and BRAINIX_SMP_STRESS_FAIL otherwise; the smoke harness waits for
// the OK marker under `-smp 4`.
//
// Not part of the security-critical boot path; run by the smoke script.

#include "libc.h"
#include "user.h"

#define NWORKERS 16
#define ITERS    2000

int main(void) {
    int children[NWORKERS];
    int n = 0;

    // Spawn workers. Each child loops getcpu()/yield() and returns its observed
    // CPU set as the exit code. A fork failure just means fewer workers; the
    // assertion is on the union across however many started.
    for (int i = 0; i < NWORKERS; i++) {
        int pid = fork();
        if (pid == 0) {
            int seen = 0;
            for (int k = 0; k < ITERS; k++) {
                int c = getcpu();
                if (c >= 0 && c < 32) seen |= (1 << c);
                yield();
            }
            exit(seen);
        } else if (pid > 0) {
            children[n++] = pid;
        }
    }

    if (n == 0) {
        puts("BRAINIX_SMP_STRESS_FAIL: fork failed");
        return 1;
    }

    // Reap every worker and union the CPU masks it observed.
    int union_cpus = 0;
    for (int i = 0; i < n; i++) {
        int status;
        do {
            status = wait(children[i]);
        } while (status == IPC_EAGAIN);
        if (status >= 0) union_cpus |= status;
    }

    int distinct = 0;
    for (int c = 0; c < 32; c++)
        if (union_cpus & (1 << c)) distinct++;

    printf("[smpstress] workers=%d distinct_cpus=%d mask=0x%x\n",
           n, distinct, union_cpus);

    // At least two distinct CPUs ran a worker => an AP executed a task.
    if (distinct >= 2) {
        puts("BRAINIX_SMP_STRESS_OK");
        return 0;
    }
    puts("BRAINIX_SMP_STRESS_FAIL: no task ran on a secondary CPU");
    return 1;
}
