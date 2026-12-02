// Tries things it must not be allowed to do. The kernel's boot test expects it to be killed.
#include "libc.h"

#define KERNEL_ADDR 0xffffffff80000000UL

int main(void)
{
    // 1. Hand kernel pointers to system calls: each must fail with -1.
    if (write((void *)KERNEL_ADDR, 16) != -1
        || read((void *)KERNEL_ADDR, 16) != -1
        || spawn("/bin/hello", (char **)KERNEL_ADDR) != -1
        || spawn((char *)KERNEL_ADDR, NULL) != -1
        || read_file("/etc/motd", 0, (void *)KERNEL_ADDR, 16) != -1)
        return 2;
    printf("evil: system calls refused kernel pointers, now reading kernel memory...\n");

    // 2. Read kernel memory directly: must page-fault and get this process killed.
    volatile long x = *(volatile long *)KERNEL_ADDR;
    (void)x;
    return 1;
}
