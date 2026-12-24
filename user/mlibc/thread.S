// Threads (M26b). __velos_clone(stack, tls) makes a thread that starts here with rsp = stack,
// where sys_prepare_stack (thread.cpp) left entry, tcb, arg and a zero; it pops them and calls
// __mlibc_thread_trampoline(entry, tcb, arg) with rsp % 16 == 8, as the ABI wants at a call.
.section .text
.global __velos_clone
__velos_clone:
#ifdef __aarch64__
	mov x8, #66 // SYS_CLONE
	svc #0
	cbz x0, 1f
	ret // the parent: the tid or -errno
1:
	ldp x0, x1, [sp], #16
	ldp x2, x3, [sp], #16
	mov x29, #0
	bl __mlibc_thread_trampoline
	brk #1 // it never returns
#else
	mov $66, %eax // SYS_CLONE
	syscall
	test %rax, %rax
	jz 1f
	ret // the parent: the tid or -errno
1:
	pop %rdi
	pop %rsi
	pop %rdx
	pop %rcx
	call __mlibc_thread_trampoline
	ud2 // it never returns
#endif

.section .note.GNU-stack,"",%progbits
