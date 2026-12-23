// vsvc (M53a): the service manager. `vsvc` runs the services in /etc/vsvc (`vsvc --user`: the
// user's, in ~/.config/vsvc); `vsvc start|stop|restart|status [NAME]` asks the running one,
// `vsvc log NAME` prints a service's log. (/etc/services is the port-name file libc reads, so the
// directory is /etc/vsvc.)
//
// A service is a file of key=value lines, named for the service:
//   command=/bin/soundd            what to run (split at spaces; 'single quotes' keep spaces)
//   user=name                      run as that user (system services; default root)
//   after=a b                      start once these are running (or, for oneshots, done)
//   restart=always|on-failure|no   default on-failure; back-off doubles from 1 s to 60 s
//   type=oneshot                   runs to its end once (a boot step); what waits for it waits for that
//   delay=30                       seconds to wait before the first start
//   env=KEY=value                  (as many as wanted)
//   socket=/path or socket=tcp:N   vsvc listens; the service starts at the first connection with
//                                  the listening socket as fd 3 (LISTEN_FDS=1), and gets it back after
//   listen=tcp/22 udp/53           ports the firewall (M56) opens while the service runs or listens (system services)
//   every=6h / at=03:00            a timer: runs the command then (s, m, h, d); one missed while the
//                                  machine was off runs at the next start
//   files=N, processes=N, memory=N     limits (setrlimit); memory in MiB, of each of its processes
//   sandbox=no-new-privs|no-network   no_new_privs, or that and a filter refusing sockets (M38a)
// A file named NAME.off is switched off (M53b): vsvc watches the directory, so a file that appears starts and one
// removed or renamed away stops.
// Output goes to <logs>/NAME.log, which moves to NAME.log.1 past 256 KiB.
// The root (config, logs, state, control socket) is /etc/vsvc, /var/log, /var/lib/vsvc and
// /run/vsvc.sock; for --user ~/.config/vsvc and ~/.local/state/vsvc; VSVC_ROOT=dir puts all four
// under dir (services in dir/services), for make test.
#define _DEFAULT_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <time.h>
#include <unistd.h>
#include "raw_syscall.h"

#define MAX_SVC 64
#define LOG_MAX (256 * 1024)

enum state { WAITING, RUNNING, DONE, FAILED, BACKOFF, LISTENING, STOPPED, IDLE };
static const char *const state_names[] = { "waiting", "running", "done", "failed", "restarting", "listening", "stopped", "idle" };
enum restart { R_ON_FAILURE, R_ALWAYS, R_NO };

struct svc {
    char name[64];
    char *argv[32];
    char *env[16];
    int nenv;
    char user[32];
    char after[8][64];
    int nafter;
    enum restart restart;
    long limit[3];                  // files, processes, memory; 0: none
    int oneshot, delay, sandbox;    // sandbox: 1 no_new_privs, 2 and no sockets
    char sockpath[108];
    int tcp_port, listen_fd;
    char listen[64];                // the ports the firewall opens for it
    long every, at;                 // seconds; at: minutes after midnight, -1 if none
    // what is going on
    enum state state;
    pid_t pid;
    time_t started, next_try, next_timer;
    int backoff, restarts;
    int restarting;                 // stopped by `vsvc restart`: starts again once gone
};

static struct svc svcs[MAX_SVC];
static int nsvc;
static char conf_dir[256], log_dir[256], state_dir[256], sock_path[256];
static int user_instance; // vsvc --user, not on VSVC_ROOT

static void set_paths(int user)
{
    const char *root = getenv("VSVC_ROOT"), *home = getenv("HOME");
    if (root != NULL)
    {
        snprintf(conf_dir, sizeof(conf_dir), "%s/services", root);
        snprintf(log_dir, sizeof(log_dir), "%s/log", root);
        snprintf(state_dir, sizeof(state_dir), "%s/state", root);
        snprintf(sock_path, sizeof(sock_path), "%s/vsvc.sock", root);
    }
    else if (user && home != NULL)
    {
        user_instance = 1;
        snprintf(conf_dir, sizeof(conf_dir), "%s/.config/vsvc", home);
        snprintf(log_dir, sizeof(log_dir), "%s/.local/state/vsvc", home);
        snprintf(state_dir, sizeof(state_dir), "%s/.local/state/vsvc", home);
        snprintf(sock_path, sizeof(sock_path), "/tmp/vsvc-%d.sock", (int)getuid());
    }
    else
    {
        strcpy(conf_dir, "/etc/vsvc");
        strcpy(log_dir, "/var/log");
        strcpy(state_dir, "/var/lib/vsvc");
        strcpy(sock_path, "/run/vsvc.sock");
    }
}

// ---- reading service files ----

static long parse_period(const char *v)
{
    char *end;
    long n = strtol(v, &end, 10);
    int unit = *end == 'm' ? 60 : *end == 'h' ? 3600 : *end == 'd' ? 86400 : 1;
    return n > 0 ? n * unit : 0;
}

// splits s at spaces into argv (at most max - 1 words); 'single quotes' keep spaces. The words point into s
static void split(char *s, char **argv, int max)
{
    int n = 0;
    while (*s && n < max - 1)
    {
        while (*s == ' ' || *s == '\t')
            s++;
        if (!*s)
            break;
        char *w = s, *o = s;
        while (*s && *s != ' ' && *s != '\t')
        {
            if (*s == '\'')
            {
                for (s++; *s && *s != '\''; )
                    *o++ = *s++;
                if (*s)
                    s++;
            }
            else
                *o++ = *s++;
        }
        if (*s)
            s++;
        *o = '\0';
        argv[n++] = w;
    }
    argv[n] = NULL;
}

static int load(const char *name)
{
    char path[512], line[512];
    snprintf(path, sizeof(path), "%s/%s", conf_dir, name);
    FILE *f = fopen(path, "r");
    if (f == NULL || nsvc == MAX_SVC)
        return -1;
    struct svc *s = &svcs[nsvc];
    *s = (struct svc){ .listen_fd = -1, .at = -1, .state = WAITING };
    snprintf(s->name, sizeof(s->name), "%s", name);
    while (fgets(line, sizeof(line), f) != NULL)
    {
        line[strcspn(line, "\n")] = '\0';
        char *eq = strchr(line, '=');
        if (line[0] == '#' || eq == NULL)
            continue;
        *eq = '\0';
        const char *k = line;
        char *v = eq + 1;
        if (strcmp(k, "command") == 0)
            split(strdup(v), s->argv, 32);
        else if (strcmp(k, "user") == 0)
            snprintf(s->user, sizeof(s->user), "%s", v);
        else if (strcmp(k, "after") == 0)
        {
            char *words[9];
            split(strdup(v), words, 9);
            for (s->nafter = 0; words[s->nafter] != NULL; s->nafter++)
                snprintf(s->after[s->nafter], 64, "%s", words[s->nafter]);
        }
        else if (strcmp(k, "restart") == 0)
            s->restart = strcmp(v, "always") == 0 ? R_ALWAYS : strcmp(v, "no") == 0 ? R_NO : R_ON_FAILURE;
        else if (strcmp(k, "type") == 0)
            s->oneshot = strcmp(v, "oneshot") == 0;
        else if (strcmp(k, "delay") == 0)
            s->delay = atoi(v);
        else if (strcmp(k, "env") == 0 && s->nenv < 15)
            s->env[s->nenv++] = strdup(v);
        else if (strcmp(k, "socket") == 0 && strncmp(v, "tcp:", 4) == 0)
            s->tcp_port = atoi(v + 4);
        else if (strcmp(k, "socket") == 0)
            snprintf(s->sockpath, sizeof(s->sockpath), "%s", v);
        else if (strcmp(k, "listen") == 0)
            snprintf(s->listen, sizeof(s->listen), "%s", v);
        else if (strcmp(k, "every") == 0)
            s->every = parse_period(v);
        else if (strcmp(k, "at") == 0 && strlen(v) == 5 && v[2] == ':')
            s->at = atoi(v) * 60 + atoi(v + 3);
        else if (strcmp(k, "files") == 0)
            s->limit[0] = atol(v);
        else if (strcmp(k, "processes") == 0)
            s->limit[1] = atol(v);
        else if (strcmp(k, "memory") == 0)
            s->limit[2] = atol(v);
        else if (strcmp(k, "sandbox") == 0)
            s->sandbox = strcmp(v, "no-network") == 0 ? 2 : strcmp(v, "no-new-privs") == 0 ? 1 : 0;
        else
            fprintf(stderr, "vsvc: %s: unknown key %s\n", name, k);
    }
    fclose(f);
    if (s->argv[0] == NULL)
    {
        fprintf(stderr, "vsvc: %s: no command\n", name);
        return -1;
    }
    nsvc++;
    return 0;
}

static struct svc *find(const char *name)
{
    for (int i = 0; i < nsvc; i++)
        if (strcmp(svcs[i].name, name) == 0)
            return &svcs[i];
    return NULL;
}

// ---- timers ----

static time_t last_run(struct svc *s)
{
    char path[512], buf[32] = { 0 };
    snprintf(path, sizeof(path), "%s/%s.last", state_dir, s->name);
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return 0;
    fgets(buf, sizeof(buf), f);
    fclose(f);
    return (time_t)atoll(buf);
}

static void record_run(struct svc *s, time_t t)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.last", state_dir, s->name);
    FILE *f = fopen(path, "w");
    if (f != NULL)
    {
        fprintf(f, "%lld\n", (long long)t);
        fclose(f);
    }
}

// when a timer service runs next, after the run at last (0: never ran)
static time_t next_due(struct svc *s, time_t last, time_t now)
{
    if (s->every > 0)
        return last == 0 ? now : last + s->every;
    struct tm tm;
    time_t base = last != 0 ? last : now;
    localtime_r(&base, &tm);
    tm.tm_hour = (int)(s->at / 60);
    tm.tm_min = (int)(s->at % 60);
    tm.tm_sec = 0;
    time_t t = mktime(&tm);
    if (last != 0 ? t <= last : t < now)
        t += 86400; // shortcut: a day is 86400 s, so at= drifts by an hour across a DST change
    return t;
}

static int is_timer(struct svc *s) { return s->every > 0 || s->at >= 0; }

// ---- starting and stopping ----

static void open_log(struct svc *s)
{
    char path[512], old[520];
    snprintf(path, sizeof(path), "%s/%s.log", log_dir, s->name);
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > LOG_MAX)
    {
        snprintf(old, sizeof(old), "%s.1", path);
        rename(path, old);
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0)
    {
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        close(fd);
    }
}

static void sandbox(int level)
{
    if (level >= 1)
        RAW0(SYS_NO_NEW_PRIVS);
    if (level >= 2)
    {
        struct sys_filter f = { .action = SYS_FILTER_EPERM, .allow = { ~0ull, ~0ull } };
        static const int no[] = { SYS_SOCKET, SYS_CONNECT, SYS_BIND, SYS_LISTEN, SYS_ACCEPT, SYS_ACCEPT4, SYS_SOCKETPAIR };
        for (size_t i = 0; i < sizeof(no) / sizeof(no[0]); i++)
            f.allow[no[i] / 64] &= ~(1ull << (no[i] % 64));
        RAW1(SYS_FILTER, &f);
    }
}

static void start(struct svc *s, time_t now)
{
    pid_t pid = fork();
    if (pid == 0)
    {
        open_log(s);
        int null = open("/dev/null", O_RDONLY);
        dup2(null, STDIN_FILENO);
        if (s->listen_fd >= 0)
        {
            if (s->listen_fd == 3)
                fcntl(3, F_SETFD, 0); // dup2 onto itself would keep close-on-exec
            else
                dup2(s->listen_fd, 3);
            setenv("LISTEN_FDS", "1", 1);
        }
        for (int fd = 4; fd < 64; fd++)
            close(fd);
        for (int i = 0; i < s->nenv; i++)
            putenv(s->env[i]);
        for (int i = 0; i < 3; i++)
        {
            rlim_t n = i == 2 ? (rlim_t)s->limit[i] << 20 : (rlim_t)s->limit[i];
            if (n && setrlimit((int[]){ RLIMIT_NOFILE, RLIMIT_NPROC, RLIMIT_AS }[i], &(struct rlimit){ n, n }) < 0)
            {
                fprintf(stderr, "vsvc: %s: a limit was refused: %s\n", s->name, strerror(errno));
                _exit(126);
            }
        }
        if (s->user[0] && getuid() == 0)
        {
            struct passwd *pw = getpwnam(s->user);
            if (pw == NULL || setgid(pw->pw_gid) < 0 || initgroups(pw->pw_name, pw->pw_gid) < 0 || setuid(pw->pw_uid) < 0)
            {
                fprintf(stderr, "vsvc: %s: cannot become %s\n", s->name, s->user);
                _exit(126);
            }
            setenv("HOME", pw->pw_dir, 1);
            setenv("USER", pw->pw_name, 1);
        }
        sandbox(s->sandbox);
        execv(s->argv[0], s->argv);
        fprintf(stderr, "vsvc: %s: cannot run %s\n", s->name, s->argv[0]);
        _exit(127);
    }
    if (pid < 0)
    {
        s->state = BACKOFF;
        s->next_try = now + 1;
        return;
    }
    s->pid = pid;
    s->started = now;
    s->state = RUNNING;
}

// listening on its socket, for socket activation; 0 or -1
static int listen_on(struct svc *s)
{
    int fd;
    if (s->tcp_port > 0)
    {
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)s->tcp_port) };
        fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 16) < 0)
            return -1;
    }
    else
    {
        struct sockaddr_un a = { .sun_family = AF_UNIX };
        snprintf(a.sun_path, sizeof(a.sun_path), "%s", s->sockpath);
        unlink(s->sockpath);
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 16) < 0)
            return -1;
        chmod(s->sockpath, 0666);
    }
    s->listen_fd = fd;
    return 0;
}

// whether everything s comes after is up
static int ready(struct svc *s)
{
    for (int i = 0; i < s->nafter; i++)
    {
        struct svc *d = find(s->after[i]);
        if (d == NULL)
            continue; // not installed: nothing to wait for
        if (d->oneshot ? d->state != DONE : d->state != RUNNING && d->state != LISTENING && d->state != IDLE)
            return 0;
    }
    return 1;
}

// the state a service goes to when it is not running: listening, a timer waiting, or waiting to start
static void rest(struct svc *s, time_t now)
{
    if (s->listen_fd >= 0)
        s->state = LISTENING;
    else if (is_timer(s))
    {
        s->state = IDLE;
        s->next_timer = next_due(s, last_run(s), now);
    }
}

static void exited(struct svc *s, int status, time_t now)
{
    int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    s->pid = 0;
    if (s->state == STOPPED && s->restarting) // `vsvc restart`: the stop is done, start it again
    {
        s->restarting = 0;
        s->backoff = 0;
        start(s, now);
        return;
    }
    if (s->state == STOPPED)
        return;
    if (s->oneshot && ok)
    {
        s->state = DONE;
        return;
    }
    if (s->listen_fd >= 0 || is_timer(s))
    {
        rest(s, now); // it did its job: the socket or the timer starts it next time
        return;
    }
    if (s->restart == R_NO || (s->restart == R_ON_FAILURE && ok) || s->oneshot)
    {
        s->state = ok ? DONE : FAILED;
        return;
    }
    if (now - s->started >= 30)
        s->backoff = 0; // it ran a while: start over with a short wait
    s->backoff = s->backoff == 0 ? 1 : s->backoff * 2 > 60 ? 60 : s->backoff * 2;
    s->state = BACKOFF;
    s->next_try = now + s->backoff;
    s->restarts++;
}

// Tells the firewall the ports of every service that is up, when that changed: ports follow services, and a service that
// stops, fails or is switched off takes its ports with it
static void open_ports(void)
{
    static char last[1024];
    char line[1024] = "services";
    if (user_instance || getuid() != 0 || getenv("VSVC_ROOT") != NULL)
        return;
    for (int i = 0; i < nsvc; i++)
        if (svcs[i].listen[0] && (svcs[i].state == RUNNING || svcs[i].state == LISTENING || svcs[i].state == BACKOFF)
            && strlen(line) + strlen(svcs[i].listen) + 2 < sizeof(line))
            strcat(strcat(line, " "), svcs[i].listen);
    if (strcmp(line, last) == 0)
        return;
    strcpy(last, line);
    int fd = open("/proc/net/firewall", O_WRONLY | O_CLOEXEC);
    if (fd < 0 || write(fd, line, strlen(line)) < 0)
        fprintf(stderr, "vsvc: the firewall refused: %s: %s\n", line, strerror(errno));
    if (fd >= 0)
        close(fd);
}

// ---- the control socket ----

static void reply(int c, const char *cmd, const char *name, time_t now)
{
    char out[4096];
    size_t len = 0;
    struct svc *s = name[0] ? find(name) : NULL;
    if (strcmp(cmd, "status") == 0)
    {
        for (int i = 0; i < nsvc && len < sizeof(out) - 128; i++)
            if (s == NULL || s == &svcs[i])
                len += snprintf(out + len, sizeof(out) - len, "%-16s %-10s pid %-6d restarts %d\n", svcs[i].name,
                                state_names[svcs[i].state], (int)svcs[i].pid, svcs[i].restarts);
    }
    else if (s == NULL)
        len = snprintf(out, sizeof(out), "vsvc: no service %s\n", name);
    else if (strcmp(cmd, "stop") == 0 || strcmp(cmd, "restart") == 0)
    {
        s->state = STOPPED;
        if (s->pid > 0)
        {
            kill(s->pid, SIGTERM);
            s->restarting = strcmp(cmd, "restart") == 0; // starts once the old one is gone
        }
        else if (strcmp(cmd, "restart") == 0)
            start(s, now);
        len = snprintf(out, sizeof(out), "%s: %s\n", s->name, cmd);
    }
    else if (strcmp(cmd, "start") == 0)
    {
        if (s->pid == 0)
        {
            s->backoff = 0;
            start(s, now);
        }
        len = snprintf(out, sizeof(out), "%s: %s\n", s->name, state_names[s->state]);
    }
    else
        len = snprintf(out, sizeof(out), "vsvc: unknown command %s\n", cmd);
    write(c, out, len);
}

static void serve(int ctl, time_t now)
{
    int c = accept(ctl, NULL, NULL);
    if (c < 0)
        return;
    char buf[128] = { 0 }, cmd[16] = { 0 }, name[64] = { 0 };
    struct pollfd p = { c, POLLIN, 0 };
    if (poll(&p, 1, 1000) == 1 && read(c, buf, sizeof(buf) - 1) > 0)
    {
        sscanf(buf, "%15s %63s", cmd, name);
        reply(c, cmd, name, now);
    }
    close(c);
}

static void mkdir_p(const char *path)
{
    char p[256];
    snprintf(p, sizeof(p), "%s", path);
    for (char *c = p + 1; *c; c++)
        if (*c == '/')
        {
            *c = '\0';
            mkdir(p, 0755);
            *c = '/';
        }
    mkdir(p, 0755);
}

// M53b: a name a service may have: not hidden, not switched off
static int service_name(const char *name)
{
    size_t len = strlen(name);
    return name[0] != '.' && !(len > 4 && strcmp(name + len - 4, ".off") == 0);
}

// M53b: the directory changed: a new service file starts, a removed one stops
// shortcut: a service file that is edited in place keeps its old settings until vsvc restarts
static void services_changed(int fd)
{
    char buf[4096] __attribute__((aligned(8)));
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0)
        for (char *p = buf; p < buf + n;)
        {
            struct inotify_event *e = (struct inotify_event *)p;
            p += sizeof(*e) + e->len;
            if (e->len == 0 || !service_name(e->name))
                continue;
            struct svc *s = find(e->name);
            if (e->mask & (IN_CLOSE_WRITE | IN_MOVED_TO))
            {
                if (s == NULL && load(e->name) == 0)
                    s = &svcs[nsvc - 1];
                if (s != NULL && s->state == STOPPED)
                {
                    s->state = WAITING;
                    s->backoff = 0;
                }
            }
            else if (s != NULL && (e->mask & (IN_DELETE | IN_MOVED_FROM)))
            {
                s->state = STOPPED;
                if (s->pid > 0)
                    kill(s->pid, SIGTERM);
            }
        }
}

static volatile sig_atomic_t quitting;
static void on_term(int sig) { (void)sig; quitting = 1; }

// M53d: a user's first session gets the services every user has (/usr/share/vsvc/user), which they may remove
static void copy_defaults(void)
{
    DIR *d = opendir("/usr/share/vsvc/user");
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
    {
        char from[512], to[512], buf[4096];
        snprintf(from, sizeof(from), "/usr/share/vsvc/user/%s", e->d_name);
        snprintf(to, sizeof(to), "%s/%s", conf_dir, e->d_name);
        int in = service_name(e->d_name) ? open(from, O_RDONLY) : -1;
        ssize_t n = in >= 0 ? read(in, buf, sizeof(buf)) : -1;
        if (in >= 0)
            close(in);
        int out = n > 0 ? open(to, O_WRONLY | O_CREAT | O_EXCL, 0644) : -1;
        if (out >= 0)
            write(out, buf, n), close(out);
    }
    if (d != NULL)
        closedir(d);
}

static int run_daemon(void)
{
    mkdir_p(log_dir);
    mkdir_p(state_dir);
    struct stat st;
    int first = user_instance && stat(conf_dir, &st) < 0;
    mkdir_p(conf_dir); // a user's may not exist yet, and its watch needs it
    if (first)
        copy_defaults();
    DIR *d = opendir(conf_dir);
    struct dirent *e;
    while (d != NULL && (e = readdir(d)) != NULL)
        if (service_name(e->d_name))
            load(e->d_name);
    if (d != NULL)
        closedir(d);

    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", sock_path);
    unlink(sock_path);
    int ctl = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ctl < 0 || bind(ctl, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(ctl, 8) < 0)
    {
        perror("vsvc: control socket");
        return 1;
    }
    chmod(sock_path, 0600); // only its owner controls it
    int watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watch >= 0 && inotify_add_watch(watch, conf_dir, IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE | IN_MOVED_FROM) < 0)
    {
        close(watch);
        watch = -1;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_term); // the services go with it

    time_t boot = time(NULL);
    for (int i = 0; i < nsvc; i++)
    {
        struct svc *s = &svcs[i];
        if ((s->sockpath[0] || s->tcp_port > 0) && listen_on(s) < 0)
        {
            fprintf(stderr, "vsvc: %s: cannot listen\n", s->name);
            s->state = FAILED;
        }
        else if (s->listen_fd >= 0 || is_timer(s))
        {
            rest(s, boot);
            if (is_timer(s) && s->next_timer < boot + s->delay) // one that is due waits for the delay too
                s->next_timer = boot + s->delay;
        }
        else if (s->delay > 0)
        {
            s->state = BACKOFF;
            s->next_try = boot + s->delay;
        }
    }

    while (!quitting)
    {
        open_ports();
        time_t now = time(NULL);
        int status;
        pid_t pid;
        while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
            for (int i = 0; i < nsvc; i++)
                if (svcs[i].pid == pid)
                    exited(&svcs[i], status, now);

        struct pollfd fds[MAX_SVC + 2]; // the control socket, the listening services, the directory watch
        struct svc *of[MAX_SVC + 1];
        int nfds = 0;
        fds[nfds] = (struct pollfd){ ctl, POLLIN, 0 };
        of[nfds++] = NULL;
        struct pollfd watch_fd = { watch, POLLIN, 0 };
        for (int i = 0; i < nsvc; i++)
        {
            struct svc *s = &svcs[i];
            if ((s->state == WAITING && ready(s)) || (s->state == BACKOFF && now >= s->next_try && s->pid == 0 && ready(s)))
                start(s, now); // in parallel: nothing waits for one to get going but what comes after it
            else if (s->state == IDLE && now >= s->next_timer)
            {
                record_run(s, now);
                start(s, now);
            }
            if (s->state == LISTENING)
            {
                fds[nfds] = (struct pollfd){ s->listen_fd, POLLIN, 0 };
                of[nfds++] = s;
            }
        }
        // shortcut: waits in steps of half a second rather than on SIGCHLD: a service that dies is noticed
        // up to 0.5 s late
        fds[nfds] = watch_fd;
        if (poll(fds, nfds + 1, 500) > 0)
        {
            if (fds[nfds].revents & POLLIN)
                services_changed(watch);
            for (int i = 0; i < nfds; i++)
            {
                if (!(fds[i].revents & POLLIN))
                    continue;
                if (of[i] == NULL)
                    serve(ctl, now);
                else
                    start(of[i], now); // the first connection: it accepts it on fd 3
            }
        }
    }
    for (int i = 0; i < nsvc; i++)
        if (svcs[i].pid > 0)
            kill(svcs[i].pid, SIGTERM);
    unlink(sock_path);
    return 0;
}

static int client(const char *cmd, const char *name)
{
    if (strcmp(cmd, "log") == 0)
    {
        char path[512], buf[4096];
        snprintf(path, sizeof(path), "%s/%s.log", log_dir, name);
        int fd = open(path, O_RDONLY);
        if (fd < 0)
        {
            perror(path);
            return 1;
        }
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0)
            write(STDOUT_FILENO, buf, n);
        close(fd);
        return 0;
    }
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", sock_path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0)
    {
        fprintf(stderr, "vsvc: not running (%s)\n", sock_path);
        return 1;
    }
    char buf[4096];
    int n = snprintf(buf, sizeof(buf), "%s %s\n", cmd, name);
    write(fd, buf, n);
    ssize_t r;
    int failed = 0;
    while ((r = read(fd, buf, sizeof(buf))) > 0)
    {
        failed |= strncmp(buf, "vsvc:", 5) == 0;
        write(STDOUT_FILENO, buf, r);
    }
    close(fd);
    return failed;
}

int main(int argc, char **argv)
{
    int user = argc > 1 && strcmp(argv[1], "--user") == 0;
    if (user)
        argc--, argv++;
    set_paths(user);
    if (argc == 1)
        return run_daemon();
    if (argc > 3 || (argc == 2 && strcmp(argv[1], "status") != 0))
    {
        fprintf(stderr, "usage: vsvc [--user] [start|stop|restart|status|log NAME]\n");
        return 2;
    }
    return client(argv[1], argc == 3 ? argv[2] : "");
}
