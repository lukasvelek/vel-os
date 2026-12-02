// Prints a message 3 times, half a second apart. Exits with the number of arguments it got,
// so the kernel's boot test can check that argv arrived.
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    for (int i = 0; i < 3; i++)
    {
        printf("hello from user mode (%s", argv[0]);
        for (int a = 1; a < argc; a++)
            printf(" %s", argv[a]);
        printf(")\n");
        usleep(500000);
    }
    return argc - 1;
}
