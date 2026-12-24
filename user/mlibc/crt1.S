// Program entry: the kernel starts us with sp at argc (System V layout, see process.c).
.section .text
.global _start
_start:
#ifdef __aarch64__
	mov x29, #0             // end of the frame chain
	mov x30, #0
	mov x0, sp              // __mlibc_entry(entry_stack, main)
	adrp x1, main
	add x1, x1, :lo12:main
	bl __mlibc_entry
	brk #1
#else
	xor %ebp, %ebp          // end of the frame chain
	mov %rsp, %rdi          // __mlibc_entry(entry_stack, main)
	lea main(%rip), %rsi
	and $-16, %rsp
	call __mlibc_entry
	ud2
#endif

.section .note.GNU-stack,"",%progbits
