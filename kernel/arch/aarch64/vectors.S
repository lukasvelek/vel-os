// The aarch64 kernel's way in and out: exceptions and interrupts save a struct interrupt_frame (arch/trap.h) on the
// thread's kernel stack and call trap_handler(frame, kind); kind: 0 synchronous, 1 IRQ, 2 FIQ, 3 SError, + 4 from user mode.
#include "arch/percpu.h"
#include "arch/trap.h"

.macro kernel_entry kind
    .balign 0x80
    .if \kind == 0 // a fault in the kernel: maybe the stack's guard page, where nothing can be saved
        msr tpidrro_el0, x0 // nobody else uses it; back to 0 below, as programs can read it
        sub x0, sp, #FRAME_SIZE
        at s1e1w, x0
        isb
        mrs x0, par_el1
        tbnz x0, #0, stack_overflow
        mrs x0, tpidrro_el0
        msr tpidrro_el0, xzr
    .endif
    sub sp, sp, #FRAME_SIZE
    stp x0, x1, [sp]
    mov x1, #\kind
    b save
.endm

.section .text
.balign 2048
.global vectors
vectors:
    kernel_entry 3 // on SP_EL0: we never run on it
    kernel_entry 3
    kernel_entry 3
    kernel_entry 3
    kernel_entry 0
    kernel_entry 1
    kernel_entry 2
    kernel_entry 3
    kernel_entry 4
    kernel_entry 5
    kernel_entry 6
    kernel_entry 7
    kernel_entry 7 // 32-bit programs: none
    kernel_entry 7
    kernel_entry 7
    kernel_entry 7

save:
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
    mrs x10, elr_el1
    mrs x11, spsr_el1
    mrs x12, esr_el1
    tbz x1, #2, 1f
    mrs x9, sp_el0          // the user's stack pointer; in the kernel the register holds the thread
    mrs x13, tpidr_el1
    ldr x13, [x13, #CPU_CURRENT]
    msr sp_el0, x13
    b 2f
1:  add x9, sp, #FRAME_SIZE
2:  stp x30, x9, [sp, #240]
    stp x10, x11, [sp, #256]
    stp x12, x0, [sp, #272]
    mov x0, sp
    bl trap_handler         // returns with interrupts off
    // falls through

// back to where the frame on the stack says
trap_return:
    ldp x10, x11, [sp, #256]
    msr elr_el1, x10
    msr spsr_el1, x11
    ldp x30, x9, [sp, #240]
    tst x11, #15
    b.ne 1f
    msr sp_el0, x9
1:  ldp x0, x1, [sp]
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
    add sp, sp, #FRAME_SIZE
    eret
    dsb nsh                 // no speculation past eret
    isb

stack_overflow:
    msr tpidrro_el0, xzr
    mrs x0, tpidr_el1
    ldr x0, [x0, #CPU_EMERGENCY_TOP]
    mov sp, x0
    mrs x0, far_el1
    mrs x1, elr_el1
    mrs x2, esr_el1
    b trap_stack_overflow

// void enter_user_frame(struct interrupt_frame *f): to user mode with the registers in f, which lies on this thread's
// kernel stack. It is moved to the stack's top first: what is above it is abandoned. Never returns.
.global enter_user_frame
enter_user_frame:
    msr daifset, #2
    mrs x1, tpidr_el1
    ldr x1, [x1, #CPU_KERNEL_STACK_TOP]
    mov x2, #FRAME_SIZE
    add x3, x0, #FRAME_SIZE
1:  ldp x4, x5, [x3, #-16]! // from the end down: the two may overlap
    stp x4, x5, [x1, #-16]!
    subs x2, x2, #16
    b.ne 1b
    mov sp, x1
    b trap_return

// Limine jumps here on SP_EL0, with SP_EL1 pointing nowhere: we run on SP_EL1 always, as exceptions do
.global _start
_start:
    msr daifset, #15
    msr spsel, #1
    adrp x0, boot_stack_top
    add x0, x0, :lo12:boot_stack_top
    mov sp, x0
    mov x29, xzr
    mov x30, xzr
    b kmain

.global ap_start // the other cpus: x0 is the struct limine_mp_info
ap_start:
    msr daifset, #15
    mov x1, sp
    msr spsel, #1
    mov sp, x1
    mov x29, xzr
    mov x30, xzr
    b ap_main

.section .bss
.balign 16
    .space 65536
boot_stack_top:
