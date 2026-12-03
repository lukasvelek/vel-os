#pragma once
// Calls the kernel directly, bypassing libc: for programs that test the kernel itself
// (evil, fuzz, test), where libc would check or copy the arguments first.
// Returns what the kernel returns: a result or -errno.
#include <stdint.h>
#define VELOS_LIBC
#include <velos/syscall.h>

static inline long raw_syscall(uint64_t n, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    long ret;
    register uint64_t r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
    __asm__ volatile ("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                      : "rcx", "r11", "memory");
    return ret;
}

#define RAW0(n)             raw_syscall(n, 0, 0, 0, 0, 0, 0)
#define RAW1(n, a)          raw_syscall(n, (uint64_t)(a), 0, 0, 0, 0, 0)
#define RAW2(n, a, b)       raw_syscall(n, (uint64_t)(a), (uint64_t)(b), 0, 0, 0, 0)
#define RAW3(n, a, b, c)    raw_syscall(n, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), 0, 0, 0)
#define RAW4(n, a, b, c, d) raw_syscall(n, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), 0, 0)
#define RAW6(n, a, b, c, d, e, f) \
    raw_syscall(n, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), (uint64_t)(e), (uint64_t)(f))
