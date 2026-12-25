// vcluster (M57a): VEL OS machines that trust each other and take each other's work. There is no daemon: a machine reaches another
// over SSH (M55d), which checks both ends' keys, and the key of the one that calls may only start `vcluster serve` there, as
// the user "cluster". It builds on Linux too, where it uses ssh.
//   vcluster init NAME ADDRESS   (root) this machine's keys and the user "cluster"; prints the line that lets it in elsewhere
//   vcluster invite              that line again
//   vcluster join LINE           (root) lets the machine of LINE in and gives work to it; done on both sides
//   vcluster remove NAME         (root) neither any more
//   vcluster nodes               each node's processors, load, free memory and disk
//   vcluster run [-j N] [-c CPUS] [-m MB] [-n PROGRAM] [-i FILE[=NAME]]... [-o FILE]... [--cache] COMMAND ARG... [-- VALUE...]
//                                runs the command on the least busy node that has room, in an empty folder with the -i files, and
//                                brings the -o files back. With values it is a job for each of them, {} standing for the value.
//                                -n: only where that program is; --cache: the same job with the same files is not run again
// A node that disappears has its jobs run again elsewhere. Files travel once: a node keeps them by their hash.
// shortcut: no search for machines on the network, the line is carried by hand; when mDNS answers for this machine (user/mdns.h)
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "monocypher.h"

#define FILES 256                  // in a job, in and out
#define ARGS 256
#define STORE_MAX (4ULL << 30)     // the files a node keeps
#define LOST 100                   // a child's exit status: the node went away
#define BUSY 101                   // it has no room now
#define NOT_HERE 102               // it lacks the program

static const char *base = "/var/lib/vcluster";

static char *form(const char *f, ...)
{
    char *s = NULL;
    va_list ap;
    va_start(ap, f);
    if (vasprintf(&s, f, ap) < 0)
        abort();
    va_end(ap);
    return s;
}

static int fail(const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    fputs("vcluster: ", stderr);
    vfprintf(stderr, f, ap);
    fputc('\n', stderr);
    va_end(ap);
    return 1;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void hex(const uint8_t *h, char *out)
{
    for (int i = 0; i < 32; i++)
        sprintf(out + 2 * i, "%02x", h[i]);
}

static bool name_ok(const char *s) // of a file in a job: inside its folder
{
    if (s[0] == '\0' || s[0] == '/' || strchr(s, '\n') || strlen(s) >= 1024)
        return false;
    for (const char *p = s; p; p = strchr(p, '/') ? strchr(p, '/') + 1 : NULL)
        if (p[0] == '\0' || p[0] == '/' || strcmp(p, ".") == 0 || strncmp(p, "./", 2) == 0 || strcmp(p, "..") == 0 || strncmp(p, "../", 3) == 0)
            return false;
    return true;
}

static bool parents(char *path) // makes the folders path is in
{
    for (char *p = path + 1; (p = strchr(p, '/')) != NULL; *p++ = '/')
    {
        *p = '\0';
        if (mkdir(path, 0755) < 0 && errno != EEXIST)
            return *p = '/', false;
    }
    return true;
}

static bool hash_file(const char *path, char *out, uint64_t *size)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return false;
    crypto_blake2b_ctx c;
    crypto_blake2b_init(&c, 32);
    static uint8_t buf[65536];
    uint8_t h[32];
    size_t n;
    *size = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        crypto_blake2b_update(&c, buf, n), *size += n;
    bool ok = !ferror(f);
    fclose(f);
    crypto_blake2b_final(&c, h);
    hex(h, out);
    return ok;
}

static bool send_file(FILE *to, const char *path, uint64_t size) // exactly size bytes, or false
{
    FILE *f = fopen(path, "rb");
    static uint8_t buf[65536];
    while (f && size > 0)
    {
        size_t n = fread(buf, 1, size < sizeof(buf) ? size : sizeof(buf), f);
        if (n == 0 || fwrite(buf, 1, n, to) != n)
            break;
        size -= n;
    }
    if (f)
        fclose(f);
    return f != NULL && size == 0;
}

// size bytes to a new file next to path that then takes its place; hash (or NULL) is what they must hash to
static bool take_file(FILE *from, const char *path, uint64_t size, int mode, const char *hash)
{
    char *tmp = form("%s.%d", path, (int)getpid()), got[65];
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    static uint8_t buf[65536];
    uint8_t h[32];
    crypto_blake2b_ctx c;
    crypto_blake2b_init(&c, 32);
    bool ok = fd >= 0;
    while (size > 0) // the stream is read to the end of the file even if it can't be written
    {
        size_t n = fread(buf, 1, size < sizeof(buf) ? size : sizeof(buf), from);
        if (n == 0)
        {
            ok = false;
            break;
        }
        crypto_blake2b_update(&c, buf, n);
        for (size_t at = 0; ok && at < n;)
        {
            ssize_t w = write(fd, buf + at, n - at);
            ok = w > 0;
            at += w > 0 ? (size_t)w : 0;
        }
        size -= n;
    }
    crypto_blake2b_final(&c, h);
    hex(h, got);
    ok = ok && fchmod(fd, (mode_t)mode & 0777) == 0;
    if (fd >= 0)
        ok = close(fd) == 0 && ok;
    ok = ok && (hash == NULL || strcmp(hash, got) == 0) && rename(tmp, path) == 0;
    if (!ok)
        unlink(tmp);
    free(tmp);
    return ok;
}

static bool copy_file(const char *from, const char *to, int mode)
{
    struct stat st;
    FILE *f = fopen(from, "rb");
    bool ok = f && fstat(fileno(f), &st) == 0 && take_file(f, to, (uint64_t)st.st_size, mode, NULL);
    if (f)
        fclose(f);
    return ok;
}

static void remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) < 0)
        return;
    if (!S_ISDIR(st.st_mode))
    {
        unlink(path);
        return;
    }
    chmod(path, 0700);
    DIR *d = opendir(path);
    for (struct dirent *e; d && (e = readdir(d)) != NULL;)
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
        {
            char *p = form("%s/%s", path, e->d_name);
            remove_tree(p);
            free(p);
        }
    if (d)
        closedir(d);
    rmdir(path);
}

static bool on_path(const char *program)
{
    const char *path = getenv("PATH");
    char *copy = strdup(path ? path : "/bin:/usr/bin"), *rest = copy;
    bool found = false;
    for (char *d; !found && strchr(program, '/') == NULL && (d = strsep(&rest, ":")) != NULL;)
    {
        char *p = form("%s/%s", d, program);
        found = access(p, X_OK) == 0;
        free(p);
    }
    free(copy);
    return found;
}

// ---- the node's side: what a machine that was let in may ask ----

static long mem_free_mb(void)
{
    char line[128];
    long free_kb = 0, avail_kb = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof(line), f))
        sscanf(line, "MemFree: %ld", &free_kb), sscanf(line, "MemAvailable: %ld", &avail_kb);
    if (f)
        fclose(f);
    return (avail_kb ? avail_kb : free_kb) / 1024;
}

static int running(void) // processes that want a processor now, this one aside
{
    int n = 0;
    DIR *proc = opendir("/proc");
    for (struct dirent *d; proc && (d = readdir(proc)) != NULL;)
    {
        char *p, line[128];
        FILE *f;
        if (d->d_name[0] < '1' || d->d_name[0] > '9' || atoi(d->d_name) == getpid())
            continue;
        f = fopen(p = form("/proc/%s/status", d->d_name), "r");
        free(p);
        while (f && fgets(line, sizeof(line), f))
            if (strncmp(line, "State:", 6) == 0)
            {
                n += strchr(line, 'R') != NULL;
                break;
            }
        if (f)
            fclose(f);
    }
    if (proc)
        closedir(proc);
    return n;
}

// a file "PID" in jobs/ with its processors for each job that runs here, whoever sent it; the sum of the living ones
static int taken(int *jobs)
{
    int sum = 0;
    DIR *d = opendir("running");
    *jobs = 0;
    for (struct dirent *e; d && (e = readdir(d)) != NULL;)
    {
        int pid = atoi(e->d_name), cpus = 0;
        char *p = form("running/%s", e->d_name);
        FILE *f;
        if (pid > 0 && kill(pid, 0) < 0 && errno == ESRCH)
            unlink(p);
        else if (pid > 0 && (f = fopen(p, "r")) != NULL)
        {
            if (fscanf(f, "%d", &cpus) == 1)
                sum += cpus, ++*jobs;
            fclose(f);
        }
        free(p);
    }
    if (d)
        closedir(d);
    return sum;
}

static void trim_store(void)
{
    unsigned long long total = 0;
    for (int round = 0; round < 2; round++) // counts; and if that is too much, drops what no job took for an hour
    {
        DIR *d = opendir("store");
        for (struct dirent *e; d && (e = readdir(d)) != NULL;)
        {
            char *p = form("store/%s", e->d_name);
            struct stat st;
            if (stat(p, &st) == 0 && S_ISREG(st.st_mode))
            {
                if (round == 0)
                    total += (unsigned long long)st.st_size;
                else if (time(NULL) - st.st_mtime > 3600)
                    unlink(p);
            }
            free(p);
        }
        if (d)
            closedir(d);
        if (total <= STORE_MAX)
            return;
    }
}

struct file { char name[1024], hash[65]; int mode; uint64_t size; };

static int serve_job(char *line)
{
    int cpus, mem, nin, nout, narg, jobs, ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
    char program[128] = "";
    if (sscanf(line, "job %d %d %d %d %d %127s", &cpus, &mem, &nin, &nout, &narg, program) < 5 || cpus < 1 || mem < 0 || nin < 0 || nin > FILES
        || nout < 0 || nout > FILES || narg < 1 || narg > ARGS)
        return puts("bad request"), 1;
    static struct file in[FILES], out[FILES];
    static char *args[ARGS + 1];
    char text[1200];
    for (int i = 0; i < nin; i++)
        if (!fgets(text, sizeof(text), stdin) || sscanf(text, "in %64[0-9a-f] %o %" SCNu64 " %1023[^\n]", in[i].hash, (unsigned *)&in[i].mode, &in[i].size, in[i].name) != 4
            || strlen(in[i].hash) != 64 || !name_ok(in[i].name))
            return puts("bad file name"), 1;
    for (int i = 0; i < nout; i++)
        if (!fgets(text, sizeof(text), stdin) || sscanf(text, "out %1023[^\n]", out[i].name) != 1 || !name_ok(out[i].name))
            return puts("bad file name"), 1;
    for (int i = 0; i < narg; i++)
    {
        unsigned len;
        if (!fgets(text, sizeof(text), stdin) || sscanf(text, "arg %u", &len) != 1 || len > 1 << 20 || (args[i] = calloc(1, len + 1)) == NULL
            || fread(args[i], 1, len, stdin) != len || fgetc(stdin) != '\n')
            return puts("bad argument"), 1;
    }
    if (program[0] && !on_path(program))
        return puts("lacks"), 0;

    // room for it?
    int lock = open("lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    flock(lock, LOCK_EX);
    int used = taken(&jobs);
    if ((used > 0 && used + cpus > ncpu) || mem > mem_free_mb())
        return puts("busy"), 0;
    char *mine = form("running/%d", (int)getpid()), *dir = form("jobs/%d", (int)getpid());
    FILE *f = fopen(mine, "w");
    if (f)
        fprintf(f, "%d\n", cpus), fclose(f);
    close(lock);
    remove_tree(dir);
    int status = 1;
    if (mkdir(dir, 0700) < 0)
    {
        printf("bad node: %s\n", strerror(errno));
        goto end;
    }

    // the files it lacks
    bool need[FILES];
    fputs("need", stdout);
    for (int i = 0; i < nin; i++)
    {
        char *kept = form("store/%s", in[i].hash);
        need[i] = access(kept, F_OK) < 0;
        for (int k = 0; k < i && need[i]; k++)
            need[i] = strcmp(in[k].hash, in[i].hash) != 0;
        if (need[i])
            printf(" %d", i);
        else
            utimensat(AT_FDCWD, kept, NULL, 0); // used now: trim_store keeps it
        free(kept);
    }
    putchar('\n');
    fflush(stdout);
    for (int i = 0; i < nin; i++)
    {
        char *kept = form("store/%s", in[i].hash);
        if (need[i] && !take_file(stdin, kept, in[i].size, 0400, in[i].hash))
        {
            puts("bad node: a file did not arrive whole");
            goto end;
        }
        free(kept);
    }
    for (int i = 0; i < nin; i++)
    {
        char *kept = form("store/%s", in[i].hash), *to = form("%s/%s", dir, in[i].name);
        bool ok = parents(to) && copy_file(kept, to, in[i].mode);
        free(kept), free(to);
        if (!ok)
        {
            printf("bad node: %s: %s\n", in[i].name, strerror(errno));
            goto end;
        }
    }

    char *log = form("%s.log", dir);
    int logfd = open(log, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0)
    {
        setsid();
        struct rlimit limit = { (rlim_t)mem << 20, (rlim_t)mem << 20 };
        if (mem > 0)
            setrlimit(RLIMIT_AS, &limit);
        dup2(open("/dev/null", O_RDONLY), 0), dup2(logfd, 1), dup2(logfd, 2);
        char *home = realpath(dir, NULL);
        if (home == NULL || chdir(home) < 0)
            _exit(126);
        clearenv();
        setenv("PATH", "/bin:/usr/bin", 1), setenv("HOME", home, 1), setenv("TMPDIR", home, 1), setenv("SOURCE_DATE_EPOCH", "1", 1);
        execvp(args[0], args);
        fprintf(stderr, "%s: %s\n", args[0], strerror(errno));
        _exit(127);
    }
    int st = 0;
    for (;;)
    {
        if (pid < 0 || waitpid(pid, &st, WNOHANG) == pid)
            break;
        struct pollfd p = { .fd = 0, .events = POLLIN };
        if (poll(&p, 1, 50) > 0) // nothing more is sent: the one who asked is gone
        {
            kill(-pid, SIGKILL);
            waitpid(pid, &st, 0);
            goto end;
        }
    }
    if (pid > 0)
        kill(-pid, SIGKILL); // what it left running
    struct stat s = { 0 };
    fstat(logfd, &s);
    printf("done %d %llu\n", pid < 0 ? 126 : WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st), (unsigned long long)s.st_size);
    send_file(stdout, log, (uint64_t)s.st_size);
    unlink(log);
    for (int i = 0; i < nout; i++)
    {
        char *p = form("%s/%s", dir, out[i].name);
        if (lstat(p, &s) == 0 && S_ISREG(s.st_mode))
            printf("file %d %o %llu\n", i, (unsigned)s.st_mode & 0777, (unsigned long long)s.st_size), send_file(stdout, p, (uint64_t)s.st_size);
        free(p);
    }
    puts("end");
    status = 0;
end:
    fflush(stdout);
    remove_tree(dir);
    unlink(mine);
    trim_store();
    return status;
}

static int serve(void)
{
    const char *home = getenv("HOME");
    char line[512];
    signal(SIGPIPE, SIG_IGN);
    umask(077);
    if (chdir(home ? home : "/") < 0 || (mkdir("store", 0700) < 0 && errno != EEXIST) || (mkdir("jobs", 0700) < 0 && errno != EEXIST)
        || (mkdir("running", 0700) < 0 && errno != EEXIST))
        return puts("bad node: no folder to work in"), 1;
    setvbuf(stdin, NULL, _IONBF, 0); // what comes after the first line may be for another program
    if (!fgets(line, sizeof(line), stdin))
        return 1;
    if (strcmp(line, "store\n") == 0)
        return execl("/bin/vstore", "vstore", "relay", (char *)NULL), 1;
    setvbuf(stdin, NULL, _IOFBF, BUFSIZ);
    if (strcmp(line, "status\n") != 0)
        return serve_job(line);
    struct utsname u;
    struct statvfs disk = { 0 };
    int jobs;
    uname(&u);
    statvfs(".", &disk);
    taken(&jobs);
    printf("node %ld %d %ld %llu %d %s %s %s\n", sysconf(_SC_NPROCESSORS_ONLN), running(), mem_free_mb(),
           (unsigned long long)disk.f_bavail * disk.f_frsize >> 20, jobs, u.sysname, u.release, u.machine);
    return 0;
}

// ---- the side that has work ----

static struct node {
    char name[64], address[256], system[128];
    int cpus, load, jobs, used; // used: processors our own jobs have there
    long mem, disk;
    double wait_until;          // it was full, or away: not asked before
    bool up;
    int asker;                  // the child that asks for its status
    int answer;                 // and where that comes
} nodes[64];
static int nnodes;

static bool nodes_load(void)
{
    char *p = form("%s/nodes", base), line[400];
    FILE *f = fopen(p, "r");
    free(p);
    while (f && nnodes < 64 && fgets(line, sizeof(line), f))
        if (sscanf(line, "%63s %255s", nodes[nnodes].name, nodes[nnodes].address) == 2)
            nnodes++;
    if (f)
        fclose(f);
    return nnodes > 0;
}

// a connection to the node's `vcluster serve`; its process, or -1. $VCLUSTER_SSH, for the tests, is run instead of SSH
static pid_t connect_node(const struct node *n, FILE **to, FILE **from)
{
    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC) < 0 || pipe2(out, O_CLOEXEC) < 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0)
    {
        dup2(in[0], 0), dup2(out[1], 1);
        char *key = form("%s/client/key", base), *who = form("cluster@%s", n->address), *known = form("-oUserKnownHostsFile=%s/client/.ssh/known_hosts", base);
        const char *other = getenv("VCLUSTER_SSH");
        if (other)
            execl("/bin/sh", "sh", "-c", other, "sh", n->name, n->address, (char *)NULL);
        else if (access("/usr/bin/dbclient", X_OK) == 0)
        {
            char *home = form("%s/client", base);
            setenv("HOME", home, 1); // known_hosts is there: a machine that did not join is not talked to
            execl("/usr/bin/dbclient", "dbclient", "-T", "-K", "5", "-o", "BatchMode=yes", "-i", key, who, "serve", (char *)NULL);
        }
        else
            execlp("ssh", "ssh", "-T", "-oBatchMode=yes", "-oStrictHostKeyChecking=yes", "-oServerAliveInterval=5", "-oConnectTimeout=10", "-oIdentitiesOnly=yes", known, "-i", key, who,
                   "serve", (char *)NULL);
        _exit(LOST);
    }
    close(in[0]), close(out[1]);
    *to = fdopen(in[1], "wb"), *from = fdopen(out[0], "rb");
    return pid;
}

static pid_t ssh; // of this process: one that asks for a status, or for one job

static void no_answer(int sig)
{
    (void)sig;
    kill(ssh, SIGTERM);
    _exit(LOST);
}

// The SSH client notices a dead machine only after the login: whoever connects waits this long for the first answer
static void answer_within(unsigned seconds) // 0: it came
{
    signal(SIGALRM, no_answer);
    alarm(seconds);
}

static void ask_status(struct node *n) // in a child: nobody waits for a machine that is off
{
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0)
        return;
    n->asker = fork();
    if (n->asker == 0)
    {
        FILE *to, *from;
        char line[400] = "";
        signal(SIGPIPE, SIG_IGN);
        if ((ssh = connect_node(n, &to, &from)) < 0)
            _exit(1);
        answer_within(20);
        fputs("status\n", to), fflush(to);
        bool ok = fgets(line, sizeof(line), from) && write(fds[1], line, strlen(line)) > 0;
        kill(ssh, SIGTERM);
        _exit(!ok);
    }
    close(fds[1]);
    n->answer = fds[0];
}

static void take_status(struct node *n) // its asker ended
{
    char line[400];
    ssize_t len = read(n->answer, line, sizeof(line) - 1);
    line[len > 0 ? len : 0] = '\0';
    close(n->answer);
    n->asker = 0;
    n->up = sscanf(line, "node %d %d %ld %ld %d %127[^\n]", &n->cpus, &n->load, &n->mem, &n->disk, &n->jobs, n->system) == 6 && n->cpus > 0;
    n->wait_until = n->up ? 0 : now() + 10;
}

// this program's input and output become vstore's (M58b) on that node
static int connect_store(const char *name)
{
    static char buf[65536];
    for (int i = 0; i < nnodes; i++)
    {
        FILE *to, *from;
        if (strcmp(nodes[i].name, name) != 0)
            continue;
        if (connect_node(&nodes[i], &to, &from) < 0)
            return 1;
        fputs("store\n", to), fflush(to);
        struct pollfd p[] = { { 0, POLLIN, 0 }, { fileno(from), POLLIN, 0 } };
        while (poll(p, 2, -1) > 0)
            for (int k = 0; k < 2; k++)
            {
                ssize_t n = p[k].revents != 0 ? read(p[k].fd, buf, sizeof(buf)) : 0;
                if (p[k].revents != 0 && n <= 0)
                    return 0;
                for (ssize_t done = 0, w; done < n; done += w)
                    if ((w = write(k == 0 ? fileno(to) : 1, buf + done, (size_t)(n - done))) <= 0)
                        return 0;
            }
        return 0;
    }
    return fail("%s is not one of the nodes", name);
}

static int show_nodes(void)
{
    int up = 0;
    for (int i = 0; i < nnodes; i++)
        ask_status(&nodes[i]);
    printf("%-16s %-20s %5s %5s %5s %9s %9s  %s\n", "NODE", "ADDRESS", "CPUS", "LOAD", "JOBS", "FREE MEM", "FREE DISK", "SYSTEM");
    for (int i = 0; i < nnodes; i++)
    {
        struct node *n = &nodes[i];
        waitpid(n->asker, NULL, 0);
        take_status(n);
        if (n->up)
            printf("%-16s %-20s %5d %5d %5d %6ld MB %6ld GB  %s\n", n->name, n->address, n->cpus, n->load, n->jobs, n->mem, n->disk / 1024, n->system);
        else
            printf("%-16s %-20s does not answer\n", n->name, n->address);
        up += n->up;
    }
    return up == 0;
}

static struct { int cpus, mem, nin, nout, narg; const char *program, *in[FILES], *out[FILES]; char **args; bool cache; } job;

static char *filled(const char *s, const char *value) // s with {} replaced by value
{
    size_t n = 1, v = value ? strlen(value) : 0;
    for (const char *p = s; *p; p++)
        n += v + 1;
    char *out = malloc(n), *o = out;
    while (*s)
        if (value && s[0] == '{' && s[1] == '}')
            memcpy(o, value, v), o += v, s += 2;
        else
            *o++ = *s++;
    *o = '\0';
    return out;
}

// One job on one node, in a child of its own; what it printed goes to log. Its exit status, or LOST, BUSY, NOT_HERE
static int run_job(const struct node *n, const char *value, const char *log)
{
    static struct file in[FILES];
    static char *local[FILES], *out[FILES], *args[ARGS];
    char line[1200], *cached = NULL, *p;
    crypto_blake2b_ctx c;
    crypto_blake2b_init(&c, 32);
#define ALSO(s) crypto_blake2b_update(&c, (const uint8_t *)(s), strlen(s) + 1)
    for (int i = 0; i < job.nin; i++)
    {
        local[i] = filled(job.in[i], value);
        char *as = strchr(local[i], '=');
        if (as)
            *as++ = '\0';
        struct stat st;
        if (!name_ok(as ? as : local[i]))
            return fail("%s: a job's file needs a name inside its folder: -i FILE=NAME", local[i]);
        snprintf(in[i].name, sizeof(in[i].name), "%s", as ? as : local[i]);
        if (stat(local[i], &st) < 0 || !S_ISREG(st.st_mode) || !hash_file(local[i], in[i].hash, &in[i].size))
            return fail("%s: %s", local[i], S_ISDIR(st.st_mode) ? "a folder" : strerror(errno));
        in[i].mode = st.st_mode & 0777;
        ALSO(in[i].name), ALSO(in[i].hash), ALSO(in[i].mode & 0100 ? "x" : "");
    }
    for (int i = 0; i < job.nout; i++)
    {
        out[i] = filled(job.out[i], value);
        if (!name_ok(out[i]))
            return fail("%s: a result needs a name inside the job's folder", out[i]);
        ALSO("out"), ALSO(out[i]);
    }
    for (int i = 0; i < job.narg; i++)
        args[i] = filled(job.args[i], value), ALSO("arg"), ALSO(args[i]);
    ALSO(n->system);
    if (job.cache)
    {
        uint8_t h[32];
        char key[65];
        crypto_blake2b_final(&c, h);
        hex(h, key);
        const char *home = getenv("HOME");
        cached = form("%s/.cache/vcluster/%s", home ? home : "/tmp", key);
        bool all = true;
        for (int i = 0; i < job.nout && all; i++)
        {
            all = access(p = form("%s/%d", cached, i), F_OK) == 0;
            free(p);
        }
        if (all && copy_file(p = form("%s/log", cached), log, 0600))
        {
            struct stat st;
            for (int i = 0; i < job.nout; i++)
                if (stat(p = form("%s/%d", cached, i), &st) < 0 || !parents(out[i]) || !copy_file(p, out[i], st.st_mode & 0777))
                    return fail("%s: %s", out[i], strerror(errno));
            return 0;
        }
    }

    FILE *to, *from;
    signal(SIGPIPE, SIG_IGN);
    if ((ssh = connect_node(n, &to, &from)) < 0)
        return LOST;
    answer_within(30);
    fprintf(to, "job %d %d %d %d %d %s\n", job.cpus, job.mem, job.nin, job.nout, job.narg, job.program ? job.program : "");
    for (int i = 0; i < job.nin; i++)
        fprintf(to, "in %s %o %" PRIu64 " %s\n", in[i].hash, (unsigned)in[i].mode, in[i].size, in[i].name);
    for (int i = 0; i < job.nout; i++)
        fprintf(to, "out %s\n", out[i]);
    for (int i = 0; i < job.narg; i++)
        fprintf(to, "arg %zu\n%s\n", strlen(args[i]), args[i]);
    fflush(to);
    if (!fgets(line, sizeof(line), from))
        return LOST;
    answer_within(0);
    if (strcmp(line, "busy\n") == 0)
        return BUSY;
    if (strcmp(line, "lacks\n") == 0)
        return NOT_HERE;
    if (strncmp(line, "need", 4) != 0)
        return line[strcspn(line, "\n")] = '\0', fail("%s: %s", n->name, line);
    for (char *at = line + 4, *end;; at = end)
    {
        long i = strtol(at, &end, 10);
        if (end == at)
            break;
        if (i < 0 || i >= job.nin || !send_file(to, local[i], in[i].size))
            return LOST; // or the file changed since it was hashed: then the next try has it right
    }
    fflush(to);

    int status;
    unsigned mode;
    unsigned long long size;
    if (!fgets(line, sizeof(line), from))
        return LOST;
    if (sscanf(line, "done %d %llu", &status, &size) != 2)
        return line[strcspn(line, "\n")] = '\0', fail("%s: %s", n->name, line);
    if (!take_file(from, log, size, 0600, NULL))
        return LOST;
    bool have[FILES] = { false };
    for (int i; fgets(line, sizeof(line), from) && sscanf(line, "file %d %o %llu", &i, &mode, &size) == 3;)
    {
        if (i < 0 || i >= job.nout || !parents(out[i]) || !take_file(from, out[i], size, (int)mode, NULL))
            return LOST;
        have[i] = true;
    }
    if (strcmp(line, "end\n") != 0)
        return LOST;
    for (int i = 0; i < job.nout; i++)
        if (!have[i] && status == 0)
            status = fail("%s: the job did not make it", out[i]);
    if (cached && status == 0 && parents(p = form("%s/log", cached)) && copy_file(log, p, 0600))
        for (int i = 0; i < job.nout; i++)
        {
            struct stat st;
            if (stat(out[i], &st) == 0)
                copy_file(out[i], p = form("%s/%d", cached, i), st.st_mode & 0777);
        }
    return status > 99 ? 99 : status;
}

enum { WAITING, RUNS, DONE };

static int run(int argc, char **argv)
{
    int at = 0, most = 1 << 20, count, failed = 0, left, active = 0;
    job.cpus = 1;
    for (; at < argc && argv[at][0] == '-'; at++)
    {
        const char *o = argv[at];
        if (strcmp(o, "--cache") == 0)
        {
            job.cache = true;
            continue;
        }
        if (o[1] == '\0' || o[2] != '\0' || strchr("jcmnio", o[1]) == NULL || at + 1 >= argc || (o[1] == 'i' && job.nin == FILES) || (o[1] == 'o' && job.nout == FILES))
            return fail("run: %s?", o), 2;
        const char *v = argv[++at];
        switch (o[1])
        {
        case 'j': most = atoi(v); break;
        case 'c': job.cpus = atoi(v); break;
        case 'm': job.mem = atoi(v); break;
        case 'n': job.program = v; break;
        case 'i': job.in[job.nin++] = v; break;
        case 'o': job.out[job.nout++] = v; break;
        }
    }
    job.args = argv + at;
    while (at < argc && strcmp(argv[at], "--") != 0)
        at++;
    job.narg = (int)(argv + at - job.args);
    char **values = at < argc ? argv + at + 1 : NULL;
    count = values ? argc - at - 1 : 1;
    if (job.narg < 1 || job.narg > ARGS || job.cpus < 1 || most < 1 || (job.program && strpbrk(job.program, " \n/")))
        return fail("run [-j N] [-c CPUS] [-m MB] [-n PROGRAM] [-i FILE[=NAME]]... [-o FILE]... [--cache] COMMAND ARG... [-- VALUE...]"), 2;
    struct one { int state, pid, node, lost; unsigned long long not_on; double stuck; } *jobs = calloc((size_t)count + 1, sizeof(*jobs));
    char dir[] = "/tmp/vclusterXXXXXX";
    if (mkdtemp(dir) == NULL)
        return fail("/tmp: %s", strerror(errno));
    left = count;
    double alone = now(); // since when no node is there
    for (int i = 0; i < nnodes; i++)
        ask_status(&nodes[i]);
    while (left > 0)
    {
        bool moved = false, any = false;
        int st, pid;
        while ((pid = waitpid(-1, &st, WNOHANG)) > 0)
        {
            moved = true;
            for (int i = 0; i < nnodes; i++)
                if (nodes[i].asker == pid)
                    take_status(&nodes[i]);
            for (int i = 0; i < count; i++)
            {
                if (jobs[i].state != RUNS || jobs[i].pid != pid)
                    continue;
                struct node *n = &nodes[jobs[i].node];
                int code = WIFEXITED(st) ? WEXITSTATUS(st) : LOST;
                n->used -= job.cpus, active--;
                jobs[i].state = WAITING;
                if (code == BUSY)
                    n->wait_until = now() + 1;
                else if (code == NOT_HERE)
                    jobs[i].not_on |= 1ULL << jobs[i].node;
                else if (code == LOST && ++jobs[i].lost < 5)
                {
                    fprintf(stderr, "vcluster: %s went away: job %d runs again\n", n->name, i + 1);
                    n->up = false, n->wait_until = now() + 2;
                }
                else
                {
                    char *log = form("%s/%d", dir, i), buf[4096];
                    FILE *f = fopen(log, "r");
                    for (size_t k; f && (k = fread(buf, 1, sizeof(buf), f)) > 0;)
                        fwrite(buf, 1, k, stdout);
                    if (f)
                        fclose(f);
                    fflush(stdout);
                    unlink(log);
                    if (code != 0)
                        fail("job %d%s%s failed on %s (%d)", i + 1, values ? ": " : "", values ? values[i] : "", n->name, code), failed++;
                    jobs[i].state = DONE, left--;
                }
                break;
            }
        }
        for (int i = 0; i < nnodes; i++)
        {
            if (!nodes[i].up && !nodes[i].asker && now() >= nodes[i].wait_until)
                ask_status(&nodes[i]);
            any = any || nodes[i].up;
        }
        if (any)
            alone = now();
        else if (now() - alone > 60)
        {
            failed = fail("no node answers");
            break;
        }
        for (int i = 0; i < count && active < most; i++)
        {
            if (jobs[i].state != WAITING)
                continue;
            int best = -1;
            bool possible = false, later = false; // later: a node that is away may have the program
            for (int k = 0; k < nnodes; k++)
            {
                struct node *n = &nodes[k];
                if (jobs[i].not_on & 1ULL << k)
                    continue;
                possible = possible || n->up;
                later = true;
                if (!n->up || now() < n->wait_until || (n->used > 0 && n->used + job.cpus > n->cpus))
                    continue;
                if (best < 0 || (n->load + n->used) * nodes[best].cpus < (nodes[best].load + nodes[best].used) * n->cpus)
                    best = k;
            }
            if (possible || any == false)
                jobs[i].stuck = 0;
            else if (jobs[i].stuck == 0)
                jobs[i].stuck = now();
            if (!later || (jobs[i].stuck > 0 && now() - jobs[i].stuck > 30))
            {
                failed += fail("no node has %s", job.program);
                jobs[i].state = DONE, left--;
                continue;
            }
            if (best < 0)
                continue; // another job may be allowed on a node this one is not
            char *log = form("%s/%d", dir, i);
            fflush(stdout);
            if ((pid = fork()) == 0)
                _exit(run_job(&nodes[best], values ? values[i] : NULL, log));
            free(log);
            if (pid < 0)
                break;
            jobs[i].state = RUNS, jobs[i].pid = pid, jobs[i].node = best;
            nodes[best].used += job.cpus, active++;
            moved = true;
        }
        if (!moved)
            usleep(20000);
    }
    remove_tree(dir);
    return failed != 0;
}

// ---- who is in ----

static bool key_ok(const char *s) { return strlen(s) > 40 && s[strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=")] == '\0'; }
static bool plain(const char *s) { return s[0] && s[0] != '-' && s[strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.:_-")] == '\0'; }

static bool dropbearkey(const char *file, char *out) // makes the key; or, with out, puts the base64 part of its public half there. No shell: VEL OS's has no quotes
{
    int fds[2], status = -1;
    if (pipe(fds) < 0)
        return false;
    pid_t pid = fork();
    if (pid == 0)
    {
        int null = open("/dev/null", O_RDWR);
        dup2(null, 0), dup2(fds[1], 1), dup2(null, 2);
        close(fds[0]), close(fds[1]), close(null);
        if (out)
            execlp("dropbearkey", "dropbearkey", "-y", "-f", file, (char *)NULL);
        else
            execlp("dropbearkey", "dropbearkey", "-t", "ed25519", "-f", file, (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    FILE *f = fdopen(fds[0], "r");
    char line[600];
    bool ok = false;
    while (f && fgets(line, sizeof(line), f))
        ok = ok || (out && sscanf(line, "ssh-ed25519 %399s", out) == 1);
    if (f)
        fclose(f);
    return pid > 0 && waitpid(pid, &status, 0) == pid && status == 0 && (out == NULL || (ok && key_ok(out)));
}

// the file without the lines that have word as their field-th word (0: the first, -1: the last), and with line, if any, at its end
static bool rewrite(const char *path, const char *word, int field, const char *line, int mode, int uid, int gid)
{
    char *tmp = form("%s.new", path), old[1200];
    FILE *in = fopen(path, "r");
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "w");
    while (in && f && fgets(old, sizeof(old), in))
    {
        char copy[1200], *rest = copy, *w = NULL, *k;
        snprintf(copy, sizeof(copy), "%s", old);
        for (int i = 0; (k = strsep(&rest, " \n")) != NULL; )
            if (*k && (i++ == field || field < 0))
                w = k;
        if (w == NULL || strcmp(w, word) != 0)
            fputs(old, f);
    }
    if (in)
        fclose(in);
    if (f && line)
        fputs(line, f);
    bool ok = f && fflush(f) == 0 && fchmod(fd, (mode_t)mode) == 0 && fchown(fd, (uid_t)uid, (gid_t)gid) == 0 && fsync(fd) == 0;
    ok = f && fclose(f) == 0 && ok && rename(tmp, path) == 0;
    free(tmp);
    return ok;
}

static int member(const char *name, const char *address, const char *client, const char *host) // client NULL: goes
{
    struct passwd *pw = getpwnam("cluster");
    if (pw == NULL)
        return fail("run vcluster init first");
    char *files[3] = { form("%s/nodes", base), form("%s/client/.ssh/known_hosts", base), form("%s/agent/.ssh/authorized_keys", base) };
    char *lines[3] = { NULL, NULL, NULL }, old[256] = "";
    nodes_load();
    for (int i = 0; i < nnodes; i++)
        if (strcmp(nodes[i].name, name) == 0)
            snprintf(old, sizeof(old), "%s", nodes[i].address);
    if (client)
    {
        lines[0] = form("%s %s\n", name, address);
        lines[1] = form("%s ssh-ed25519 %s\n", address, host);
        lines[2] = form("restrict,command=\"/bin/vcluster serve\" ssh-ed25519 %s %s\n", client, name);
    }
    else if (old[0] == '\0')
        return fail("%s is not one of the nodes", name);
    if (client && old[0] && strcmp(old, address) != 0 && !rewrite(files[1], old, 0, NULL, 0644, 0, 0))
        return fail("%s: %s", files[1], strerror(errno));
    if (!rewrite(files[0], name, 0, lines[0], 0644, 0, 0) || !rewrite(files[1], client ? address : old, 0, lines[1], 0644, 0, 0)
        || !rewrite(files[2], name, -1, lines[2], 0644, 0, 0))
        return fail("%s: %s", base, strerror(errno));
    return 0;
}

static bool append(const char *path, const char *line, int mode)
{
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT, mode);
    bool ok = fd >= 0 && write(fd, line, strlen(line)) == (ssize_t)strlen(line) && fsync(fd) == 0;
    if (fd >= 0)
        close(fd);
    return ok;
}

static int invite(void)
{
    char client[400], host[400], name[64], address[256];
    char *p = form("%s/client/key", base), *self = form("%s/self", base);
    FILE *f = fopen(self, "r");
    bool ok = f && fscanf(f, "%63s %255s", name, address) == 2 && dropbearkey(p, client) && dropbearkey("/etc/dropbear/ed25519", host);
    if (f)
        fclose(f);
    if (!ok)
        return fail("run vcluster init first, as root");
    printf("vcluster1 %s %s %s %s\n", name, address, client, host);
    return 0;
}

static int init(const char *name, const char *address)
{
    if (!plain(name) || !plain(address))
        return fail("a name and the address others reach it by, please");
    umask(022);
    if (getpwnam("cluster") == NULL && (!append("/etc/group", "cluster:x:998:\n", 0644) || !append("/etc/passwd", form("cluster:x:998:998:Jobs of the cluster:%s/agent:/bin/sh\n", base), 0644)
                                        || !append("/etc/shadow", "cluster:*:::::::\n", 0600)))
        return fail("/etc/passwd: %s", strerror(errno));
    static const struct { const char *path; int mode, uid, gid; } dirs[] = {
        { "", 0755, 0, 0 }, { "/client", 0750, 0, 10 }, { "/client/.ssh", 0750, 0, 10 }, { "/agent", 0700, 998, 998 }, { "/agent/.ssh", 0755, 0, 0 } }; // 10: wheel, who may give out work
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
    {
        char *p = form("%s%s", base, dirs[i].path);
        if ((mkdir(p, 0700) < 0 && errno != EEXIST) || chown(p, (uid_t)dirs[i].uid, (gid_t)dirs[i].gid) < 0 || chmod(p, (mode_t)dirs[i].mode) < 0)
            return fail("%s: %s", p, strerror(errno));
    }
    char *key = form("%s/client/key", base), *self = form("%s/self", base), *line = form("%s %s\n", name, address), client[400], host[400];
    mkdir("/etc/dropbear", 0700);
    if ((access(key, F_OK) < 0 && !dropbearkey(key, NULL)) || chown(key, 0, 10) < 0 || chmod(key, 0640) < 0
        || (access("/etc/dropbear/ed25519", F_OK) < 0 && !dropbearkey("/etc/dropbear/ed25519", NULL))
        || !dropbearkey(key, client) || !dropbearkey("/etc/dropbear/ed25519", host) || (unlink(self) < 0 && errno != ENOENT) || !append(self, line, 0644))
        return fail("no key could be made");
    if (member(name, "127.0.0.1", client, host) != 0)
        return 1;
    fprintf(stderr, "vcluster: this machine is a node. Run \"vcluster join LINE\" with the line below on the others, and join theirs here.\n"
                    "vcluster: the others come in through remote login: turn it on in Settings, Sharing.\n");
    return invite();
}

static int join(int argc, char **argv) // LINE as one word or as five
{
    char text[1200] = "", name[64], address[256], client[400], host[400];
    for (int i = 0; i < argc && strlen(text) + strlen(argv[i]) + 2 < sizeof(text); i++)
        strcat(text, argv[i]), strcat(text, " ");
    if (sscanf(text, "vcluster1 %63s %255s %399s %399s", name, address, client, host) != 4 || !plain(name) || !plain(address) || !key_ok(client) || !key_ok(host))
        return fail("join takes the line vcluster invite prints on the other machine");
    return member(name, address, client, host);
}

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "";
    if (getenv("VCLUSTER_DIR"))
        base = getenv("VCLUSTER_DIR");
    if (strcmp(what, "serve") == 0)
        return serve();
    if ((strcmp(what, "init") == 0 && argc == 4) || (strcmp(what, "join") == 0 && argc > 2) || (strcmp(what, "remove") == 0 && argc == 3))
        return geteuid() != 0 ? fail("%s is for root (sudo)", what) : what[0] == 'i' ? init(argv[2], argv[3]) : what[0] == 'j' ? join(argc - 2, argv + 2) : member(argv[2], NULL, NULL, NULL);
    if (strcmp(what, "invite") == 0)
        return invite();
    if (strcmp(what, "connect") == 0 && argc == 4 && strcmp(argv[3], "store") == 0) // for vstore
        return nodes_load() ? connect_store(argv[2]) : 1;
    if (strcmp(what, "nodes") == 0 || strcmp(what, "run") == 0)
        return !nodes_load() ? fail("there are no nodes: vcluster init") : what[0] == 'n' ? show_nodes() : run(argc - 2, argv + 2);
    fprintf(stderr, "usage: vcluster init NAME ADDRESS | invite | join LINE | remove NAME | nodes | run [OPTIONS] COMMAND ARG... [-- VALUE...]\n");
    return 2;
}
