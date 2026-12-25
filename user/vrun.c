// vrun (M60a): containers. A container is a process tree with a root of its own (an image's layers, read-only and shared,
// under a directory of its own that takes the changes), its own process numbers, network address and limits.
//
//   vrun pull IMAGE                 HOST[:PORT]/NAME[:TAG or @DIGEST], from a registry over HTTPS (OCI or Docker v2);
//                                   http://... for one without
//   vrun import IMAGE TAR|DIR [COMMAND...]   an image of one layer from files here
//   vrun run [options] IMAGE [COMMAND...]
//       -d                          in the background; prints the name. "vrun logs" has its output
//       --rm                        gone when it ends, with its changes
//       --name NAME   -e NAME=VALUE   -w DIRECTORY   -u UID[:GID]   --entrypoint PROGRAM
//       -m BYTES[k|m|g]   --cpus N.N   --pids N   --weight N   --disk BYTES[k|m|g]     limits (--disk: a second)
//       -p [ADDRESS:]PORT:PORT      this machine's TCP port leads to the container's
//       -v DIRECTORY:PLACE[:ro]     shows a directory of this machine
//       --read-only                 its root can't change
//       --net none|host             no network, or this machine's, instead of an address of its own
//   vrun start NAME                 one that ended, again, with the changes it made
//   vrun bundle DIRECTORY NAME      an OCI runtime bundle (config.json and its root directory)
//   vrun ps | images | logs NAME | stop NAME... | kill NAME [SIGNAL] | rm NAME... | rmi IMAGE... | stats
//
// Root only. shortcut: no logins at registries, no "exec" into a running container
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "json.h"
#include "raw_syscall.h"

#define STORE "/var/lib/vrun"
#define RUN   "/run/vrun"
#ifdef __aarch64__
#define ARCH "arm64"
#else
#define ARCH "amd64"
#endif

static __attribute__((noreturn, format(printf, 1, 2))) void fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "vrun: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}

static __attribute__((format(printf, 1, 2))) char *text(const char *fmt, ...) // never freed: vrun is soon done
{
    va_list ap;
    char *s;
    va_start(ap, fmt);
    if (vasprintf(&s, fmt, ap) < 0)
        fail("out of memory");
    va_end(ap);
    return s;
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return NULL;
    size_t cap = 65536, n = 0, got;
    char *s = malloc(cap);
    while ((got = fread(s + n, 1, cap - n - 1, f)) > 0)
        if ((n += got) == cap - 1)
            s = realloc(s, cap *= 2);
    fclose(f);
    s[n] = '\0';
    return s;
}

static void write_file(const char *path, const char *s)
{
    FILE *f = fopen(path, "w");
    if (f == NULL || fputs(s, f) < 0 || fclose(f) != 0)
        fail("%s: %s", path, strerror(errno));
}

static void make_dirs(const char *path)
{
    char *p = text("%s", path);
    for (char *s = p + 1; ; s++)
        if (*s == '/' || *s == '\0')
        {
            char c = *s;
            *s = '\0';
            if (mkdir(p, 0755) < 0 && errno != EEXIST)
                fail("%s: %s", p, strerror(errno));
            if ((*s = c) == '\0')
                return;
        }
}

// runs a program; -> its exit status. out: its output (NULL: to ours)
static int tool(char **out, const char *const argv[])
{
    int p[2];
    if (out != NULL && pipe(p) < 0)
        fail("%s", strerror(errno));
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0)
    {
        if (out != NULL)
            dup2(p[1], 1), close(p[0]), close(p[1]);
        execvp(argv[0], (char **)argv);
        fprintf(stderr, "vrun: %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    if (out != NULL)
    {
        close(p[1]);
        size_t cap = 4096, n = 0;
        ssize_t got;
        *out = malloc(cap);
        while ((got = read(p[0], *out + n, cap - n - 1)) > 0)
            if ((n += (size_t)got) == cap - 1)
                *out = realloc(*out, cap *= 2);
        (*out)[n] = '\0';
        close(p[0]);
    }
    int st = -1;
    while (pid > 0 && waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    return pid > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : 255;
}
#define TOOL(out, ...) tool(out, (const char *const[]){ __VA_ARGS__, NULL })

static void remove_tree(const char *path)
{
    if (TOOL(NULL, "rm", "-rf", "--", path) != 0)
        fail("can't remove %s", path);
}

// what may be part of a path of ours: no "/", no leading "."
static bool plain(const char *s, const char *also)
{
    if (*s == '\0' || *s == '.' || *s == '-')
        return false;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && strchr("_.-", *s) == NULL && strchr(also, *s) == NULL)
            return false;
    return true;
}

// ---- images ----

// an image's directory: its name with "/" as "!"
static char *image_dir(const char *image)
{
    const char *at = strstr(image, "://");
    char *name = text("%s", at != NULL ? at + 3 : image);
    if (!plain(name, "/:@") || strstr(name, "..") != NULL)
        fail("%s is no name for an image", image);
    if (strchr(name, '@') == NULL && (strrchr(name, ':') == NULL || strchr(strrchr(name, ':'), '/') != NULL))
        name = text("%s:latest", name);
    char *dir = text(STORE "/images/%s", name);
    for (char *s = dir + strlen(STORE "/images/"); *s; s++)
        if (*s == '/')
            *s = '!';
    return dir;
}

// "sha256:HEX" -> HEX; anything else could name another file
static const char *digest_hex(const char *digest)
{
    if (strncmp(digest, "sha256:", 7) != 0 || strlen(digest) != 71 || strspn(digest + 7, "0123456789abcdef") != 64)
        fail("not a digest vrun knows: %s", digest);
    return digest + 7;
}

static void verify(const char *file, const char *digest)
{
    char *out;
    if (TOOL(&out, "sha256sum", file) != 0 || strncmp(out, digest_hex(digest), 64) != 0)
    {
        unlink(file);
        fail("what the registry sent is not %s", digest);
    }
}

static void get(const char *url, const char *file, const char *accept)
{
    if (TOOL(NULL, "curl", "-fsSL", "--retry", "2", "--proto-redir", strncmp(url, "http:", 5) == 0 ? "=http,https" : "=https", "-H", text("Accept: %s", accept), "-o", file, url) != 0)
        fail("can't get %s", url);
}

// the layer, unpacked; tar is its file. Whiteouts stay files: the kernel's overlay reads them
static void unpack(const char *tar, const char *hex)
{
    char *dir = text(STORE "/layers/%s", hex), *part = text("%s.part", dir);
    remove_tree(part);
    make_dirs(part);
    if (TOOL(NULL, "tar", "--numeric-owner", "-xpf", tar, "-C", part) != 0)
        fail("a layer is no archive tar can read");
    if (rename(part, dir) < 0)
        fail("%s: %s", dir, strerror(errno));
}

static struct json *parse_file(const char *path)
{
    char *s = read_file(path);
    struct json *j = s != NULL ? json_parse(s) : NULL;
    if (j == NULL)
        fail("%s is not JSON", path);
    return j;
}

static void pull(const char *image)
{
    char *dir = image_dir(image), *name = text("%s", dir + strlen(STORE "/images/"));
    char *path = strchr(name, '!');
    if (path == NULL)
        fail("%s: which registry? HOST[:PORT]/NAME[:TAG]", image);
    *path++ = '\0';
    for (char *s = path; *s; s++)
        if (*s == '!')
            *s = '/';
    char *tag = strchr(path, '@') != NULL ? strchr(path, '@') : strrchr(path, ':');
    bool pinned = *tag == '@';
    *tag++ = '\0';
    char *base = text("%s://%s/v2/%s", strncmp(image, "http://", 7) == 0 ? "http" : "https", name, path), *tmp = STORE "/tmp";
    make_dirs(tmp);
    char *file = text("%s/manifest.%d", tmp, getpid());
    static const char types[] = "application/vnd.oci.image.index.v1+json, application/vnd.oci.image.manifest.v1+json, "
                                "application/vnd.docker.distribution.manifest.list.v2+json, application/vnd.docker.distribution.manifest.v2+json";
    get(text("%s/manifests/%s", base, tag), file, types);
    if (pinned)
        verify(file, tag);
    struct json *m = parse_file(file), *list = json_get(m, "manifests");
    if (list != NULL) // one for each kind of machine
    {
        struct json *e = list->child;
        while (e != NULL && (strcmp(json_text(e, "platform.os", "velos"), "velos") != 0 || strcmp(json_text(e, "platform.architecture", ARCH), ARCH) != 0))
            e = e->next;
        if (e == NULL)
            fail("%s has no VEL OS programs for %s", image, ARCH);
        const char *digest = json_text(e, "digest", "");
        digest_hex(digest);
        get(text("%s/manifests/%s", base, digest), file, types);
        verify(file, digest);
        m = parse_file(file);
    }
    const char *cdigest = json_text(m, "config.digest", "");
    digest_hex(cdigest);
    char *config = text("%s/config.%d", tmp, getpid());
    get(text("%s/blobs/%s", base, cdigest), config, "*/*");
    verify(config, cdigest);
    struct json *c = parse_file(config);
    if (strcmp(json_text(c, "os", ""), "velos") != 0 || strcmp(json_text(c, "architecture", ""), ARCH) != 0)
        fail("%s holds programs for %s on %s, not for VEL OS on " ARCH, image, json_text(c, "os", "?"), json_text(c, "architecture", "?"));

    char *layers = text("");
    struct json *l = json_get(m, "layers");
    for (l = l != NULL ? l->child : NULL; l != NULL; l = l->next)
    {
        const char *digest = json_text(l, "digest", ""), *hex = digest_hex(digest);
        if (access(text(STORE "/layers/%s", hex), F_OK) == 0)
            printf("%.12s: here already\n", hex);
        else
        {
            char *blob = text("%s/%s.%d", tmp, hex, getpid());
            printf("%.12s: %lld bytes\n", hex, json_number(l, "size", 0));
            fflush(stdout);
            get(text("%s/blobs/%s", base, digest), blob, "*/*");
            verify(blob, digest);
            unpack(blob, hex);
            unlink(blob);
        }
        layers = text("%s\n%s", hex, layers); // the last is on top
    }
    if (*layers == '\0')
        fail("%s has no layers", image);
    make_dirs(dir);
    if (rename(config, text("%s/config.json", dir)) < 0)
        fail("%s: %s", dir, strerror(errno));
    write_file(text("%s/layers", dir), layers);
    unlink(file);
    printf("%s\n", image);
}

static void json_print(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++)
        fprintf(f, *s == '"' || *s == '\\' ? "\\%c" : (unsigned char)*s < 32 ? "\\u%04x" : "%c", *s);
    fputc('"', f);
}

static void json_strings(FILE *f, char *const *v)
{
    fputc('[', f);
    for (int i = 0; v[i] != NULL; i++)
    {
        if (i > 0)
            fputc(',', f);
        json_print(f, v[i]);
    }
    fputc(']', f);
}

static void import(const char *image, const char *from, char **command)
{
    char *dir = image_dir(image), *tar = text(STORE "/tmp/import.%d", getpid()), *out;
    struct stat st;
    make_dirs(STORE "/tmp");
    if (stat(from, &st) < 0)
        fail("%s: %s", from, strerror(errno));
    if (S_ISDIR(st.st_mode) ? TOOL(NULL, "tar", "--numeric-owner", "-cf", tar, "-C", from, ".") != 0 : TOOL(NULL, "cp", from, tar) != 0)
        fail("can't read %s", from);
    if (TOOL(&out, "sha256sum", tar) != 0 || strlen(out) < 64)
        fail("can't read %s", tar);
    out[64] = '\0';
    if (access(text(STORE "/layers/%s", out), F_OK) != 0)
        unpack(tar, out);
    unlink(tar);
    make_dirs(dir);
    write_file(text("%s/layers", dir), text("%s\n", out));
    FILE *f = fopen(text("%s/config.json", dir), "w");
    if (f == NULL)
        fail("%s: %s", dir, strerror(errno));
    fprintf(f, "{\"os\":\"velos\",\"architecture\":\"" ARCH "\",\"config\":{\"Cmd\":");
    json_strings(f, command);
    fprintf(f, "}}\n");
    fclose(f);
    printf("%s\n", image);
}

// ---- running ----

static long long size_of(const char *s)
{
    char *end;
    long long n = strtoll(s, &end, 10);
    int shift = *end == 'k' || *end == 'K' ? 10 : *end == 'm' || *end == 'M' ? 20 : *end == 'g' || *end == 'G' ? 30 : 0;
    if (end == s || n <= 0 || (*end != '\0' && (shift == 0 || (end[1] != '\0' && strcmp(end + 1, "b") != 0))))
        fail("%s is no size", s);
    return n << shift;
}

static char *home_of(const char *name) { return text(STORE "/containers/%s", name); }

// the container's lock is held for as long as it runs: -1 if it is
static int lock_container(const char *name)
{
    int fd = open(text("%s/lock", home_of(name)), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0)
        fail("no container %s", name);
    if (flock(fd, LOCK_EX | LOCK_NB) == 0)
        return fd;
    close(fd);
    return -1;
}

static bool running(const char *name)
{
    int fd = lock_container(name);
    if (fd >= 0)
        close(fd);
    return fd < 0;
}

static char *mounted[64];
static int nmounted;

static void bind_dir(const char *from, const char *to)
{
    long r = RAW2(SYS_BIND_DIR, from, to);
    if (r < 0)
        fail("%s on %s: %s", from, to, strerror((int)-r));
    if (nmounted < 64)
        mounted[nmounted++] = text("%s", to);
}

static void unmount_all(void)
{
    while (nmounted > 0)
    {
        // what its processes had open is let go of a moment after they end
        for (int i = 0; RAW1(SYS_UMOUNT, mounted[nmounted - 1]) == -EBUSY && i < 100; i++)
            usleep(20000);
        nmounted--;
    }
}

// dest inside the container's tree as a path of ours, made if it isn't there (a file for a file). A link in the image must not
// lead out of it, so each step is looked at
static char *place(const char *root, const char *dest, bool dir)
{
    char *path = text("%s", root), *rest = text("%s", dest), *next;
    if (dest[0] != '/')
        fail("%s: a place in the container starts with /", dest);
    for (char *s = strtok_r(rest, "/", &next); s != NULL; s = strtok_r(NULL, "/", &next))
    {
        bool last = next == NULL || next[strspn(next, "/")] == '\0';
        if (strcmp(s, ".") == 0)
            continue;
        if (strcmp(s, "..") == 0)
            fail("%s: no \"..\" there", dest);
        path = text("%s/%s", path, s);
        struct stat st;
        if (lstat(path, &st) == 0)
        {
            if (S_ISLNK(st.st_mode))
                fail("%s is a link in the image", path + strlen(root));
            continue;
        }
        int fd = last && !dir ? open(path, O_WRONLY | O_CREAT | O_EXCL, 0644) : mkdir(path, 0755);
        if (fd < 0)
            fail("%s: %s", path, strerror(errno));
        if (last && !dir)
            close(fd);
    }
    return path;
}

struct published { struct sockaddr_in at; uint16_t port; int fd; uint32_t to; };

struct relay { int a, b; };

static void *relay(void *arg)
{
    struct relay r = *(struct relay *)arg;
    free(arg);
    struct pollfd p[2] = { { .fd = r.a, .events = POLLIN }, { .fd = r.b, .events = POLLIN } };
    char buf[16384];
    while ((p[0].fd >= 0 || p[1].fd >= 0) && poll(p, 2, -1) >= 0)
        for (int i = 0; i < 2; i++)
        {
            if (p[i].fd < 0 || p[i].revents == 0)
                continue;
            int to = i == 0 ? r.b : r.a;
            ssize_t n = read(p[i].fd, buf, sizeof(buf));
            for (ssize_t done = 0, w; n > 0 && done < n; done += w)
                if ((w = write(to, buf + done, (size_t)(n - done))) <= 0)
                    goto end;
            if (n <= 0)
            {
                shutdown(to, SHUT_WR);
                p[i].fd = -1;
            }
        }
end:
    close(r.a);
    close(r.b);
    return NULL;
}

static void *listener(void *arg)
{
    struct published *p = arg;
    for (;;)
    {
        int c = accept(p->fd, NULL, NULL), s = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(p->port), .sin_addr.s_addr = p->to };
        struct relay *r = malloc(sizeof(*r));
        pthread_t t;
        if (c < 0 || s < 0 || r == NULL || connect(s, (struct sockaddr *)&to, sizeof(to)) < 0 || (*r = (struct relay){ c, s }, pthread_create(&t, NULL, relay, r)) != 0)
        {
            free(r);
            if (c >= 0)
                close(c);
            if (s >= 0)
                close(s);
            if (c < 0)
                usleep(100000);
            continue;
        }
        pthread_detach(t);
    }
}

static volatile sig_atomic_t told; // a signal for the container
static void on_signal(int sig) { told = sig; }

// one string of every element of the array at path
static char **strings(struct json *j, const char *path)
{
    struct json *a = json_get(j, path);
    size_t n = 0;
    for (struct json *e = a != NULL && a->type == J_ARRAY ? a->child : NULL; e != NULL; e = e->next)
        n += e->text != NULL;
    char **v = calloc(n + 1, sizeof(*v));
    n = 0;
    for (struct json *e = a != NULL && a->type == J_ARRAY ? a->child : NULL; e != NULL; e = e->next)
        if (e->text != NULL)
            v[n++] = e->text;
    return v;
}

static __attribute__((noreturn)) void child(struct json *c, const char *root, int group, bool own_net, int ready)
{
    char **args = strings(c, "process.args"), **env = strings(c, "process.env");
    long uid = json_number(c, "process.user.uid", 0), gid = json_number(c, "process.user.gid", 0), r;
    const char *cwd = json_text(c, "process.cwd", "/"), *step;
    if ((step = "its group", r = RAW2(SYS_GROUP, SYS_GROUP_JOIN, group)) < 0
        || (step = "namespaces", r = RAW1(SYS_UNSHARE, SYS_CLONE_NEWNS | SYS_CLONE_NEWPID | (own_net ? 0 : SYS_CLONE_NEWNET))) < 0
        || (step = root, r = RAW2(SYS_PIVOT_ROOT, root, 0)) < 0 || (step = cwd, r = RAW1(SYS_CHDIR, cwd)) < 0)
        fprintf(stderr, "vrun: %s: %s\n", step, strerror((int)-r));
    else if (setgroups(0, NULL) < 0 || setgid((gid_t)gid) < 0 || setuid((uid_t)uid) < 0)
        perror("vrun: user");
    else if (args[0] == NULL)
        fprintf(stderr, "vrun: the image names no command, and neither did you\n");
    else
    {
        umask(022);
        if (json_true(c, "process.noNewPrivileges"))
            RAW0(SYS_NO_NEW_PRIVS);
        for (int s = 1; s < 32; s++)
            signal(s, SIG_DFL);
        environ = env;
        execvp(args[0], args); // PATH is the container's
        fprintf(stderr, "vrun: %s: %s\n", args[0], strerror(errno));
    }
    (void)!write(ready, "x", 1);
    _exit(127);
}

// Runs the bundle at dir (an OCI runtime config and, unless layers says what it is made of, a root directory) as the container
// name: -> the exit status of its first process. started: told "" once it runs
static int run_bundle(const char *name, const char *dir, const char *layers, int started)
{
    struct json *c = parse_file(text("%s/config.json", dir)), *m;
    const char *path = json_text(c, "root.path", "rootfs");
    char *root = path[0] == '/' ? text("%s", path) : text("%s/%s", dir, path), *run = text(RUN "/%s", name);
    bool rdonly = json_true(c, "root.readonly");
    const char *net = json_text(c, "annotations.velos/net", "own");
    remove_tree(run);
    make_dirs(run);

    struct sys_group l = { .address = strcmp(net, "own") == 0 };
    long long memory = json_number(c, "linux.resources.memory.limit", 0), quota = json_number(c, "linux.resources.cpu.quota", 0),
              period = json_number(c, "linux.resources.cpu.period", 100000), shares = json_number(c, "linux.resources.cpu.shares", 0);
    l.memory_max = memory > 0 ? (uint64_t)memory : 0;
    l.cpu_max = quota > 0 && period > 0 ? (uint64_t)(quota * 1000 / period) : 0;
    l.weight = shares > 0 ? (uint64_t)(shares * 100 / 1024) : 0; // Linux's 1024 is everybody's here too
    l.weight = shares > 0 && l.weight == 0 ? 1 : l.weight > 10000 ? 10000 : l.weight;
    long long pids = json_number(c, "linux.resources.pids.limit", 0);
    l.tasks_max = pids > 0 ? (uint64_t)pids : 0;
    l.disk_max = strtoull(json_text(c, "annotations.velos/disk", "0"), NULL, 10);
    long group = RAW3(SYS_GROUP, SYS_GROUP_NEW, 0, &l);
    if (group < 0)
        fail("no resource group: %s", strerror((int)-group));
    RAW3(SYS_GROUP, SYS_GROUP_GET, group, &l);
    struct in_addr ip = { (uint32_t)l.address };

    // published ports first: one that is taken ends it here
    struct published ports[32];
    int nports = 0;
    for (char **p = strings(c, "annotations.velos/publish"); *p != NULL && nports < 32; p++)
    {
        char *spec = text("%s", *p), *inner = strrchr(spec, ':'), *outer;
        *inner++ = '\0';
        outer = strrchr(spec, ':');
        struct published *q = &ports[nports++];
        *q = (struct published){ .port = (uint16_t)atoi(inner), .to = (uint32_t)l.address, .fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0) };
        q->at = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons((uint16_t)atoi(outer != NULL ? outer + 1 : spec)) };
        if (outer != NULL)
            *outer = '\0';
        if ((outer != NULL && inet_pton(AF_INET, spec, &q->at.sin_addr) != 1) || setsockopt(q->fd, SOL_SOCKET, SO_REUSEADDR, &(int){ 1 }, sizeof(int)) < 0
            || bind(q->fd, (struct sockaddr *)&q->at, sizeof(q->at)) < 0 || listen(q->fd, 64) < 0)
            fail("port %s: %s", *p, strerror(errno));
    }

    // its tree: first one that can be written to, so that the places for what is mounted can be made
    atexit(unmount_all);
    if (layers != NULL)
        make_dirs(root);
    long r = layers != NULL ? RAW3(SYS_OVERLAY, layers, root, 0) : 0;
    if (r < 0)
        fail("%s: %s", root, strerror((int)-r));
    if (layers != NULL)
        mounted[nmounted++] = root;
    struct { char *from, *to; } binds[48];
    int nbinds = 0;
#define BIND(f, t, d) (binds[nbinds].from = (f), binds[nbinds++].to = place(root, t, d))
    BIND("/proc", "/proc", true);
    place(root, "/dev", true);
    static const char *const devices[] = { "null", "zero", "random", "urandom", "tty", "ptmx" };
    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++)
        BIND(text("/dev/%s", devices[i]), text("/dev/%s", devices[i]), false);
    BIND("/dev/pts", "/dev/pts", true);
    make_dirs(text("%s/shm", run));
    chmod(text("%s/shm", run), 01777);
    BIND(text("%s/shm", run), "/dev/shm", true);
    m = json_get(c, "mounts");
    for (m = m != NULL ? m->child : NULL; m != NULL && nbinds < 40; m = m->next)
    {
        const char *type = json_text(m, "type", "bind"), *to = json_text(m, "destination", "");
        if (strcmp(type, "tmpfs") == 0 && strncmp(to, "/dev", 4) != 0)
        {
            char *t = text("%s/tmpfs%d", run, nbinds);
            make_dirs(t);
            chmod(t, 01777);
            BIND(t, to, true);
        }
        else if (strcmp(type, "bind") == 0 || strcmp(type, "rbind") == 0)
        {
            struct stat st;
            char *from = text("%s", json_text(m, "source", ""));
            if (stat(from, &st) < 0)
                fail("%s: %s", from, strerror(errno));
            bool ro = false;
            for (char **o = strings(m, "options"); *o != NULL; o++)
                ro |= strcmp(*o, "ro") == 0;
            if (ro) // laid over an empty directory with nothing to write to
            {
                if (!S_ISDIR(st.st_mode))
                    fail("%s: only a directory can be shown read-only", from);
                char *none = text("%s/none%d", run, nbinds), *view = text("%s/ro%d", run, nbinds);
                make_dirs(none);
                make_dirs(view);
                if ((r = RAW3(SYS_OVERLAY, text("%s:%s", none, from), view, SYS_OVERLAY_RDONLY)) < 0)
                    fail("%s: %s", from, strerror((int)-r));
                mounted[nmounted++] = view;
                from = view;
            }
            BIND(from, to, S_ISDIR(st.st_mode));
        }
        // proc, sysfs, devpts, mqueue, cgroup: what VEL OS has of them is there
    }
    struct stat st;
    if (lstat(text("%s/etc", root), &st) == 0 && S_ISDIR(st.st_mode) && layers != NULL)
    {
        char *resolv = text("%s/etc/resolv.conf", root), *hosts = text("%s/etc/hosts", root);
        if (lstat(resolv, &st) < 0)
            (void)!symlink("/proc/net/resolv.conf", resolv);
        if (lstat(hosts, &st) < 0)
            write_file(hosts, text("127.0.0.1 localhost\n%s %s\n", l.address != 0 ? inet_ntoa(ip) : "127.0.0.1", name));
    }
    if (rdonly && layers != NULL)
    {
        if ((r = RAW1(SYS_UMOUNT, root)) < 0 || (r = RAW3(SYS_OVERLAY, layers, root, SYS_OVERLAY_RDONLY)) < 0)
            fail("%s: %s", root, strerror((int)-r));
    }
    for (int i = 0; i < nbinds; i++)
        bind_dir(binds[i].from, binds[i].to);

    int ready[2];
    if (pipe2(ready, O_CLOEXEC) < 0)
        fail("%s", strerror(errno));
    for (int i = 0; i < 4; i++)
        signal((int[]){ SIGINT, SIGTERM, SIGHUP, SIGQUIT }[i], on_signal);
    signal(SIGPIPE, SIG_IGN);
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0)
    {
        if (!isatty(0))
            setsid();
        child(c, root, (int)group, strcmp(net, "none") != 0, ready[1]);
    }
    close(ready[1]);
    char x;
    bool up = pid > 0 && read(ready[0], &x, 1) == 0;
    write_file(text("%s/state", run), text("%d %s %lld\n", pid, l.address != 0 ? inet_ntoa(ip) : net, (long long)time(NULL)));
    if (up && started >= 0)
        (void)!write(started, "", 1);
    if (started >= 0)
        close(started);
    for (int i = 0; i < nports && up; i++)
    {
        pthread_t t;
        pthread_create(&t, NULL, listener, &ports[i]);
    }

    int st_child = 255 << 8;
    while (pid > 0 && waitpid(pid, &st_child, 0) < 0 && errno == EINTR)
        if (told != 0)
        {
            kill(pid, told == SIGHUP ? SIGTERM : told);
            told = 0;
        }
    // the first process is the container: when it ends, so do the others
    for (int i = 0; i < 500; i++)
    {
        if (RAW3(SYS_GROUP, SYS_GROUP_GET, group, &l) < 0 || l.tasks == 0)
            break;
        RAW4(SYS_GROUP, SYS_GROUP_KILL, group, 0, SIGKILL);
        usleep(10000);
    }
    if (l.killed > 0)
        fprintf(stderr, "vrun: %s went over its memory limit; %llu of its processes were ended for it\n", name, (unsigned long long)l.killed);
    close((int)group);
    unmount_all();
    remove_tree(run);
    return WIFSIGNALED(st_child) ? 128 + WTERMSIG(st_child) : WEXITSTATUS(st_child);
}

// "top:layer:...:base" of the container's own changes and the image's layers
static char *layers_of(const char *name)
{
    char *home = home_of(name), *list = read_file(text("%s/layers", home)), *all = text("%s/changes", home), *next;
    if (list == NULL)
        return NULL;
    make_dirs(all);
    for (char *s = strtok_r(list, "\n", &next); s != NULL; s = strtok_r(NULL, "\n", &next))
        all = text("%s:" STORE "/layers/%s", all, s);
    return all;
}

// runs the container that home_of(name) describes, in front or in the background
static int start(const char *name, bool detached, bool once, int lock)
{
    char *home = home_of(name), *layers = layers_of(name);
    char *bundle = layers != NULL ? home : read_file(text("%s/bundle", home));
    if (bundle == NULL)
        fail("no container %s", name);
    int p[2] = { -1, -1 };
    if (detached)
    {
        if (pipe2(p, O_CLOEXEC) < 0)
            fail("%s", strerror(errno));
        fflush(NULL);
        pid_t pid = fork();
        if (pid != 0)
        {
            close(p[1]);
            char x;
            if (pid < 0 || read(p[0], &x, 1) != 1)
            {
                char *log = read_file(text("%s/log", home));
                fail("%s did not start\n%s", name, log != NULL ? log : "");
            }
            printf("%s\n", name);
            return 0;
        }
        close(p[0]);
        setsid();
        int log = open(text("%s/log", home), O_WRONLY | O_CREAT | O_TRUNC, 0600), none = open("/dev/null", O_RDONLY);
        dup2(none, 0), dup2(log, 1), dup2(log, 2);
        close(none), close(log);
    }
    int st = run_bundle(name, bundle, layers, p[1]);
    write_file(text("%s/status", home), text("%d\n", st));
    close(lock);
    if (once)
        remove_tree(home);
    if (detached)
        exit(0);
    return st;
}

static char *next_name(void)
{
    for (int i = 1; ; i++)
        if (access(home_of(text("c%d", i)), F_OK) != 0)
            return text("c%d", i);
}

static char **append(char **list, char *s)
{
    size_t n = 0;
    while (list != NULL && list[n] != NULL)
        n++;
    list = realloc(list, (n + 2) * sizeof(*list));
    list[n] = s;
    list[n + 1] = NULL;
    return list;
}

static int run(int argc, char **argv)
{
    bool detached = false, once = false, rdonly = false;
    char *name = NULL, *cwd = NULL, *user = NULL, *entry = NULL, *net = "own", **env = NULL, **ports = NULL, **volumes = NULL;
    long long memory = 0, millis = 0, pids = 0, weight = 0, disk = 0;
    int i = 0;
    for (; i < argc && argv[i][0] == '-'; i++)
    {
        char *o = argv[i];
        if (strcmp(o, "-d") == 0) detached = true;
        else if (strcmp(o, "--rm") == 0) once = true;
        else if (strcmp(o, "--read-only") == 0) rdonly = true;
        else if (i + 1 >= argc) fail("%s needs a value", o);
        else if (strcmp(o, "--name") == 0) name = argv[++i];
        else if (strcmp(o, "-e") == 0) env = append(env, argv[++i]);
        else if (strcmp(o, "-w") == 0) cwd = argv[++i];
        else if (strcmp(o, "-u") == 0) user = argv[++i];
        else if (strcmp(o, "--entrypoint") == 0) entry = argv[++i];
        else if (strcmp(o, "-m") == 0) memory = size_of(argv[++i]);
        else if (strcmp(o, "--cpus") == 0) millis = (long long)(strtod(argv[++i], NULL) * 1000);
        else if (strcmp(o, "--pids") == 0) pids = atoll(argv[++i]);
        else if (strcmp(o, "--weight") == 0) weight = atoll(argv[++i]);
        else if (strcmp(o, "--disk") == 0) disk = size_of(argv[++i]);
        else if (strcmp(o, "-p") == 0) ports = append(ports, argv[++i]);
        else if (strcmp(o, "-v") == 0) volumes = append(volumes, argv[++i]);
        else if (strcmp(o, "--net") == 0) net = argv[++i];
        else fail("no option %s", o);
    }
    if (i >= argc)
        fail("run which image?");
    if (strcmp(net, "own") != 0 && strcmp(net, "none") != 0 && strcmp(net, "host") != 0)
        fail("--net is none or host");
    if (ports != NULL && strcmp(net, "own") != 0)
        fail("-p leads to a container's own address, which this one has none of");
    for (char **p = ports; p != NULL && *p != NULL; p++)
    {
        const char *in = strrchr(*p, ':');
        if (in == NULL || in == *p || atoi(in + 1) < 1 || atoi(in + 1) > 65535)
            fail("-p PORT:PORT, not %s", *p);
    }
    char *image = argv[i++], *dir = image_dir(image);
    if (access(text("%s/config.json", dir), F_OK) != 0)
        pull(image);
    struct json *ic = parse_file(text("%s/config.json", dir));

    make_dirs(STORE "/containers");
    if (name == NULL)
        name = next_name();
    if (!plain(name, "") || strlen(name) > 60)
        fail("%s is no name for a container", name);
    char *home = home_of(name);
    if (mkdir(home, 0700) < 0)
        fail(errno == EEXIST ? "there is a container %s already" : "can't make the container %s", name);
    int lock = lock_container(name);

    // what the image says, changed by what the caller says
    char **args = NULL, **iv = strings(ic, "config.Entrypoint"), **cmd = i < argc ? argv + i : strings(ic, "config.Cmd");
    for (; entry == NULL && *iv != NULL; iv++)
        args = append(args, *iv);
    if (entry != NULL)
        args = append(args, entry);
    for (; !(entry != NULL && i >= argc) && *cmd != NULL; cmd++)
        args = append(args, *cmd);
    char **all = NULL;
    bool path = false;
    for (char **e = strings(ic, "config.Env"); *e != NULL; e++)
    {
        size_t n = strcspn(*e, "=") + 1;
        bool theirs = false;
        for (char **o = env; o != NULL && *o != NULL; o++)
            theirs |= strncmp(*o, *e, n) == 0;
        if (!theirs)
            all = append(all, *e);
    }
    for (char **o = env; o != NULL && *o != NULL; o++)
        all = append(all, *o);
    for (char **e = all; e != NULL && *e != NULL; e++)
        path |= strncmp(*e, "PATH=", 5) == 0;
    if (!path)
        all = append(all, "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin");
    const char *who = user != NULL ? user : json_text(ic, "config.User", "");
    if (*who != '\0' && strspn(who, "0123456789:") != strlen(who)) // shortcut: names would be the image's /etc/passwd's
        fail("user %s: give the number with -u", who);
    const char *gid = strchr(who, ':');

    FILE *f = fopen(text("%s/config.json", home), "w");
    if (f == NULL)
        fail("%s: %s", home, strerror(errno));
    fprintf(f, "{\"ociVersion\":\"1.0.2\",\"process\":{\"user\":{\"uid\":%d,\"gid\":%d},\"cwd\":", atoi(who), gid != NULL ? atoi(gid + 1) : 0);
    json_print(f, cwd != NULL ? cwd : *json_text(ic, "config.WorkingDir", "") != '\0' ? json_text(ic, "config.WorkingDir", "/") : "/");
    fprintf(f, ",\"args\":");
    json_strings(f, args != NULL ? args : (char *[]){ NULL });
    fprintf(f, ",\"env\":");
    json_strings(f, all);
    fprintf(f, "},\"root\":{\"path\":\"root\",\"readonly\":%s},\"mounts\":[", rdonly ? "true" : "false");
    for (char **v = volumes; v != NULL && *v != NULL; v++)
    {
        char *from = text("%s", *v), *to = strchr(from, ':');
        if (to == NULL || from[0] != '/' || to[1] != '/')
            fail("-v /DIRECTORY:/PLACE, not %s", *v);
        *to++ = '\0';
        char *opt = strchr(to, ':');
        if (opt != NULL)
            *opt++ = '\0';
        fprintf(f, "%s{\"type\":\"bind\",\"source\":", v == volumes ? "" : ",");
        json_print(f, from);
        fprintf(f, ",\"destination\":");
        json_print(f, to);
        fprintf(f, ",\"options\":[\"rbind\"%s]}", opt != NULL && strcmp(opt, "ro") == 0 ? ",\"ro\"" : "");
    }
    if (rdonly)
        fprintf(f, "%s{\"type\":\"tmpfs\",\"destination\":\"/tmp\"},{\"type\":\"tmpfs\",\"destination\":\"/run\"}", volumes != NULL ? "," : "");
    fprintf(f, "],\"linux\":{\"resources\":{\"memory\":{\"limit\":%lld},\"cpu\":{\"quota\":%lld,\"period\":100000,\"shares\":%lld},\"pids\":{\"limit\":%lld}}},"
               "\"annotations\":{\"velos/net\":\"%s\",\"velos/disk\":\"%lld\",\"velos/image\":", memory, millis * 100, weight * 1024 / 100, pids, net, disk);
    json_print(f, image);
    fprintf(f, ",\"velos/publish\":");
    json_strings(f, ports != NULL ? ports : (char *[]){ NULL });
    fprintf(f, "}}\n");
    if (fclose(f) != 0)
        fail("%s: %s", home, strerror(errno));
    write_file(text("%s/layers", home), read_file(text("%s/layers", dir)));
    return start(name, detached, once, lock);
}

// ---- looking and ending ----

// each name in dir (a list ending in NULL)
static char **names_in(const char *dir)
{
    char **v = calloc(1, sizeof(*v));
    DIR *d = opendir(dir);
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
        if (e->d_name[0] != '.')
            v = append(v, text("%s", e->d_name));
    if (d != NULL)
        closedir(d);
    return v;
}

static int state_of(const char *name, char address[64])
{
    char *s = read_file(text(RUN "/%s/state", name));
    int pid = -1;
    if (s != NULL)
        sscanf(s, "%d %63s", &pid, address);
    return pid;
}

static void ps(bool stats)
{
    printf(stats ? "%-16s %10s %10s %6s %10s %12s\n" : "%-16s %-10s %-14s %s\n", "NAME", stats ? "MEMORY" : "STATE", stats ? "LIMIT" : "ADDRESS",
           stats ? "TASKS" : "IMAGE", "CPU s", "DISK");
    for (char **n = names_in(STORE "/containers"); *n != NULL; n++)
    {
        char address[64] = "-";
        bool on = running(*n);
        int pid = on ? state_of(*n, address) : -1;
        if (!stats)
        {
            char *s = read_file(text("%s/status", home_of(*n))), *cf = read_file(text("%s/config.json", home_of(*n)));
            struct json *c = cf != NULL ? json_parse(cf) : NULL;
            printf("%-16s %-10s %-14s %s\n", *n, on ? "running" : s != NULL ? text("ended %d", atoi(s)) : "-", address, json_text(c, "annotations.velos/image", "-"));
            continue;
        }
        struct sys_group g;
        long fd = pid > 0 ? RAW2(SYS_GROUP, SYS_GROUP_OPEN, pid) : -1;
        if (fd >= 0 && RAW3(SYS_GROUP, SYS_GROUP_GET, fd, &g) == 0)
            printf("%-16s %9lluK %10s %6llu %10.2f %11lluK\n", *n, (unsigned long long)g.memory / 1024, g.memory_max == 0 ? "-" : text("%lluK", (unsigned long long)g.memory_max / 1024),
                   (unsigned long long)g.tasks, (double)g.cpu_ns / 1e9, (unsigned long long)g.disk / 1024);
        if (fd >= 0)
            close((int)fd);
    }
}

static void known(const char *name)
{
    if (!plain(name, "") || access(home_of(name), F_OK) != 0)
        fail("no container %s", name);
}

static bool wait_end(const char *name, int seconds)
{
    for (int i = 0; i < seconds * 20 && access(home_of(name), F_OK) == 0 && running(name); i++)
        usleep(50000);
    return access(home_of(name), F_OK) != 0 || !running(name);
}

static void stop(const char *name)
{
    char address[64];
    known(name);
    int pid = running(name) ? state_of(name, address) : -1;
    if (pid <= 0)
        return;
    long fd = RAW2(SYS_GROUP, SYS_GROUP_OPEN, pid);
    kill(pid, SIGTERM);
    if (!wait_end(name, 10) && fd >= 0)
        RAW4(SYS_GROUP, SYS_GROUP_KILL, fd, 0, SIGKILL);
    if (!wait_end(name, 10))
        fail("%s does not end", name);
    if (fd >= 0)
        close((int)fd);
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "";
    char address[64];
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (geteuid() != 0 && *cmd != '\0')
        fail("only root runs containers");
    umask(022);
    if (strcmp(cmd, "pull") == 0 && argc == 3)
        return pull(argv[2]), 0;
    if (strcmp(cmd, "import") == 0 && argc >= 4)
        return import(argv[2], argv[3], argv + 4), 0;
    if (strcmp(cmd, "run") == 0)
        return run(argc - 2, argv + 2);
    if (strcmp(cmd, "start") == 0 && argc == 3)
    {
        known(argv[2]);
        int lock = lock_container(argv[2]);
        if (lock < 0)
            fail("%s is running", argv[2]);
        return start(argv[2], true, false, lock);
    }
    if (strcmp(cmd, "bundle") == 0 && argc == 4)
    {
        char dir[4096];
        if (!plain(argv[3], "") || realpath(argv[2], dir) == NULL)
            fail("%s: no such bundle, or %s is no name", argv[2], argv[3]);
        make_dirs(STORE "/containers");
        if (mkdir(home_of(argv[3]), 0700) < 0)
            fail("%s: %s", argv[3], strerror(errno));
        write_file(text("%s/bundle", home_of(argv[3])), dir);
        return start(argv[3], false, true, lock_container(argv[3]));
    }
    if ((strcmp(cmd, "ps") == 0 || strcmp(cmd, "stats") == 0) && argc == 2)
        return ps(cmd[1] == 't'), 0;
    if (strcmp(cmd, "images") == 0 && argc == 2)
    {
        for (char **n = names_in(STORE "/images"); *n != NULL; n++)
        {
            for (char *s = *n; *s; s++)
                *s = *s == '!' ? '/' : *s;
            puts(*n);
        }
        return 0;
    }
    if (strcmp(cmd, "logs") == 0 && argc == 3)
    {
        known(argv[2]);
        char *log = read_file(text("%s/log", home_of(argv[2])));
        fputs(log != NULL ? log : "", stdout);
        return 0;
    }
    if (strcmp(cmd, "stop") == 0 && argc >= 3)
    {
        for (int i = 2; i < argc; i++)
            stop(argv[i]);
        return 0;
    }
    if (strcmp(cmd, "kill") == 0 && (argc == 3 || argc == 4))
    {
        known(argv[2]);
        int pid = running(argv[2]) ? state_of(argv[2], address) : -1, sig = argc == 4 ? atoi(argv[3]) : SIGKILL;
        if (pid <= 0 || kill(pid, sig) < 0)
            fail("%s: %s", argv[2], pid <= 0 ? "is not running" : strerror(errno));
        return 0;
    }
    if (strcmp(cmd, "rm") == 0 && argc >= 3)
    {
        for (int i = 2; i < argc; i++)
        {
            known(argv[i]);
            if (running(argv[i]))
                fail("%s is running: vrun stop %s", argv[i], argv[i]);
            remove_tree(home_of(argv[i]));
        }
        return 0;
    }
    if (strcmp(cmd, "rmi") == 0 && argc >= 3)
    {
        for (int i = 2; i < argc; i++)
        {
            if (access(image_dir(argv[i]), F_OK) != 0)
                fail("no image %s", argv[i]);
            remove_tree(image_dir(argv[i]));
        }
        // layers no image and no container is made of
        for (char **l = names_in(STORE "/layers"); *l != NULL; l++)
        {
            bool used = false;
            for (int k = 0; k < 2; k++)
                for (char *base = k == 0 ? STORE "/images" : STORE "/containers", **n = names_in(base); *n != NULL && !used; n++)
                {
                    char *list = read_file(text("%s/%s/layers", base, *n));
                    used = list != NULL && strstr(list, *l) != NULL;
                }
            if (!used)
                remove_tree(text(STORE "/layers/%s", *l));
        }
        return 0;
    }
    fprintf(stderr, "usage: vrun pull|import|run|start|bundle|ps|images|logs|stop|kill|rm|rmi|stats ...\n");
    return 2;
}
