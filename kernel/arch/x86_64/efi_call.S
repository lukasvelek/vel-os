// uint64_t efi_enter(function, const uint64_t args[5], pml4, stack_top): calls the firmware (Microsoft's calling
// convention) on its own page tables and stack; interrupts are off (efi.c)
.global efi_enter
efi_enter:
    push %rbp
    push %rbx
    mov %rsp, %rbp
    mov %cr3, %rbx          // rbx and rbp are the callee's to keep in both conventions
    mov %rdi, %rax
    mov %rsi, %r11
    mov %rdx, %cr3
    mov %rcx, %rsp
    and $-16, %rsp
    sub $48, %rsp           // 32 bytes for the four register arguments, then the fifth
    mov 32(%r11), %r10
    mov %r10, 32(%rsp)
    mov 0(%r11), %rcx
    mov 8(%r11), %rdx
    mov 16(%r11), %r8
    mov 24(%r11), %r9
    cld
    call *%rax
    mov %rbx, %cr3
    mov %rbp, %rsp
    pop %rbx
    pop %rbp
    ret
.section .note.GNU-stack,"",@progbits
