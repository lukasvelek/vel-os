// Signal handlers return here (sigaction passes it as the restorer): back into the kernel,
// which puts back the registers the signal interrupted.
#define SYS_SIGRETURN 20

.section .text
.global __mlibc_signal_restore
.hidden __mlibc_signal_restore // libc.so and ld.so each use their own
__mlibc_signal_restore:
#ifdef __aarch64__
	mov x8, #SYS_SIGRETURN
	svc #0
	brk #1
#else
	mov $SYS_SIGRETURN, %eax
	syscall
	ud2
#endif

.section .note.GNU-stack,"",%progbits
