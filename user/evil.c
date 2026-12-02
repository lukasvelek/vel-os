// Tries things it must not be allowed to do. The test suite expects it to be killed by SIGSEGV.
#include "libc.h"

#define KERNEL_ADDR 0xffffffff80000000UL

int main(void)
{
    // 1. Hand kernel pointers to system calls: each must fail with EFAULT.
    char *kernel = (char *)KERNEL_ADDR;

    if (write(STDOUT_FILENO, kernel, 16) != -1 || errno != EFAULT
        || read(STDIN_FILENO, kernel, 16) != -1 || errno != EFAULT
        || execv("/bin/hello", (char **)kernel) != -1 || errno != EFAULT
        || execv(kernel, NULL) != -1 || errno != EFAULT
        || open(kernel, O_RDONLY) != -1 || errno != EFAULT
        || pipe((int *)kernel) != -1 || errno != EFAULT
        || fstat(STDIN_FILENO, (struct sys_stat *)kernel) != -1 || errno != EFAULT
        || waitpid(-1, (int *)kernel, 0) != -1 || errno != EFAULT)
        return 2;
    printf("evil: system calls refused kernel pointers, now reading kernel memory...\n");

    // 2. Read kernel memory directly: must page-fault and get this process killed.
    volatile long x = *(volatile long *)KERNEL_ADDR;
    (void)x;
    return 1;
}
