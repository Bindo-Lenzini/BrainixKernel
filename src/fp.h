// BrainixKernel — fp.h
//
// Full SIMD/FP context save/restore (AArch64). Buffer layout: 66 words
// (528 bytes):
//   [ 0 .. 63] : V0..V31, each 128-bit, little-endian (low word first)
//   [64]       : FPCR
//   [65]       : FPSR
//
// Kernel-only. Userland is compiled -mgeneral-regs-only and never touches the
// FP registers, so these run only at context switch to preserve kernel SIMD
// state (fb.c pixel ops, always in task context — never in IRQ handlers).
#ifndef BRAINIX_FP_H
#define BRAINIX_FP_H

#include <stdint.h>

#define FP_STATE_WORDS 66

void fp_save_state(uint64_t *buf);
void fp_restore_state(uint64_t *buf);

#endif
