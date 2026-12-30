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
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>
#include "seat.h"
#include "wm.h"

static void session_gone(pid_t p, int status);

static int wait_for(int pid)
{
    int status = 0, p;
    while ((p = wait(&status)) != pid && p > 0)
        session_gone(p, status); // or an adopted orphan: nothing to do but collect it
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


// ---- the seat (M55a): whose desktop has the screen and the keyboard ----
// Each session at this machine is a wm with a socket to init ($WM_SEAT). "Switch user" sends 'S': init tells that wm
// to let go ('P', answered with 'p'), takes the devices back and shows the greeter; whoever logs in there gets their
// session back ('R') or a new one. The programs of a session in the background go on.
// shortcut: soundd mixes every session, those in the background too

#define MAX_LOCAL 4

static struct local {
    pid_t wm, services;
    uid_t uid;
    long login;
    int seat;
    int status;  // wm's, once wm is 0
} locals[MAX_LOCAL];

// the screen and the raw input devices are root's (0600) but for the user whose turn it is; a new owner ends what the
// one before still has open (devfs.c). Sound goes through soundd.
static void devices_to(uid_t uid, gid_t gid)
{
    static const char *const devices[] = { "/dev/fb0", "/dev/fbmode", "/dev/fbcursor", "/dev/input" };
    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++)
        chown(devices[i], uid, gid);
}

static void on_child(int sig) { (void)sig; } // only to end the poll below

static struct local *session_start(const struct passwd *pw)
{
    struct local *s = NULL;
    for (int i = 0; i < MAX_LOCAL && s == NULL; i++)
        if (locals[i].login == 0)
            s = &locals[i];
    int pair[2];
    if (s == NULL || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0)
        return NULL;
    *s = (struct local){ .uid = pw->pw_uid, .seat = pair[0], .login = session_open(pw) };
    if (s->login <= 0)
    {
        close(pair[0]), close(pair[1]);
        *s = (struct local){ 0 };
        return NULL;
    }
    s->services = session_services(pw, s->login);
    s->wm = fork();
    if (s->wm == 0)
    {
        char fd[16];
        snprintf(fd, sizeof(fd), "%d", fcntl(pair[1], F_DUPFD, 40)); // above those wm gives its programs
        session_become(pw, s->login);
        setenv("WM_SEAT", fd, 1);
        char *argv[] = { "/bin/wm", "/bin/panel", "+", "/bin/files", "--desktop", "+", "/bin/ime", "+", "/bin/term", NULL };
        execv(argv[0], argv);
        _exit(127);
    }
    close(pair[1]);
    return s;
}

// what is left of a session whose wm ended: log out ends every process of it, also those that left wm's tree
static void session_end(struct local *s)
{
    if (s->services > 0 && kill(s->services, SIGTERM) == 0)
        waitpid(s->services, NULL, 0); // ECHILD at once if it was collected already
    session_signal(s->login, SIGTERM);
    sleep(2);
    session_signal(s->login, SIGKILL);
    session_close(s->uid, s->login);
    close(s->seat);
    *s = (struct local){ 0 };
}

static void session_gone(pid_t p, int status) // a process ended: was it a session's?
{
    for (int i = 0; i < MAX_LOCAL; i++)
    {
        if (locals[i].services == p)
            locals[i].services = 0;
        if (locals[i].wm == p)
            locals[i].wm = 0, locals[i].status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
}

static void collect(void)
{
    int status;
    for (pid_t p; (p = waitpid(-1, &status, WNOHANG)) > 0;)
        session_gone(p, status);
}

// the user's session at the screen until they log out or switch; what wm's exit status asked for (wm.h), 0 for a
// switch, or -1
static int session(struct passwd *pw)
{
    struct local *s = NULL;
    collect();
    for (int i = 0; i < MAX_LOCAL; i++)
        if (locals[i].login > 0 && locals[i].wm == 0) // it ended while it was in the background
            session_end(&locals[i]);
        else if (locals[i].login > 0 && locals[i].uid == pw->pw_uid)
            s = &locals[i];
    signal(SIGCHLD, on_child);
    signal(SIGPIPE, SIG_IGN);
    devices_to(pw->pw_uid, pw->pw_gid);
    if (s != NULL)
        write(s->seat, "R", 1);
    else if ((s = session_start(pw)) == NULL)
    {
        printf("init: no room for another session\n");
        devices_to(0, 0);
        return -1;
    }
    bool leaving = false;
    int result = 0;
    for (;;)
    {
        struct pollfd p = { .fd = s->seat, .events = POLLIN };
        poll(&p, 1, leaving ? 100 : 1000);
        collect();
        if (s->wm <= 0)
        {
            result = s->wm < 0 ? -1 : s->status;
            session_end(s);
            break;
        }
        char what = 0;
        if (!(p.revents & POLLIN) || read(s->seat, &what, 1) != 1)
            continue;
        if (what == 'S' && !leaving)
        {
            write(s->seat, "P", 1);
            leaving = true;
        }
        else if (what == 'p')
            break;
    }
    devices_to(0, 0);
    signal(SIGCHLD, SIG_DFL);
    return result;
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
            // shortcut: Restart in the vel menu does not wait for other users' sessions; the greeter's does ask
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
