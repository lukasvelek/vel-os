// void svm_run(uint64_t vmcb, uint64_t *gpr, uint64_t host) (M52b, kvm.c): enters the guest whose VMCB is at the physical address
// vmcb and comes back at its next exit. gpr: its registers in the cpu's numbering (rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi,
// r8...), rax and rsp aside, which the VMCB has. host: a page for what VMRUN doesn't keep of ours (FS, GS, TR, the MSRs of
// syscall). Call with interrupts off: they are on, but held back (clgi), while the guest runs, so one ends the run at once.
    .text
    .global svm_run
svm_run:
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    push %rdx
    push %rsi
    clgi
    mov %rdx, %rax
    vmsave %rax
    sti
    mov %rdi, %rax
    vmload %rax
    mov 8(%rsi), %rcx
    mov 16(%rsi), %rdx
    mov 24(%rsi), %rbx
    mov 40(%rsi), %rbp
    mov 56(%rsi), %rdi
    mov 64(%rsi), %r8
    mov 72(%rsi), %r9
    mov 80(%rsi), %r10
    mov 88(%rsi), %r11
    mov 96(%rsi), %r12
    mov 104(%rsi), %r13
    mov 112(%rsi), %r14
    mov 120(%rsi), %r15
    mov 48(%rsi), %rsi
    vmrun %rax
    vmsave %rax
    mov (%rsp), %rax
    mov %rcx, 8(%rax)
    mov %rdx, 16(%rax)
    mov %rbx, 24(%rax)
    mov %rbp, 40(%rax)
    mov %rsi, 48(%rax)
    mov %rdi, 56(%rax)
    mov %r8, 64(%rax)
    mov %r9, 72(%rax)
    mov %r10, 80(%rax)
    mov %r11, 88(%rax)
    mov %r12, 96(%rax)
    mov %r13, 104(%rax)
    mov %r14, 112(%rax)
    mov %r15, 120(%rax)
    mov 8(%rsp), %rax
    vmload %rax
    cli
    stgi
    add $16, %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    ret
