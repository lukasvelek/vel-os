// Tries things it must not be allowed to do. The test suite expects it to be killed by SIGSEGV.
#include <errno.h>
#include <stdio.h>
#include "raw_syscall.h"

#define KERNEL_ADDR 0xffffffff80000000UL

int main(void)
{
    // 1. Hand kernel pointers to system calls: each must fail with EFAULT.
    uint64_t k = KERNEL_ADDR;
    if (RAW3(SYS_WRITE, 1, k, 16) != -EFAULT
        || RAW3(SYS_READ, 0, k, 16) != -EFAULT
        || RAW3(SYS_EXECVE, "/bin/hello", k, 0) != -EFAULT
        || RAW3(SYS_EXECVE, "/bin/hello", 0, k) != -EFAULT
        || RAW3(SYS_EXECVE, k, 0, 0) != -EFAULT
        || RAW2(SYS_OPEN, k, 0) != -EFAULT
        || RAW1(SYS_PIPE, k) != -EFAULT
        || RAW2(SYS_FSTAT, 0, k) != -EFAULT
        || RAW2(SYS_STAT, "/bin", k) != -EFAULT
        || RAW3(SYS_WAITPID, -1, k, 0) != -EFAULT
        || RAW3(SYS_SIGACTION, 2, k, 0) != -EFAULT
        || RAW3(SYS_SIGPROCMASK, 0, 0, k) != -EFAULT
        || RAW1(SYS_SET_FS_BASE, k) != -EINVAL
        || RAW4(SYS_MMAP, k, 4096, 3, 0x32) != -EINVAL) // MAP_FIXED over the kernel
        return 2;
    printf("evil: system calls refused kernel pointers, now reading kernel memory...\n");
    fflush(stdout);

    // 2. Read kernel memory directly: must page-fault and get this process killed.
    volatile long x = *(volatile long *)KERNEL_ADDR;
    (void)x;
    return 1;
}
