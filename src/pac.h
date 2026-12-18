// BrainixKernel — pac.h
//
// Pointer authentication (ARMv8.3 FEAT_PAuth) and memory tagging detection
// (FEAT_MTE, ARMv8.5).
//
// The kernel is compiled with `-mbranch-protection=pac-ret`: every function
// signs its return address with APIA on entry and authenticates it before
// returning. A single per-boot APIA key is installed at the top of boot and
// shared by every CPU, so a task that migrates between CPUs still
// authenticates the return addresses on its kernel stack.
//
// Userland is compiled with the same flag and signs with a per-task APIA key.
// The exception entry path swaps the kernel key in before running any C code
// and the exit path swaps the task's key back before `eret` to EL0, so the two
// privilege levels never share a key.
//
// MTE is detected and reported (and advertised through AT_HWCAP2) but tag
// checking is not enabled: turning it on requires TBI-aware user mappings and
// tagged stacks throughout the ABI, which is a separate, larger change.
#ifndef BRAINIX_PAC_H
#define BRAINIX_PAC_H

#include <stdint.h>

// Installed by src/pauth.S at the top of boot and copied into every AP.
extern uint64_t g_pac_kernel_key[2] __attribute__((aligned(16)));
extern int      g_pac_enabled;

// FEAT_PAuth is implemented on this CPU (APA/API fields of ID_AA64ISAR1_EL1).
int pac_supported(void);
// Instruction address authentication is enabled (SCTLR_EL1.EnIA).
int pac_enabled(void);
// ID_AA64PFR1_EL1.MTE: 0 = not implemented, 1 = MTE, 2 = MTE2.
uint32_t mte_supported(void);
// AT_HWCAP bits to report to userland (HWCAP_PACA | HWCAP_PACG).
uint32_t pac_hwcap(void);
// AT_HWCAP2 bits to report to userland (HWCAP2_MTE when MTE is present).
uint32_t mte_hwcap2(void);

// Assembly entry points (src/pauth.S). They never return through an
// authenticated `ret`, because they flip SCTLR_EL1.EnIA themselves.
void pac_init_boot(void);
void pac_init_secondary(void);

#endif
