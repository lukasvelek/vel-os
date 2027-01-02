// velrun (M54c): starts a bundle's program with the permissions its Info declares (permissions=, space separated), always with
// no_new_privs and its ~/.config/<id> and ~/.cache/<id> made. The panel, the dock and file associations start bundles through it.
//   velrun BUNDLE.app [ARGS...]
//   network  without it there are no IPv4 and IPv6 sockets
//   files    without it the person's files, other programs' temporary files and the services in /run aren't there for the app: only
//            its own folders, the files it was started with, and those the person picks. For these a second velrun stays outside: the
//            app's file dialog (vui/files.h) is shown by it, and the file handed in
// shortcut: a file dropped on such an app, and one a dialog's file refers to, stay closed; and an app can't replace a picked file by
// renaming a new one over it. No microphone or camera permission: sound is there for every app, when a driver for a camera comes
#define _GNU_SOURCE
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <velos/vui.h>
#include <velos/wm.h>
#include "notify.h"
#include "raw_syscall.h"
#include "session.h"
#include "vui/files.h"

static bool declares(const struct vui_bundle *b, const char *word)
{
    char words[sizeof(b->permissions) + 2], w[32];
    snprintf(words, sizeof(words), " %s ", b->permissions);
    snprintf(w, sizeof(w), " %s ", word);
    return strstr(words, w) != NULL;
}

static bool window_of_our_own(void) // as if wm had started this program with it
{
    struct wm_window w;
    if (wm_open_window(&w) < 0)
        return false;
    int fds[] = { w.pixels, w.events, w.requests, w.acks };
    for (int i = 0; i < 4; i++)
        fds[i] = fcntl(fds[i], F_DUPFD, 32);
    for (int i = 0; i < 4; i++)
        dup2(fds[i], WM_FD_PIXELS + i), close(fds[i]);
    return true;
}

// ---- the first start of a downloaded app (velimg marks it) ----

#define ORIGIN "user.xdg.origin.url"

static void open_it(void *ctx) { *(bool *)ctx = true; }

// in a process of its own, before the app's window shows anything. In a terminal the command is the answer
static bool may_open(const struct vui_bundle *a)
{
    char from[256];
    ssize_t n = getxattr(a->path, ORIGIN, from, sizeof(from) - 1);
    if (n <= 0 || getenv("WM_SOCKET") == NULL)
        return true;
    from[n] = '\0';
    pid_t pid = fork();
    if (pid == 0)
    {
        static bool yes;
        char text[512];
        if (!window_of_our_own())
            _exit(1);
        snprintf(text, sizeof(text), _("%s was downloaded from %s. Open it?"), a->name, from);
        vui_window *w = vui_confirm(_("First start"), text, _("Open"), open_it, &yes);
        if (w != NULL)
            vui_run(w);
        _exit(yes ? 0 : 1);
    }
    int st = 1;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
        return false;
    removexattr(a->path, ORIGIN);
    return true;
}

// ---- outside: the file dialogs ----

static struct files_ask ask;
static int answer_to;
static bool answered;

static void answer(int file, const char *path)
{
    struct files_answer a = { .ok = file >= 0 };
    snprintf(a.path, sizeof(a.path), "%s", path);
    struct iovec iov = { .iov_base = &a, .iov_len = sizeof(a) };
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
    memset(&u, 0, sizeof(u));
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
    if (file >= 0)
    {
        msg.msg_control = u.buf, msg.msg_controllen = sizeof(u.buf);
        struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
        h->cmsg_level = SOL_SOCKET, h->cmsg_type = SCM_RIGHTS, h->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(h), &file, sizeof(int));
    }
    sendmsg(answer_to, &msg, 0);
    answered = true;
}

static void picked(const char *path, void *ctx)
{
    (void)ctx;
    int file = strlen(path) >= sizeof(((struct files_answer *)0)->path) ? -1 : open(path, O_RDWR | O_CLOEXEC | (ask.save ? O_CREAT : 0), 0644);
    if (file < 0 && !ask.save && strlen(path) < sizeof(((struct files_answer *)0)->path))
        file = open(path, O_RDONLY | O_CLOEXEC); // may be looked at, not changed
    struct stat st;
    if (file >= 0 && (fstat(file, &st) < 0 || !S_ISREG(st.st_mode))) // never a folder: that would open all in it
        close(file), file = -1;
    answer(file, path);
}

// one dialog, in a process of its own. $VELRUN_PICK answers instead of a person, for make test (the app can't set it: it is outside)
static void dialog(void)
{
    const char *pick = getenv("VELRUN_PICK");
    if (pick != NULL)
        picked(pick, NULL);
    else if (window_of_our_own())
    {
        vui_window *d = vui_file_dialog(ask.title, ask.save, ask.dir[0] ? ask.dir : NULL, ask.filter, picked, NULL);
        if (d != NULL && ask.name[0])
            vui_file_dialog_name(d, ask.name);
        if (d != NULL)
            vui_run(d);
    }
    if (!answered)
        answer(-1, "");
}

static void outside(int s)
{
    for (int fd = 3; fd < 256; fd++) // the app's window among them: wm waits for the end of its pipes
        if (fd != s)
            close(fd);
    if (s != 30)
        dup2(s, 30), close(s);
    fcntl(30, F_SETFD, FD_CLOEXEC);
    signal(SIGINT, SIG_IGN);
    for (size_t have = 0;;)
    {
        ssize_t n = read(30, (char *)&ask + have, sizeof(ask) - have);
        if (n <= 0)
            _exit(0); // the app and all it started are gone
        if ((have += (size_t)n) < sizeof(ask))
            continue;
        have = 0;
        ask.title[sizeof(ask.title) - 1] = ask.dir[sizeof(ask.dir) - 1] = ask.filter[sizeof(ask.filter) - 1] = ask.name[sizeof(ask.name) - 1] = '\0';
        answer_to = 30;
        pid_t pid = fork();
        if (pid == 0)
        {
            dialog();
            _exit(0);
        }
        int st;
        if (pid < 0)
            answer(-1, "");
        else if (waitpid(pid, &st, 0) == pid && !(WIFEXITED(st) && WEXITSTATUS(st) == 0))
            answer(-1, ""); // it crashed
    }
}

// ---- inside ----

static const char *kept(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static const char *kept(const char *fmt, ...)
{
    char *s = NULL;
    va_list ap;
    va_start(ap, fmt);
    if (vasprintf(&s, fmt, ap) < 0)
        exit(126);
    va_end(ap);
    return s;
}

static int close_files(const struct vui_bundle *a, const char *home, char **args)
{
    static struct sys_paths p;
    static const char *const closed[] = { "/home", "/root", "/media", "/mnt", "/tmp", "/run" };
    int uid = (int)getuid();
    for (size_t i = 0; i < sizeof(closed) / sizeof(closed[0]); i++)
        p.path[p.nclosed++] = closed[i];
    char *notices = (char *)kept("%s", notify_path()), *name = strrchr(notices, '/'); // its folder: a panel that starts again makes another socket
    if (name)
        *name = '\0';
    mkdir(notices, 0700); // before any panel
    const char *look[] = { a->path, kept("%s/.config/vel", home), getenv("WM_SOCKET") ? getenv("WM_SOCKET") : "/tmp/sound", "/tmp/sound", notices };
    for (size_t i = 0; i < sizeof(look) / sizeof(look[0]); i++)
        p.path[p.nclosed + p.nread++] = look[i];
    const char *use[] = { kept("%s/.config/%s", home, a->id), kept("%s/.cache/%s", home, a->id), kept("/tmp/clipboard-%d", uid),
                          kept("/tmp/clipboard-image-%d", uid), kept("/tmp/drag-%d", uid) };
    for (size_t i = 0; i < sizeof(use) / sizeof(use[0]); i++)
    {
        // the files in /tmp have to be there to be let through, and to be ours: another user could have put a link to elsewhere there
        int fd = open(use[i], i < 2 ? O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC : O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
        struct stat st;
        if (fd >= 0 && fstat(fd, &st) == 0 && st.st_uid == getuid())
            p.path[p.nclosed + p.nread + p.nopen++] = use[i];
        if (fd >= 0)
            close(fd);
    }
    int files[64], n = 0; // what it was started with: a double click in Files
    for (int i = 0; args[i] != NULL && n < 64; i++)
    {
        struct stat st;
        if (stat(args[i], &st) == 0 && S_ISREG(st.st_mode) && (files[n] = open(args[i], O_RDONLY | O_CLOEXEC)) >= 0)
            n++;
    }
    const char *tmp = kept("%s/.cache/%s/tmp", home, a->id);
    mkdir(tmp, 0700);
    setenv("TMPDIR", tmp, 1);
    setenv("VELAPP", a->path, 1); // libvui finds the app's own texts there
    if (RAW1(SYS_PATHS, &p) < 0)
        return -1;
    for (int i = 0; i < n; i++)
        RAW1(SYS_PATHS_ADD, files[i]), close(files[i]);
    if (chdir(use[0]) < 0 && chdir("/") < 0)
        return -1;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        fprintf(stderr, "usage: velrun BUNDLE.app [ARGS...]\n");
        return 2;
    }
    char want[PATH_MAX], real[PATH_MAX];
    snprintf(want, sizeof(want), "%s", argv[1]);
    size_t len = strlen(want);
    while (len > 1 && want[len - 1] == '/')
        want[--len] = '\0';
    if (realpath(want, real) == NULL)
        return perror(argv[1]), 127;
    static struct vui_bundle b[64];
    int n = vui_bundles(b, 64), found = -1;
    for (int i = 0; i < n; i++)
    {
        char bp[PATH_MAX];
        if (realpath(b[i].path, bp) != NULL && strcmp(bp, real) == 0)
            found = i;
    }
    if (found < 0) // only installed bundles: what /Applications or ~/Applications holds
        return fprintf(stderr, "velrun: %s is not an installed app\n", argv[1]), 127;
    struct vui_bundle *a = &b[found];
    if (!may_open(a))
        return 1;
    const char *home = getenv("HOME");
    // Settings can take a permission back. "vel" is the desktop's own folder in ~/.config, where that is written
    bool network = declares(a, "network") && app_allowed("network", a->id, -1), files = declares(a, "files") && app_allowed("files", a->id, -1);
    bool own = home != NULL && a->id[0] && strchr(a->id, '/') == NULL && a->id[0] != '.' && strcmp(a->id, "vel") != 0;
    if (own)
    {
        char dir[PATH_MAX];
        snprintf(dir, sizeof(dir), "%s/.config", home), mkdir(dir, 0700);
        snprintf(dir, sizeof(dir), "%s/.config/%s", home, a->id), mkdir(dir, 0700);
        snprintf(dir, sizeof(dir), "%s/.cache", home), mkdir(dir, 0700);
        snprintf(dir, sizeof(dir), "%s/.cache/%s", home, a->id), mkdir(dir, 0700);
    }
    else if (!files)
        return fprintf(stderr, "velrun: %s: its Info has no usable id\n", argv[1]), 126;
    int s[2];
    if (!files)
    {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) < 0)
            return perror("velrun"), 126;
        pid_t pid = fork(); // twice: the app has no child it doesn't know of
        if (pid == 0)
        {
            if (fork() == 0)
                close(s[1]), outside(s[0]);
            _exit(0);
        }
        if (pid < 0)
            return perror("velrun"), 126;
        waitpid(pid, NULL, 0);
        close(s[0]);
        char fd[12];
        int up = fcntl(s[1], F_DUPFD, 20); // out of the way of a window's descriptors
        close(s[1]);
        snprintf(fd, sizeof(fd), "%d", up);
        setenv("VEL_FILES", fd, 1);
        wm_send(WM_REQ_CONFINE, 0, NULL); // no window (EBADF): nothing to confine
    }
    RAW0(SYS_NO_NEW_PRIVS);
    if ((!network && RAW1(SYS_UNSHARE, SYS_CLONE_NEWNET) < 0) || (!files && (RAW1(SYS_UNSHARE, SYS_CLONE_NEWPID) < 0 || close_files(a, home, argv + 2) < 0)))
        return fprintf(stderr, "velrun: the permissions can't be set\n"), 126;
    argv[1] = a->exec;
    execv(a->exec, argv + 1);
    perror(a->exec);
    return 127;
}
