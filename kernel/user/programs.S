// Tiny user programs, built into the kernel image until we can load files (M8/M9).
// The kernel copies their bytes to 0x400000 in a new address space, so they may only
// use RIP-relative addressing for their own data.

#include "core/syscall.h"

.section .rodata

// Prints a message 3 times, half a second apart, then exits.
.global hello_start, hello_end
hello_start:
    movq $3, %rbx                       // loop counter; rbx is preserved across syscalls
1:
    movq $SYS_WRITE, %rax
    leaq hello_msg(%rip), %rdi
    movq $(hello_msg_end - hello_msg), %rsi
    syscall
    movq $SYS_SLEEP_MS, %rax
    movq $500, %rdi
    syscall
    decq %rbx
    jnz 1b
    movq $SYS_EXIT, %rax
    movq $0, %rdi
    syscall
hello_msg:
    .ascii "hello from user mode\n"
hello_msg_end:
hello_end:

// Tries two things it must not be allowed to do.
.global evil_start, evil_end
evil_start:
    // 1. Ask the kernel to print kernel memory: write() must refuse with -1.
    movq $SYS_WRITE, %rax
    movq $0xffffffff80000000, %rdi
    movq $16, %rsi
    syscall
    cmpq $-1, %rax
    jne 2f
    movq $SYS_WRITE, %rax
    leaq evil_msg(%rip), %rdi
    movq $(evil_msg_end - evil_msg), %rsi
    syscall
2:
    // 2. Read kernel memory directly: must page-fault and get this process killed.
    movq 0xffffffff80000000, %rax
    movq $SYS_EXIT, %rax                // not reached
    movq $1, %rdi
    syscall
evil_msg:
    .ascii "evil: write() refused a kernel pointer, now reading kernel memory...\n"
evil_msg_end:
evil_end: