// Flat binary, loaded from the initrd to 0x400000. Prints a message 3 times,
// half a second apart, then exits.

#include "core/syscall.h"

.global _start
_start:
    movq $3, %rbx                       // loop counter; rbx is preserved across syscalls
1:
    movq $SYS_WRITE, %rax
    leaq msg(%rip), %rdi
    movq $(msg_end - msg), %rsi
    syscall
    movq $SYS_SLEEP_MS, %rax
    movq $500, %rdi
    syscall
    decq %rbx
    jnz 1b
    movq $SYS_EXIT, %rax
    movq $0, %rdi
    syscall
msg:
    .ascii "hello from user mode\n"
msg_end:
