#pragma once
// gdb makes one system call by number: tkill
#include <errno.h>
#include <velos/syscall.h>
#define __NR_tkill SYS_TGKILL
static inline long velos_tkill(int tid, int sig)
{
    long r;
    __asm__ volatile ("syscall" : "=a"(r) : "a"(SYS_TGKILL), "D"(-1L), "S"((long)tid), "d"((long)sig) : "rcx", "r11", "memory");
    return r < 0 ? (errno = (int)-r, -1) : r;
}
#define syscall(nr, tid, sig) velos_tkill(tid, sig)
