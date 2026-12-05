// The first user process (root). Shows the message of the day, keeps a login prompt running
// on the console, and collects the exit status of every orphan it adopts.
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

    // the clock from the network (M26f), in the background: DHCP may not be done yet, and it
    // waits for an answer. Quietly: the login prompt is on the console
    if (fork() == 0)
    {
        int null = open("/dev/null", O_WRONLY);
        dup2(null, STDOUT_FILENO);
        dup2(null, STDERR_FILENO);
        sleep(5); // shortcut: a fixed wait for DHCP; ask the kernel whether a card is configured if 5 s is too short
        execl("/bin/ntpdate", "ntpdate", (char *)NULL);
        _exit(127);
    }

    for (;;)
    {
        int login = fork();
        if (login == 0)
        {
            char *argv[] = { "/bin/login", NULL };
            execv(argv[0], argv);
            dprintf(STDERR_FILENO, "init: cannot start /bin/login\n");
            _exit(127);
        }
        if (login < 0)
            return 1;

        int status = 0, pid;
        while ((pid = wait(&status)) != login && pid > 0)
            ; // an adopted orphan: nothing to do but collect it

        if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
            return 1; // login can't start; the kernel reports that init exited
        printf("init: session ended, starting a new login\n");
    }
}
