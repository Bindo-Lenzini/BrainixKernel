// user/drvcrash.c
//
// Per-driver crash/reincarnation gate. Run by the smoke harness as the FINAL
// boot-time step (after the guest security test and SMP stress, which must
// complete first because the guest test uses blkd and smpstress exercises the
// scheduler). It arms every EL0 driver — netd, blkd, inputd, gpud — to
// self-fault at once through SYS_DRV_CRASH_ARM, then polls SYS_DRV_CRASH_POLL
// until each has been reincarnated by the Reincarnation Supervisor with an
// advanced instance generation and a freshly registered ring (which it can only
// reach by re-fetching its control block, re-mapping the BAR and re-allocating
// a ring with the same bounded MMIO/SBUF authority).
//
// Arming from user space after boot is fully deterministic: unlike a boot-time
// kernel task it can never race bkfs_init (blkd) or the boot-time network pings
// (netd), because it runs only once boot is complete and the guest checks are
// done. Prints BRAINIX_DRV_CRASH_OK on success and BRAINIX_DRV_CRASH_FAIL
// otherwise (the smoke harness maps FAIL to a hard exit code).
//
// Not part of the security-critical boot path; run by the smoke script.

#include "libc.h"
#include "user.h"

#define NDRV 4
#define DRVCRASH_DONE_MASK ((1u << NDRV) - 1u)

int main(void) {
    if (drv_crash_arm() != 0) {
        puts("BRAINIX_DRV_CRASH_FAIL: arm failed (a driver is not registered "
             "or not ready)");
        return 1;
    }
    puts("[drvcrash] armed netd/blkd/inputd/gpud to self-fault; waiting for "
         "reincarnation...");

    // Bounded poll: each driver faults, the supervisor restarts it, and it
    // re-registers a fresh ring. yield() between polls lets the idle task run
    // service_poll (which performs the restart).
    uint32_t done = 0;
    posix_timespec_t tick = {0, 10000000LL};   // 10 ms; the timer tick is 60 Hz
    for (int i = 0; i < 400 && done != DRVCRASH_DONE_MASK; i++) {
        done = (uint32_t)drv_crash_poll();
        if (done == DRVCRASH_DONE_MASK) break;
        (void)nanosleep(&tick, 0);
    }

    if (done == DRVCRASH_DONE_MASK) {
        puts("[drvcrash] all four drivers fault-isolated and reincarnated with "
             "bounded authority");
        puts("BRAINIX_DRV_CRASH_OK");
        return 0;
    }

    printf("[drvcrash] reincarnation incomplete: done=0x%x (want 0x%x)\n",
           done, DRVCRASH_DONE_MASK);
    puts("BRAINIX_DRV_CRASH_FAIL: a driver did not reincarnate");
    return 1;
}
