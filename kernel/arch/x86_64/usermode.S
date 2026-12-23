// Entering and leaving user mode. Both directions go through a struct interrupt_frame
// (idt.h), the same one interrupts use, and leave through isr_return (isr.S) with iretq.
#include "arch/x86_64/percpu.h"

#define USER_CS 0x23 // user code selector (0x20) | ring 3
#define USER_SS 0x1B // user data selector (0x18) | ring 3
#define USER_CS32 0x3B // 32-bit user code (0x38) | ring 3
#define SYSCALL_VECTOR 0x80 // marks the frame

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
.macro SYSCALL_ENTRY cs
    swapgs                  // GS base: the user's -> our struct cpu
    movq %rsp, %gs:CPU_USER_RSP_SCRATCH
    movq %gs:CPU_KERNEL_STACK_TOP, %rsp

    // what an interrupt from user mode would have pushed
    pushq $USER_SS
    pushq %gs:CPU_USER_RSP_SCRATCH
    pushq %r11              // RFLAGS
    pushq $\cs
    pushq %rcx              // RIP
    pushq $0                // error code
    pushq $SYSCALL_VECTOR
.endm

// `syscall` from 32-bit code, which only AMD's processors allow (elsewhere it is an invalid instruction). No program of
// ours does it, but it must land somewhere: as an int 0x80 whose ecx is lost.
.global syscall_entry32
syscall_entry32:
    SYSCALL_ENTRY USER_CS32
    jmp push_registers

// int 0x80 (M50b), a 32-bit Linux program's system call: eax = number, ebx/ecx/edx/esi/edi/ebp = arguments. Only ring 3
// comes here; the cpu has pushed ss to rip and turned interrupts off.
.global int80_entry
int80_entry:
    pushq $0
    pushq $SYSCALL_VECTOR
    cmpb $0, smap_enabled(%rip)
    je 0f
    clac                    // the program may have set AC, which would turn SMAP off
0:
    swapgs
    jmp push_registers

.global syscall_entry
syscall_entry:
    SYSCALL_ENTRY USER_CS

push_registers:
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
