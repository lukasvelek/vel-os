// Entering and leaving user mode. Both directions go through a struct interrupt_frame
// (idt.h), the same one interrupts use, and leave through isr_return (isr.S) with iretq.
#include "arch/x86_64/percpu.h"

#define USER_CS 0x23 // user code selector (0x20) | ring 3
#define USER_SS 0x1B // user data selector (0x18) | ring 3
#define SYSCALL_VECTOR 0x80 // only marks the frame; there is no int 0x80

// void enter_user_frame(struct interrupt_frame *f)
// Returns to user mode with the registers in f, which must lie on the current kernel stack
// (everything above it is abandoned). Never returns.
.global enter_user_frame
enter_user_frame:
    cli
    movq %rdi, %rsp
    jmp isr_return

// The CPU jumps here on the `syscall` instruction, with:
//   rax = syscall number, rdi/rsi/rdx/r10 = arguments,
//   rcx = user RIP, r11 = user RFLAGS, rsp = still the USER stack, interrupts off (SFMASK).
// shortcut: no protection against an NMI or machine check right here, before swapgs.
.global syscall_entry
syscall_entry:
    swapgs                  // GS base: the user's -> our struct cpu
    movq %rsp, %gs:CPU_USER_RSP_SCRATCH
    movq %gs:CPU_KERNEL_STACK_TOP, %rsp

    // what an interrupt from user mode would have pushed
    pushq $USER_SS
    pushq %gs:CPU_USER_RSP_SCRATCH
    pushq %r11              // RFLAGS
    pushq $USER_CS
    pushq %rcx              // RIP
    pushq $0                // error code
    pushq $SYSCALL_VECTOR

    // then the registers, in isr_common's order
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    sti                     // safe now that we're on this thread's kernel stack
    cld
    movq %rsp, %rdi         // syscall_dispatch(struct interrupt_frame *), result in its rax
    call syscall_dispatch   // stack is 16-byte aligned here (22 pushed qwords)

    cli
    jmp isr_return          // swapgs + iretq back to user mode
