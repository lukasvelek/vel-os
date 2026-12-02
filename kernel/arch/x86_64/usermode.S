// Entering and leaving user mode.

// void jump_to_user(uint64_t rip, uint64_t rsp)
// Starts running user code at rip with stack rsp, in ring 3. Never returns.
.global jump_to_user
jump_to_user:
    pushq $0x1B             // SS: user data selector (0x18) | ring 3
    pushq %rsi              // RSP
    pushq $0x202            // RFLAGS: interrupts enabled
    pushq $0x23             // CS: user code selector (0x20) | ring 3
    pushq %rdi              // RIP
    // Don't leak kernel values to user space.
    xorl %eax, %eax
    xorl %ebx, %ebx
    xorl %ecx, %ecx
    xorl %edx, %edx
    xorl %esi, %esi
    xorl %edi, %edi
    xorl %ebp, %ebp
    xorl %r8d, %r8d
    xorl %r9d, %r9d
    xorl %r10d, %r10d
    xorl %r11d, %r11d
    xorl %r12d, %r12d
    xorl %r13d, %r13d
    xorl %r14d, %r14d
    xorl %r15d, %r15d
    iretq

// The CPU jumps here on the `syscall` instruction, with:
//   rax = syscall number, rdi/rsi/rdx = arguments,
//   rcx = user RIP, r11 = user RFLAGS, rsp = still the USER stack, interrupts off (SFMASK).
// shortcut: one scratch variable works on one CPU only; SMP needs swapgs and per-CPU data.
.global syscall_entry
syscall_entry:
    movq %rsp, user_rsp_scratch(%rip)
    movq kernel_stack_top(%rip), %rsp
    pushq user_rsp_scratch(%rip)
    pushq %rcx
    pushq %r11
    pushq %rdi
    pushq %rsi
    pushq %rdx
    pushq %r8
    pushq %r9
    pushq %r10
    subq $8, %rsp           // 9 pushes + 8 = 80 bytes: keeps the stack 16-byte aligned for the call
    sti                     // safe now that we're on this thread's kernel stack

    movq %rax, %rcx         // 4th argument: syscall number
    call syscall_dispatch   // syscall_dispatch(arg1, arg2, arg3, number), result in rax

    cli
    addq $8, %rsp
    popq %r10
    popq %r9
    popq %r8
    popq %rdx
    popq %rsi
    popq %rdi
    popq %r11
    popq %rcx
    popq %rsp               // back to the user stack
    sysretq                 // to rcx with RFLAGS = r11, in ring 3

.data
user_rsp_scratch:
    .quad 0