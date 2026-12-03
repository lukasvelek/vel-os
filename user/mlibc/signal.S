// Signal handlers return here (sigaction passes it as the restorer): back into the kernel,
// which puts back the registers the signal interrupted.
#define SYS_SIGRETURN 20

.section .text
.global __mlibc_signal_restore
.hidden __mlibc_signal_restore // libc.so and ld.so each use their own
__mlibc_signal_restore:
	mov $SYS_SIGRETURN, %eax
	syscall
	ud2

.section .note.GNU-stack,"",%progbits
