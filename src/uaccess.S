// BrainixKernel — uaccess.S
// Ассемблерные хелперы для безопасного копирования kernel<->user.
// Recovery state живёт в cpu_local_t и адресуется через TPIDR_EL1.

.section .text

.global copy_from_user
.global copy_to_user

// int copy_from_user(void *dst, const void *user_src, uint64_t len)
copy_from_user:
    cbz x2, .Lcff_empty
    movz x11, #1, lsl #16
    cmp x1, x11
    b.lo .Lcff_bad_range
    movz x11, #0x8000, lsl #32
    adds x12, x1, x2
    b.cs .Lcff_bad_range
    cmp x12, x11
    b.hi .Lcff_bad_range

    stp x19, x20, [sp, #-16]!
    stp x21, x22, [sp, #-16]!
    stp x23, x24, [sp, #-16]!
    stp x25, x26, [sp, #-16]!
    stp x27, x28, [sp, #-16]!
    stp x29, x30, [sp, #-16]!

    mov x19, x0
    mov x20, x1
    mov x21, x2
    bl mmu_pan_off

    mov x0, x20
    add x1, x20, x21
    adr x2, .Lcff_recovery
    bl uaccess_begin

    mov x9, #0
.Lcff_loop:
    cmp x9, x21
    b.hs .Lcff_done
    ldrb w10, [x20, x9]
    strb w10, [x19, x9]
    add x9, x9, #1
    b .Lcff_loop

.Lcff_done:
    bl mmu_pan_on
    bl uaccess_end
    mov x0, #0
    b .Lcff_epilogue

.Lcff_recovery:
    bl mmu_pan_on
    bl uaccess_end
    mov x0, #-1

.Lcff_epilogue:
    ldp x29, x30, [sp], #16
    ldp x27, x28, [sp], #16
    ldp x25, x26, [sp], #16
    ldp x23, x24, [sp], #16
    ldp x21, x22, [sp], #16
    ldp x19, x20, [sp], #16
    ret

.Lcff_empty:
    mov x0, #0
    ret

.Lcff_bad_range:
    mov x0, #-1
    ret

// int copy_to_user(void *user_dst, const void *src, uint64_t len)
copy_to_user:
    cbz x2, .Lctu_empty
    movz x11, #1, lsl #16
    cmp x0, x11
    b.lo .Lctu_bad_range
    movz x11, #0x8000, lsl #32
    adds x12, x0, x2
    b.cs .Lctu_bad_range
    cmp x12, x11
    b.hi .Lctu_bad_range

    stp x19, x20, [sp, #-16]!
    stp x21, x22, [sp, #-16]!
    stp x23, x24, [sp, #-16]!
    stp x25, x26, [sp, #-16]!
    stp x27, x28, [sp, #-16]!
    stp x29, x30, [sp, #-16]!

    mov x19, x0
    mov x20, x1
    mov x21, x2
    bl mmu_pan_off

    mov x0, x19
    add x1, x19, x21
    adr x2, .Lctu_recovery
    bl uaccess_begin

    mov x9, #0
.Lctu_loop:
    cmp x9, x21
    b.hs .Lctu_done
    ldrb w10, [x20, x9]
    strb w10, [x19, x9]
    add x9, x9, #1
    b .Lctu_loop

.Lctu_done:
    bl mmu_pan_on
    bl uaccess_end
    mov x0, #0
    b .Lctu_epilogue

.Lctu_recovery:
    bl mmu_pan_on
    bl uaccess_end
    mov x0, #-1

.Lctu_epilogue:
    ldp x29, x30, [sp], #16
    ldp x27, x28, [sp], #16
    ldp x25, x26, [sp], #16
    ldp x23, x24, [sp], #16
    ldp x21, x22, [sp], #16
    ldp x19, x20, [sp], #16
    ret

.Lctu_empty:
    mov x0, #0
    ret

.Lctu_bad_range:
    mov x0, #-1
    ret
