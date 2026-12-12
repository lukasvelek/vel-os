// The first user process (root). Runs the desktop session (M27): the graphical greeter in a wm of its
// own; when someone logs in, that wm ends and the user's session, `wm panel term`, runs as them; when
// it ends (log out) the greeter comes back, and a restart or shutdown asked for in the panel is done
// here. If wm cannot run, or the greeter is left with Ctrl+Alt+Backspace, the text login on the
// console runs once instead, the recovery path. With "text" on the kernel command line (the
// "VEL OS (text mode)" boot entry) only the text login runs, as before M27. init also collects the
// exit status of every orphan it adopts.
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>
#include "wm.h"

static int wait_for(int pid)
{
    int status = 0, p;
    while ((p = wait(&status)) != pid && p > 0)
        ; // an adopted orphan: nothing to do but collect it
    return p == pid ? status : -1;
}

// whether the kernel command line has the word "text"
static int text_mode(void)
{
    char line[256] = "";
    int fd = open("/proc/cmdline", O_RDONLY);
    if (fd >= 0)
    {
        read(fd, line, sizeof(line) - 2);
        close(fd);
    }
    for (char *word = strtok(line, " \n"); word; word = strtok(NULL, " \n"))
        if (strcmp(word, "text") == 0)
            return 1;
    return 0;
}

// one login on the console, as a process of its own; init exits if login can't start
static void text_login(void)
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
        _exit(1);
    int status = wait_for(login);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
        _exit(1); // login can't start; the kernel reports that init exited
    printf("init: session ended, starting a new login\n");
}

// the greeter, in a wm of its own: the name of whoever logged in goes to user, "" if nobody did;
// returns wm's wait status
static int greeter(char *user, size_t size)
{
    int p[2];
    user[0] = '\0';
    if (pipe(p) < 0)
        return -1;
    int wfd = fcntl(p[1], F_DUPFD, 20); // out of the way of the fds wm gives its clients (3-6, and dup2 sources from 10)
    close(p[1]);
    char fd[16];
    snprintf(fd, sizeof(fd), "%d", wfd);
    int pid = fork();
    if (pid == 0)
    {
        close(p[0]);
        char *argv[] = { "/bin/wm", "/bin/greeter", fd, NULL };
        execv(argv[0], argv);
        _exit(127);
    }
    close(wfd);
    int status = pid < 0 ? -1 : wait_for(pid);
    long n = read(p[0], user, size - 1); // every writer is gone by now: it ends rather than waits
    close(p[0]);
    user[n > 0 ? n : 0] = '\0';
    user[strcspn(user, "\n")] = '\0';
    return status;
}

// the user's session; what wm's exit status asked for (wm.h), or -1
static int session(struct passwd *pw)
{
    // the console's user gets the screen and the raw input devices (root's, 0600, at boot); sound goes through soundd
    static const char *const devices[] = { "/dev/fb0", "/dev/fbmode", "/dev/fbcursor", "/dev/input" };
    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++)
        chown(devices[i], pw->pw_uid, pw->pw_gid);

    int pid = fork();
    if (pid == 0)
    {
        // group first: after setuid we are no longer root and may not change it
        if (setgid(pw->pw_gid) < 0 || setuid(pw->pw_uid) < 0)
            _exit(126);
        setenv("HOME", pw->pw_dir, 1);
        setenv("USER", pw->pw_name, 1);
        setenv("SHELL", pw->pw_shell, 1);
        chdir(pw->pw_dir);
        char *argv[] = { "/bin/wm", "/bin/panel", "+", "/bin/term", NULL };
        execv(argv[0], argv);
        _exit(127);
    }
    int status = pid < 0 ? -1 : wait_for(pid);
    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++)
        chown(devices[i], 0, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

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

    // M36: counts a trial boot after an update (the third unconfirmed one puts the old kernel back and
    // reboots); a kernel that is still up and running init 30 s later is confirmed.
    // shortcut: 30 s of uptime stands for "reached the greeter"; make the greeter confirm if that is too weak
    pid_t vu = fork();
    if (vu == 0)
    {
        execl("/bin/vupdate", "vupdate", "boot", (char *)NULL);
        _exit(127);
    }
    if (vu > 0)
        waitpid(vu, NULL, 0);
    if (fork() == 0)
    {
        sleep(30);
        execl("/bin/vupdate", "vupdate", "confirm", (char *)NULL);
        _exit(127);
    }

    // the sound server (M32a); it owns /dev/dsp, so the session's user gets no direct access to it
    if (fork() == 0)
    {
        execl("/bin/soundd", "soundd", (char *)NULL);
        _exit(127);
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

    int text = text_mode();
    for (;;)
    {
        if (text)
        {
            text_login();
            continue;
        }
        char user[64];
        int status = greeter(user, sizeof(user));
        struct passwd *pw = user[0] ? getpwnam(user) : NULL;
        if (pw != NULL)
        {
            int asked = session(pw);
            if (asked == WM_EXIT_REBOOT)
                reboot(RB_AUTOBOOT);
            if (asked == WM_EXIT_SHUTDOWN)
                reboot(RB_POWER_OFF);
            continue; // logged out: the greeter again
        }
        printf("init: no desktop (wm status %d): text login\n", status);
        text_login();
    }
}
