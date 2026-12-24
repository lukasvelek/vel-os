// int64_t user_copy(void *dst, const void *src, uint64_t len): between kernel and user memory (one side already checked).
// 0, or -EFAULT if a user page went away since: trap.c resumes a fault between the first two labels at the third.
.global user_copy
.global user_copy_end
.global user_copy_fixup
user_copy:
    cmp x2, #8
    b.lo 2f
1:  ldr x3, [x1], #8
    str x3, [x0], #8
    sub x2, x2, #8
    cmp x2, #8
    b.hs 1b
2:  cbz x2, 4f
3:  ldrb w3, [x1], #1
    strb w3, [x0], #1
    subs x2, x2, #1
    b.ne 3b
4:  mov x0, #0
    ret
user_copy_end:
user_copy_fixup:
    mov x0, #-14
    ret
