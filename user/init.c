// The first user process. Shows the message of the day, then keeps a shell running.
#include "libc.h"

int main(void)
{
    char motd[256];
    long n = read_file("/etc/motd", 0, motd, sizeof(motd));
    if (n > 0)
        write(motd, n);

    for (;;)
    {
        char *argv[] = { "/bin/sh", NULL };
        long pid = spawn(argv[0], argv);
        if (pid < 0)
        {
            printf("init: cannot start %s\n", argv[0]);
            return 1;
        }

        wait(pid);
        printf("init: shell exited, starting a new one\n");
    }
}
