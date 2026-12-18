// user/smmufault.c
//
// Hardware SMMU stage-2 fault gate. Run by the smoke harness after the driver
// reincarnation test. It queues a KMS present whose backing PA is deliberately
// outside every stage-2 window the GPU device owns; gpud programs the device
// with it, the SMMU rejects the transfer, and the kernel's fault path kills and
// reincarnates gpud. The test passes only when the SMMU fault counter advanced
// AND gpud came back with a fresh ring, proving the device cannot DMA outside
// the capability-bounded window even if the driver asks it to.
//
// Prints BRAINIX_SMMU_FAULT_OK on success and BRAINIX_SMMU_FAULT_FAIL otherwise.

#include "libc.h"
#include "user.h"

int main(void) {
    // The ring is a single synchronous slot shared with the compositor, so a
    // present may be in flight when we first arm. Retry until the ring is idle.
    int armed = 0;
    for (int i = 0; i < 200000; i++) {
        long r = smmu_fault_arm();
        if (r == 0) { armed = 1; break; }
        if (r == -19) break;   // no SMMU / no gpud: not a hardware fault test
        yield();
    }
    if (!armed) {
        puts("BRAINIX_SMMU_FAULT_FAIL: could not queue an out-of-window DMA");
        return 1;
    }
    puts("[smmufault] queued an out-of-window GPU DMA; waiting for the SMMU "
         "fault and gpud reincarnation...");

    for (int i = 0; i < 2000000; i++) {
        yield();
        if (smmu_fault_poll() == 1) {
            puts("[smmufault] SMMU rejected the DMA and gpud was reincarnated "
                 "with bounded authority");
            puts("BRAINIX_SMMU_FAULT_OK");
            return 0;
        }
    }

    puts("BRAINIX_SMMU_FAULT_FAIL: no SMMU fault observed");
    return 1;
}
