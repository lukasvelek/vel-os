// Flat binary, loaded from the initrd to 0x400000. Tries two things it must not be allowed to do.

#include "core/syscall.h"

.global _start
_start:
    // 1. Ask the kernel to print kernel memory: write() must refuse with -1.
    movq $SYS_WRITE, %rax
    movq $0xffffffff80000000, %rdi
    movq $16, %rsi
    syscall
    cmpq $-1, %rax
    jne 2f
    movq $SYS_WRITE, %rax
    leaq msg(%rip), %rdi
    movq $(msg_end - msg), %rsi
    syscall
2:
    // 2. Read kernel memory directly: must page-fault and get this process killed.
    movq 0xffffffff80000000, %rax
    movq $SYS_EXIT, %rax                // not reached
    movq $1, %rdi
    syscall
msg:
    .ascii "evil: write() refused a kernel pointer, now reading kernel memory...\n"
msg_end:
