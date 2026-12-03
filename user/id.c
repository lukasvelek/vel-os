// Prints who the caller is: its real and effective user and group ids.
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    printf("uid=%u euid=%u gid=%u egid=%u\n", (unsigned)getuid(), (unsigned)geteuid(),
           (unsigned)getgid(), (unsigned)getegid());
    return 0;
}
