#pragma once
// Calls the kernel directly, bypassing libc: for programs that test the kernel itself
// (evil, fuzz, test), where libc would check or copy the arguments first.
// Returns what the kernel returns: a result or -errno.
#include <stdint.h>
#ifndef VELOS_LIBC
#define VELOS_LIBC
#endif
#include <velos/syscall.h>

static inline long raw_syscall(uint64_t n, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
#ifdef __aarch64__
    register uint64_t x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c,
                      x3 __asm__("x3") = d, x4 __asm__("x4") = e, x5 __asm__("x5") = f;
    __asm__ volatile ("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return (long)x0;
#else
    long ret;
    register uint64_t r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
    __asm__ volatile ("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                      : "rcx", "r11", "memory");
    return ret;
#endif
}

#define RAW0(n)             raw_syscall(n, 0, 0, 0, 0, 0, 0)
#define RAW1(n, a)          raw_syscall(n, (uint64_t)(a), 0, 0, 0, 0, 0)
#define RAW2(n, a, b)       raw_syscall(n, (uint64_t)(a), (uint64_t)(b), 0, 0, 0, 0)
#define RAW3(n, a, b, c)    raw_syscall(n, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), 0, 0, 0)
#define RAW4(n, a, b, c, d) raw_syscall(n, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), 0, 0)
#define RAW6(n, a, b, c, d, e, f) \
    raw_syscall(n, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), (uint64_t)(e), (uint64_t)(f))
