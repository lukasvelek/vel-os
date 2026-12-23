// The first user process (root). Runs the desktop session (M27): the graphical greeter in a wm of its
// own; when someone logs in, that wm ends and the user's session, `wm panel term`, runs as them; when
// it ends (log out) the greeter comes back, and a restart or shutdown asked for in the panel is done
// here. If wm cannot run, or the greeter is left with Ctrl+Alt+Backspace, the text login on the
// console runs once instead, the recovery path. With "text" on the kernel command line (the
// "VEL OS (text mode)" boot entry) only the text login runs, as before M27. init also collects the
// exit status of every orphan it adopts.
#define _DEFAULT_SOURCE
#include <grp.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>
#include "raw_syscall.h"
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
        int first = access("/etc/welcome", F_OK) == 0; // M61b: installed without an account
        if (first && (mkdir("/run/welcome", 0700) == 0 || errno == EEXIST))
            setenv("HOME", "/run/welcome", 1); // its settings, until there is somebody to give them to
        char *argv[] = { "/bin/wm", first ? "/bin/welcome" : "/bin/greeter", fd, NULL };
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

// in a child: become the user who logged in, with their environment and home
static long login_id; // M55a: the session's, which its processes inherit

static void become(struct passwd *pw)
{
    RAW3(SYS_LOGIN, SYS_LOGIN_JOIN, login_id, 0);
    // group first: after setuid we are no longer root and may not change it
    if (initgroups(pw->pw_name, pw->pw_gid) < 0 || setgid(pw->pw_gid) < 0 || setuid(pw->pw_uid) < 0)
        _exit(126);
    setenv("HOME", pw->pw_dir, 1);
    setenv("USER", pw->pw_name, 1);
    setenv("SHELL", pw->pw_shell, 1);
    char run[64];
    snprintf(run, sizeof(run), "/run/user/%u", (unsigned)pw->pw_uid);
    setenv("XDG_RUNTIME_DIR", run, 1);
    chdir(pw->pw_dir);
}

// the user's session; what wm's exit status asked for (wm.h), or -1
// shortcut: one desktop at a time (no headless wm, fast user switching, or CPU shares and limits per user); M55a part 2
static int session(struct passwd *pw)
{
    // the console's user gets the screen and the raw input devices (root's, 0600, at boot); sound goes through soundd
    static const char *const devices[] = { "/dev/fb0", "/dev/fbmode", "/dev/fbcursor", "/dev/input" };
    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++)
        chown(devices[i], pw->pw_uid, pw->pw_gid);
    // M55a: a login session for everything the user runs, and their /run/user/UID for sockets
    login_id = RAW3(SYS_LOGIN, SYS_LOGIN_NEW, 0, 0);
    char run[64];
    snprintf(run, sizeof(run), "/run/user/%u", (unsigned)pw->pw_uid);
    mkdir("/run/user", 0755);
    mkdir(run, 0700);
    chown(run, pw->pw_uid, pw->pw_gid);

    // M53b: the user's services (~/.config/vsvc) run for as long as the session; log out stops them
    int services = fork();
    if (services == 0)
    {
        become(pw);
        execl("/bin/vsvc", "vsvc", "--user", (char *)NULL);
        _exit(127);
    }
    int pid = fork();
    if (pid == 0)
    {
        become(pw);
        char *argv[] = { "/bin/wm", "/bin/panel", "+", "/bin/ime", "+", "/bin/term", NULL };
        execv(argv[0], argv);
        _exit(127);
    }
    int status = pid < 0 ? -1 : wait_for(pid);
    if (services > 0 && kill(services, SIGTERM) == 0)
        waitpid(services, NULL, 0); // ECHILD at once if wait_for already collected it
    // log out ends every process of the session, also those that left wm's tree; what ignores SIGTERM gets SIGKILL
    if (login_id > 0)
    {
        RAW3(SYS_LOGIN, SYS_LOGIN_KILL, login_id, SIGTERM);
        sleep(2);
        RAW3(SYS_LOGIN, SYS_LOGIN_KILL, login_id, SIGKILL);
    }
    if (fork() == 0)
    {
        execl("/bin/dash", "sh", "-c", "rm -rf \"$1\"", "sh", run, (char *)NULL);
        _exit(127);
    }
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
    // reboots), before anything else runs; /etc/vsvc/vupdate-confirm confirms it 30 s later
    pid_t vu = fork();
    if (vu == 0)
    {
        execl("/bin/vupdate", "vupdate", "boot", (char *)NULL);
        _exit(127);
    }
    if (vu > 0)
        waitpid(vu, NULL, 0);
    if (access("/run/vinstall.answers", F_OK) == 0) // M61a: the installation disk came with an answer file (kernel.c)
    {
        int install = fork();
        if (install == 0)
        {
            execl("/bin/vinstall", "vinstall", "--answers", "/run/vinstall.answers", (char *)NULL);
            _exit(127);
        }
        int status = wait_for(install);
        sync();
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
            reboot(RB_AUTOBOOT);
        printf("init: the installation failed, see above; this is the live system\n");
    }
    // the services (M53a): the sound server, the clock from the network, confirming a trial boot
    // after an update, ... each a file in /etc/vsvc that vsvc starts and keeps running
    if (fork() == 0)
    {
        execl("/bin/vsvc", "vsvc", (char *)NULL);
        _exit(127);
    }

    int screen = open("/dev/fb0", O_RDONLY | O_CLOEXEC); // M51a: a server without one: the login is on the serial line
    int text = text_mode() || screen < 0;
    if (screen >= 0)
        close(screen);
    int live = access("/usr/lib/vel-boot/boot/kernel", F_OK) == 0; // M61a: from the installation disk, straight to the desktop
    for (;;)
    {
        if (text)
        {
            text_login();
            continue;
        }
        char user[64] = "user";
        int status = live ? 0 : greeter(user, sizeof(user));
        live = 0; // after logging out, the greeter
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
