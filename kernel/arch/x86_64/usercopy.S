// int64_t user_copy(void *dst, const void *src, uint64_t len)
// Copies between kernel and user memory (one side already checked by user_readable/user_writable).
// Returns 0, or -EFAULT (-14) if a user page went away since the check (another thread's munmap):
// the page fault handler sees the fault at user_copy_insn or user_copy_tail and resumes at user_copy_fixup, a
// two-entry exception table.
.global user_copy
.global user_copy_insn
.global user_copy_tail
.global user_copy_fixup
user_copy:
    movq %rdx, %rcx
    shrq $3, %rcx
    andl $7, %edx
    cmpb $0, smap_enabled(%rip)
    je 1f
    stac
1:
user_copy_insn:
    rep movsq
    movl %edx, %ecx
user_copy_tail:
    rep movsb
    xorl %eax, %eax
    jmp 2f
user_copy_fixup:
    movq $-14, %rax
2:
    cmpb $0, smap_enabled(%rip)
    je 3f
    clac
3:
    ret
