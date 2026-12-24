// For make test's page cache check (M26c), linked against libc.so like the ports: prints the
// physical address of the page of libc.so's text that holds printf, then waits for its stdin to
// close, so two of them run at once and their numbers can be compared.
#include <stdio.h>
#include <unistd.h>
#include "../raw_syscall.h"

int main(void)
{
    long phys = RAW1(SYS_PAGE_PHYS, printf);
    printf("%lx\n", phys);
    fflush(stdout);
    char c;
    while (read(0, &c, 1) > 0)
        ;
    return 0;
}
