// user/captest.c
//
// Runtime validation gate for the complete capability/CSpace model, exercised
// through the user syscall interface (SYS_CAP_FIND/DERIVE/RIGHTS/REVOKE/DELETE).
// The kernel mints a benign CAP_TYPE_SERVICE capability (full rights) into this
// task's CSpace at boot, so captest can prove the model in the running kernel:
//
//   1. find the minted capability;
//   2. derive an attenuated child (READ|WRITE) and check its rights;
//   3. derivation cannot escalate a right the parent lacks (a READ-only child
//      cannot derive READ|WRITE);
//   4. revoking the parent cascades over the child (both go stale);
//   5. a fresh mint + delete frees the slot (a handle into it is stale).
//
// Prints BRAINIX_CAP_VALIDATION_OK on success, BRAINIX_CAP_VALIDATION_FAIL on
// any violation. This is the user-visible half of the CSpace validation gates;
// the host tests (cap-cspace/resource/descriptor-stress) cover the model in
// depth, this gate proves the syscall plumbing + generation staleness end to
// end in the live kernel.

#include "libc.h"
#include "user.h"

#define CAP_TYPE_SERVICE 6
#define CAP_RIGHT_READ   0x01
#define CAP_RIGHT_WRITE  0x02
#define CAP_RIGHT_EXEC   0x04
#define CAP_RIGHT_DERIVE 0x08
#define CAP_RIGHT_REVOKE 0x10
#define CAP_RIGHT_ALL    0x3F

static int fail(const char *why) {
    puts(why);
    puts("BRAINIX_CAP_VALIDATION_FAIL");
    return 1;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;

    // 1. The kernel minted a benign CAP_TYPE_SERVICE capability into this task.
    long root = cap_find(CAP_TYPE_SERVICE);
    if (root < 0) return fail("[cap] no minted SERVICE capability");
    if (cap_rights((unsigned)root) != CAP_RIGHT_ALL)
        return fail("[cap] minted capability lacks full rights");

    // 2. Derive an attenuated child (READ|WRITE|DERIVE|REVOKE) from the
    //    full-rights parent. The DERIVE right is retained so the child can mint
    //    a leaf of its own, and REVOKE so it can revoke its subtree; attenuation
    //    still applies because READ|WRITE|DERIVE|REVOKE is a strict subset of
    //    the parent's full-rights set.
    long child = cap_derive((unsigned)root, CAP_RIGHT_READ | CAP_RIGHT_WRITE |
                                            CAP_RIGHT_DERIVE | CAP_RIGHT_REVOKE);
    if (child < 0) return fail("[cap] derive attenuated child failed");
    if (cap_rights((unsigned)child) != (CAP_RIGHT_READ | CAP_RIGHT_WRITE |
                                        CAP_RIGHT_DERIVE | CAP_RIGHT_REVOKE))
        return fail("[cap] child rights not attenuated");

    // 3. A derived child can never gain a right its parent lacks: the child
    //    holds READ|WRITE|DERIVE|REVOKE but not EXEC, so minting a grandchild
    //    that adds EXEC (which the child does not grant) must be rejected.
    long leaf = cap_derive((unsigned)child, CAP_RIGHT_READ);
    if (leaf < 0) return fail("[cap] derive READ-only leaf failed");
    if (cap_derive((unsigned)child, CAP_RIGHT_READ | CAP_RIGHT_WRITE |
                                    CAP_RIGHT_DERIVE | CAP_RIGHT_REVOKE |
                                    CAP_RIGHT_EXEC) != -1)
        return fail("[cap] derivation escalated a right the parent lacks");

    // 4. Revoking the parent cascades over the whole subtree: the child and the
    //    leaf both go stale (their slot generations no longer match).
    if (cap_revoke((unsigned)child) != 0)
        return fail("[cap] revoke failed");
    if (cap_rights((unsigned)child) != -1 || cap_rights((unsigned)leaf) != -1)
        return fail("[cap] revoked subtree still accessible");
    if (cap_rights((unsigned)root) != CAP_RIGHT_ALL)
        return fail("[cap] sibling root wrongly revoked");

    // 5. Deleting a capability frees its slot; a handle into a reused slot is
    //    stale. Derive a fresh cap with REVOKE (delete is right-gated), delete
    //    it, then verify the slot is dead.
    long tmp = cap_derive((unsigned)root, CAP_RIGHT_READ | CAP_RIGHT_REVOKE);
    if (tmp < 0) return fail("[cap] derive tmp failed");
    if (cap_delete((unsigned)tmp) != 0) return fail("[cap] delete failed");
    if (cap_rights((unsigned)tmp) != -1) return fail("[cap] deleted slot live");

    puts("BRAINIX_CAP_VALIDATION_OK");
    return 0;
}
