// M44 part 1: the exception vector table. Every entry saves x0-x30, ELR, SPSR and ESR into a frame on the stack and
// calls exception(kind, frame): kind 0 synchronous, 1 IRQ, 2 FIQ, 3 SError. Only the current EL with SP_ELx is used.

.macro entry kind
    .balign 0x80
    sub sp, sp, #(34 * 8)
    stp x0, x1, [sp, #0]
    mov x0, #\kind
    b save
.endm

.section .text
.balign 2048
.global vectors
vectors:
    entry 0 // current EL, SP_EL0
    entry 1
    entry 2
    entry 3
    entry 0 // current EL, SP_ELx
    entry 1
    entry 2
    entry 3
    entry 0 // lower EL, aarch64
    entry 1
    entry 2
    entry 3
    entry 0 // lower EL, aarch32
    entry 1
    entry 2
    entry 3

save:
    // x0 holds kind now; x0 and x1 are already saved at [sp]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    mrs x9, elr_el1
    mrs x10, spsr_el1
    mrs x11, esr_el1
    stp x30, x9, [sp, #240]
    stp x10, x11, [sp, #256]
    mov x1, sp
    bl exception
    ldp x30, x9, [sp, #240]
    ldp x10, x11, [sp, #256]
    msr elr_el1, x9
    msr spsr_el1, x10
    ldp x0, x1, [sp, #0]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldp x18, x19, [sp, #144]
    ldp x20, x21, [sp, #160]
    ldp x22, x23, [sp, #176]
    ldp x24, x25, [sp, #192]
    ldp x26, x27, [sp, #208]
    ldp x28, x29, [sp, #224]
    add sp, sp, #(34 * 8)
    eret
