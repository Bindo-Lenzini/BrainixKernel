// BrainixKernel — pauth.S
//
// Boot-time pointer authentication setup. These routines are deliberately
// hand-written: enabling SCTLR_EL1.EnIA changes the meaning of the
// compiler-generated `autiasp` in every C function's epilogue, so the routine
// that flips the bit must not itself return through an authenticated frame.
// Every exit here uses `br x30` (a plain branch), never `ret`.

.section .text

// int pac_enable(uint64_t lo, uint64_t hi)
// Install an APIA key and set SCTLR_EL1.EnIA when FEAT_PAuth is implemented.
// Returns 1 when enabled, 0 when the CPU has no pointer authentication.
.global pac_enable
pac_enable:
    mrs x2, id_aa64isar1_el1
    ubfx x3, x2, #4, #4          // APA: address authentication
    ubfx x4, x2, #8, #4          // API: generic authentication
    // Linux treats either field as evidence of PAC support. Real CPUs with
    // FEAT_PAuth set APA; QEMU's TCG IMPDEF algorithm reports the feature
    // bitmask in API instead (APA stays 0), so accept both.
    orr  x3, x3, x4
    cbz  x3, 1f
    msr  s3_0_c2_c1_0, x0        // APIAKeyLo_EL1
    msr  s3_0_c2_c1_1, x1        // APIAKeyHi_EL1
    isb
    mrs  x3, sctlr_el1
    orr  x3, x3, #(1 << 31)      // EnIA
    msr  sctlr_el1, x3
    isb
    mov  x0, #1
    br   x30
1:
    mov  x0, #0
    br   x30

// void pac_init_boot(void)
// Called once from the boot CPU before the first C function runs with EnIA
// set. Derives a per-boot APIA key from the counter, its frequency and the
// stack pointer, enables authentication, and publishes the key so secondary
// CPUs can install the same one.
.global pac_init_boot
pac_init_boot:
    stp  x29, x30, [sp, #-16]!

    mrs  x0, cntpct_el0
    mrs  x1, cntfrq_el0
    eor  x0, x0, x1, lsl #17
    mov  x1, sp
    eor  x0, x0, x1, ror #23

    mov  x1, #0x7C15
    movk x1, #0x9E37, lsl #16
    movk x1, #0x79B9, lsl #32
    movk x1, #0xBF58, lsl #48
    eor  x1, x0, x1

    // pac_enable() clobbers x0-x4, so park the key on the stack.
    stp  x0, x1, [sp, #-16]!
    bl   pac_enable
    ldp  x2, x3, [sp], #16

    adrp x4, g_pac_enabled
    str  w0, [x4, :lo12:g_pac_enabled]
    adrp x4, g_pac_kernel_key
    add  x4, x4, :lo12:g_pac_kernel_key
    stp  x2, x3, [x4]

    ldp  x29, x30, [sp], #16
    br   x30

// void pac_init_secondary(void)
// Install the boot CPU's kernel key and enable EnIA on a secondary CPU.
.global pac_init_secondary
pac_init_secondary:
    adrp x0, g_pac_kernel_key
    add  x0, x0, :lo12:g_pac_kernel_key
    ldp  x0, x1, [x0]
    b    pac_enable
