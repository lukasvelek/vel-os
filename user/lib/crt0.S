// Program entry. The kernel starts us with rsp pointing at argc, then the argv pointers.
.global _start
_start:
    xorl %ebp, %ebp         // end of the frame-pointer chain, for debuggers
    movq (%rsp), %rdi       // argc
    leaq 8(%rsp), %rsi      // argv
    call main               // rsp is 16-byte aligned here, as the ABI wants before a call
    movl %eax, %edi
    call exit
