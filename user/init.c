// The first user process. Shows the message of the day, keeps a shell running, and collects
// the exit status of every orphan it adopts.
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/wait.h>

int main(void)
{
    int fd = open("/etc/motd", O_RDONLY);
    if (fd >= 0)
    {
        char buf[256];
        long n;
        while ((n = read(fd, buf, sizeof(buf))) > 0)
            write(STDOUT_FILENO, buf, n);
        close(fd);
    }

    for (;;)
    {
        int shell = fork();
        if (shell == 0)
        {
            char *argv[] = { "/bin/sh", NULL };
            execv(argv[0], argv);
            dprintf(STDERR_FILENO, "init: cannot start /bin/sh\n");
            _exit(127);
        }
        if (shell < 0)
            return 1;

        int status = 0, pid;
        while ((pid = wait(&status)) != shell && pid > 0)
            ; // an adopted orphan: nothing to do but collect it

        if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
            return 1; // the shell can't start; the kernel reports that init exited
        printf("init: shell exited, starting a new one\n");
    }
}
