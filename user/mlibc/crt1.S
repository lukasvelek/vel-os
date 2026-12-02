// Program entry: the kernel starts us with rsp at argc (System V layout, see process.c).
.section .text
.global _start
_start:
	xor %ebp, %ebp          // end of the frame chain
	mov %rsp, %rdi          // __mlibc_entry(entry_stack, main)
	lea main(%rip), %rsi
	and $-16, %rsp
	call __mlibc_entry
	ud2

.section .note.GNU-stack,"",%progbits
