#pragma once
// Linux's syscall() for the two calls libdispatch makes by number: futex (its waits and wakes) and gettid
#include <errno.h>
#include <stdint.h>
#include <time.h>
#include <velos/syscall.h>
#undef SYS_futex
#undef SYS_gettid
#define SYS_futex SYS_FUTEX
#define SYS_gettid SYS_GETTID
static inline long velos_syscall(long nr, long a, long op, long val, const struct timespec *t)
{
    register uint64_t ns __asm__("r10") = t ? (uint64_t)t->tv_sec * 1000000000 + (uint64_t)t->tv_nsec : UINT64_MAX;
    long r;
    __asm__ volatile ("syscall" : "=a"(r) : "a"(nr), "D"(a), "S"(op & 127), "d"(val), "r"(ns) : "rcx", "r11", "memory");
    return r < 0 ? (errno = (int)-r, -1) : r;
}
#define syscall1(nr) velos_syscall(nr, 0, 0, 0, 0)
#define syscall6(nr, addr, op, val, timeout, addr2, val3) velos_syscall(nr, (long)(addr), op, val, timeout)
#define syscall_pick(a, b, c, d, e, f, g, name, ...) name
#define syscall(...) syscall_pick(__VA_ARGS__, syscall6, syscall6, syscall6, syscall6, syscall6, syscall6, syscall1)(__VA_ARGS__)
