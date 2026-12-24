// For desktop programs that need root now and then (Disk utility, the Installer): the program stays the user's, and its
// first privileged command asks for the password (vauth). What answers is the same program as `PROGRAM --helper SOCKET`,
// which is only a root shell with the socket as its input and output; it ends with the program.
#pragma once
#include <errno.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <velos/vui.h>
#include <velos/wm.h>

typedef void (*admin_done)(int status, const char *output, void *ctx); // status -1: no permission
struct admin_job { char *script; admin_done done; void *ctx; struct admin_job *next; };

static struct {
    vui_window *win;
    const char *program;    // "/bin/disks"
    void (*progress)(const char *line); // each line as it comes, if set
    int listener, fd;
    char dir[40];
    struct admin_job *first;
    char *out;
    size_t len, cap, line;
} admin = { .listener = -1, .fd = -1 };

static void admin_finish(int status)
{
    struct admin_job *j = admin.first;
    if (j == NULL)
        return;
    admin.first = j->next;
    if (admin.out != NULL)
        admin.out[admin.len] = '\0';
    char *out = admin.out;
    admin.out = NULL;
    admin.len = admin.cap = admin.line = 0;
    if (admin.first != NULL && admin.fd >= 0)
        write(admin.fd, admin.first->script, strlen(admin.first->script));
    if (j->done)
        j->done(status, out ? out : "", j->ctx);
    free(out);
    free(j->script);
    free(j);
}

static void admin_unlisten(void)
{
    char path[64];
    if (admin.listener < 0)
        return;
    vui_unwatch_fd(admin.win, admin.listener);
    close(admin.listener);
    admin.listener = -1;
    snprintf(path, sizeof(path), "%s/s", admin.dir);
    unlink(path);
    rmdir(admin.dir);
}

static void admin_read(vui_window *win, int fd, void *ctx)
{
    (void)ctx;
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n <= 0)
    {
        vui_unwatch_fd(win, fd);
        close(fd);
        admin.fd = -1;
        while (admin.first != NULL)
            admin_finish(-1);
        return;
    }
    for (ssize_t i = 0; i < n; i++)
    {
        if (admin.len + 2 > admin.cap)
            admin.out = realloc(admin.out, admin.cap = admin.cap * 2 + 256);
        if (admin.out == NULL)
            abort();
        admin.out[admin.len++] = buf[i];
        if (buf[i] != '\n')
            continue;
        char *line = admin.out + admin.line;
        admin.out[admin.len - 1] = '\0';
        if (line[0] == '\1')
        {
            int status = atoi(line + 1);
            admin.len = admin.line;
            admin_finish(status);
            continue;
        }
        if (admin.progress)
            admin.progress(line);
        admin.out[admin.len - 1] = '\n';
        admin.line = admin.len;
    }
}

static void admin_accept(vui_window *win, int fd, void *ctx)
{
    (void)ctx;
    admin.fd = accept(fd, NULL, NULL);
    admin_unlisten();
    if (admin.fd < 0)
        return;
    fcntl(admin.fd, F_SETFD, FD_CLOEXEC);
    vui_watch_fd(win, admin.fd, admin_read, NULL);
    if (admin.first != NULL)
        write(admin.fd, admin.first->script, strlen(admin.first->script));
}

// text in single quotes for the shell; the caller frees it
static char *admin_quote(const char *text)
{
    char *out = malloc(strlen(text) * 4 + 3), *p = out;
    if (out == NULL)
        abort();
    *p++ = '\'';
    for (; *text; text++)
        if (*text == '\'')
            memcpy(p, "'\\''", 4), p += 4;
        else
            *p++ = *text;
    memcpy(p, "'", 2);
    return out;
}

// runs shell commands as root after those asked for before; done gets the exit status and all they printed
static void admin_run(admin_done done, void *ctx, const char *format, ...)
{
    va_list ap;
    char *text = NULL;
    va_start(ap, format);
    int n = vasprintf(&text, format, ap);
    va_end(ap);
    struct admin_job *j = calloc(1, sizeof(*j)), **p = &admin.first;
    if (n < 0 || j == NULL || asprintf(&j->script, "{ %s\n} 2>&1 </dev/null; printf '\\001%%d\\n' $?\n", text) < 0)
        abort();
    free(text);
    j->done = done;
    j->ctx = ctx;
    if (admin.fd < 0 && admin.first != NULL) // the password was asked for and not given: those are off
        while (admin.first != NULL)
            admin_finish(-1);
    while (*p)
        p = &(*p)->next;
    *p = j;
    if (admin.fd >= 0)
    {
        if (admin.first == j)
            write(admin.fd, j->script, strlen(j->script));
        return;
    }
    admin_unlisten();
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    strcpy(admin.dir, "/tmp/adminXXXXXX");
    char command[128];
    if (mkdtemp(admin.dir) == NULL || (admin.listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
        return admin_finish(-1);
    snprintf(a.sun_path, sizeof(a.sun_path), "%s/s", admin.dir);
    if (bind(admin.listener, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(admin.listener, 1) < 0)
        return admin_finish(-1);
    vui_watch_fd(admin.win, admin.listener, admin_accept, NULL);
    snprintf(command, sizeof(command), "vauth %s --helper %s", admin.program, a.sun_path);
    wm_spawn(command);
}

// at the start of main: does not return in the helper
static void admin_helper(int argc, char **argv)
{
    if (argc != 3 || strcmp(argv[1], "--helper") != 0)
        return;
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", argv[2]);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (getuid() != 0 || fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0)
        exit(1);
    for (int i = 0; i < 3; i++)
        dup2(fd, i);
    close(fd);
    umask(022);
    setenv("PATH", "/bin:/usr/bin", 1);
    execl("/usr/bin/dash", "dash", (char *)NULL);
    exit(127);
}
