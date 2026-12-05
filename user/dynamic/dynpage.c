// For make test's page cache check (M26c), linked against libc.so like the ports: prints the
// physical address of the page of libc.so's text that holds printf, then waits for its stdin to
// close, so two of them run at once and their numbers can be compared.
#include <stdio.h>
#include <unistd.h>
#define VELOS_LIBC
#include <velos/syscall.h>

int main(void)
{
    long phys;
    __asm__ volatile ("syscall" : "=a"(phys) : "a"(SYS_PAGE_PHYS), "D"((long)printf) : "rcx", "r11", "memory");
    printf("%lx\n", phys);
    fflush(stdout);
    char c;
    while (read(0, &c, 1) > 0)
        ;
    return 0;
}
