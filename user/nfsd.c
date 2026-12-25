// nfsd (M58a): folders for other machines, over NFS version 3 on TCP port 2049 (and the port mapper's 111, so that clients find it).
//   nfsd [EXPORTS]       /etc/exports, a line for each folder:   PATH CLIENTS USER [ro]      /srv/films 192.168.1.0/24 user ro
// On a Linux client: mount -t nfs -o vers=3,nolock MACHINE:/srv/films /mnt
// What NFS 3 says about who asks is only a claim, so it is ignored: everybody from CLIENTS gets USER's rights, no more. Each
// folder has a process of its own, which runs as USER and has the folder as its root; the one that talks to the network can't
// open files at all. docs/DESIGN.md, "How M58a works"
// shortcut: no locks between machines (NLM; mount with nolock), one request at a time in each folder, no NFS 4
#include <arpa/inet.h>
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include "raw_syscall.h"

#define NFS_PORT 2049
#define MAX_IO (256 * 1024)
#define MAX_RECORD (MAX_IO + 4096)
#define MAX_EXPORTS 32
#define MAX_CONNS 64
#define FH_SIZE 20 // which start of the server, which file, which folder

enum { PMAP = 100000, NFS = 100003, MOUNT = 100005 };
enum { P_GETATTR = 1, P_SETATTR, P_LOOKUP, P_ACCESS, P_READLINK, P_READ, P_WRITE, P_CREATE, P_MKDIR, P_SYMLINK, P_MKNOD, P_REMOVE, P_RMDIR,
       P_RENAME, P_LINK, P_READDIR, P_READDIRPLUS, P_FSSTAT, P_FSINFO, P_PATHCONF, P_COMMIT };
enum { E_STALE = 70, E_BADHANDLE = 10001, E_NOTSUPP = 10004, E_TOOSMALL = 10005, E_SERVERFAULT = 10006 };

struct export { char path[PATH_MAX], user[64]; uint32_t net, mask; bool ro; int worker; pthread_mutex_t lock; };
static struct export exports[MAX_EXPORTS];
static int nexports;

// ---- XDR: 4-byte big-endian words ----

struct xdr { uint8_t *at, *end; bool bad; };

static uint32_t get(struct xdr *x)
{
    uint32_t v;
    if (x->end - x->at < 4)
        return x->bad = true, 0;
    memcpy(&v, x->at, 4);
    x->at += 4;
    return ntohl(v);
}

static uint64_t get64(struct xdr *x)
{
    uint64_t high = get(x);
    return high << 32 | get(x);
}

// n bytes that follow, and what pads them
static uint8_t *get_bytes(struct xdr *x, uint32_t n)
{
    uint8_t *p = x->at;
    if (x->bad || (size_t)(x->end - x->at) < (((size_t)n + 3) & ~3ul))
        return x->bad = true, NULL;
    x->at += (n + 3) & ~3u;
    return p;
}

static bool get_text(struct xdr *x, char *out, size_t size)
{
    uint32_t n = get(x);
    uint8_t *p = n < size ? get_bytes(x, n) : NULL;
    if (p == NULL || memchr(p, '\0', n) != NULL)
        return !(x->bad = true);
    memcpy(out, p, n);
    out[n] = '\0';
    return true;
}

static void put(struct xdr *x, uint32_t v)
{
    v = htonl(v);
    if (x->end - x->at < 4)
        x->bad = true;
    else
        memcpy(x->at, &v, 4), x->at += 4;
}

static void put64(struct xdr *x, uint64_t v)
{
    put(x, (uint32_t)(v >> 32));
    put(x, (uint32_t)v);
}

static void put_bytes(struct xdr *x, const void *data, uint32_t n)
{
    size_t whole = ((size_t)n + 3) & ~3ul;
    put(x, n);
    if ((size_t)(x->end - x->at) < whole)
    {
        x->bad = true;
        return;
    }
    memset(x->at + n, 0, whole - n);
    memmove(x->at, data, n);
    x->at += whole;
}

static bool read_all(int fd, void *buf, size_t n)
{
    for (uint8_t *p = buf; n > 0;)
    {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return false;
        p += r, n -= (size_t)r;
    }
    return true;
}

static bool write_all(int fd, const void *buf, size_t n)
{
    for (const uint8_t *p = buf; n > 0;)
    {
        ssize_t r = write(fd, p, n);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return false;
        p += r, n -= (size_t)r;
    }
    return true;
}

// ---- a folder's own process ----
// A handle names an entry of this table, which is where the file was last seen. The folder itself is number 0 in every run of the
// server, others only in this one: a client that comes back with an older one hears "stale" and looks the file up again.

static struct file { char *path; uint32_t next; } *files;
static uint32_t nfiles, room, buckets[1 << 14]; // chains by path, 0 ends them (nobody looks for "/")
static uint64_t run; // this start of the server
static int me;       // which folder
static bool read_only;

static uint32_t hash(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++)
        h = (h ^ (uint8_t)*s) * 16777619u;
    return h % (sizeof(buckets) / sizeof(buckets[0]));
}

static uint32_t number_of(const char *path)
{
    if (strcmp(path, "/") == 0)
        return 0;
    uint32_t *head = &buckets[hash(path)];
    for (uint32_t i = *head; i != 0; i = files[i].next)
        if (strcmp(files[i].path, path) == 0)
            return i;
    if (nfiles == room)
        files = realloc(files, (room = room * 2 + 64) * sizeof(*files));
    if (files == NULL)
        exit(1);
    files[nfiles] = (struct file){ strdup(path), *head };
    return *head = nfiles++;
}

static void unchain(uint32_t n)
{
    for (uint32_t *at = &buckets[hash(files[n].path)]; *at != 0; at = &files[*at].next)
        if (*at == n)
        {
            *at = files[n].next;
            return;
        }
}

// what was below from is below to now; what was at to is gone
static void renamed(const char *from, const char *to)
{
    size_t n = strlen(from);
    for (uint32_t i = 1; i < nfiles; i++) // shortcut: all of them; an index by directory if renames get slow with many files
    {
        char path[PATH_MAX];
        if (strcmp(files[i].path, to) == 0)
        {
            unchain(i);
            files[i].path[0] = '\0';
        }
        else if (strncmp(files[i].path, from, n) == 0 && (files[i].path[n] == '/' || files[i].path[n] == '\0')
                 && snprintf(path, sizeof(path), "%s%s", to, files[i].path + n) < PATH_MAX)
        {
            unchain(i);
            free(files[i].path);
            files[i].path = strdup(path);
            uint32_t *head = &buckets[hash(path)];
            files[i].next = *head;
            *head = i;
        }
    }
}

static void put_handle(struct xdr *x, const char *path)
{
    uint32_t n = number_of(path);
    uint64_t r = n == 0 ? 0 : run;
    uint8_t h[FH_SIZE] = { [16] = (uint8_t)me };
    memcpy(h, &r, 8);
    memcpy(h + 8, &n, 4);
    put_bytes(x, h, FH_SIZE);
}

// a handle's path, or NULL and why in *status
static const char *get_handle(struct xdr *x, uint32_t *status)
{
    uint32_t len = get(x), n;
    uint64_t r;
    uint8_t *h = len == FH_SIZE ? get_bytes(x, len) : NULL;
    *status = E_BADHANDLE;
    if (h == NULL)
        return NULL;
    memcpy(&r, h, 8);
    memcpy(&n, h + 8, 4);
    *status = E_STALE;
    if (r != (n == 0 ? 0 : run) || n >= nfiles || files[n].path[0] == '\0')
        return NULL;
    *status = 0;
    return files[n].path;
}

// what NFS calls errno; most have Unix's numbers
static uint32_t status_of(int err)
{
    switch (err)
    {
    case 0: case EPERM: case ENOENT: case EIO: case ENXIO: case EACCES: case EEXIST: case EXDEV: case ENODEV: case ENOTDIR: case EISDIR:
    case EINVAL: case EFBIG: case ENOSPC: case EROFS: case EMLINK:
        return (uint32_t)err;
    case ENAMETOOLONG: return 63;
    case ENOTEMPTY: return 66;
    case EDQUOT: return 69;
    case EOPNOTSUPP: return E_NOTSUPP;
    }
    return EIO;
}

static int join(char *out, const char *dir, const char *name)
{
    if (name[0] == '\0' || strchr(name, '/') != NULL)
        return EINVAL;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
    {
        snprintf(out, PATH_MAX, "%s", dir);
        char *slash = strrchr(out, '/');
        if (name[1] == '.')
            slash[slash == out] = '\0';
        return 0;
    }
    return snprintf(out, PATH_MAX, "%s/%s", strcmp(dir, "/") == 0 ? "" : dir, name) < PATH_MAX ? 0 : ENAMETOOLONG;
}

static void put_time(struct xdr *x, const struct timespec *t)
{
    put(x, (uint32_t)t->tv_sec);
    put(x, (uint32_t)t->tv_nsec);
}

static void put_stat(struct xdr *x, const struct stat *st)
{
    put(x, S_ISDIR(st->st_mode) ? 2 : S_ISLNK(st->st_mode) ? 5 : S_ISBLK(st->st_mode) ? 3 : S_ISCHR(st->st_mode) ? 4 : S_ISSOCK(st->st_mode) ? 6 : S_ISFIFO(st->st_mode) ? 7 : 1);
    put(x, st->st_mode & 07777);
    put(x, (uint32_t)st->st_nlink);
    put(x, st->st_uid);
    put(x, st->st_gid);
    put64(x, (uint64_t)st->st_size);
    put64(x, (uint64_t)st->st_blocks * 512);
    put64(x, 0);
    put64(x, st->st_dev);
    put64(x, st->st_ino);
    put_time(x, &st->st_atim);
    put_time(x, &st->st_mtim);
    put_time(x, &st->st_ctim);
}

// "attributes follow", if there are any
static void put_attr(struct xdr *x, const char *path)
{
    struct stat st;
    bool there = path != NULL && lstat(path, &st) == 0;
    put(x, there);
    if (there)
        put_stat(x, &st);
}

// how it was before (the few numbers a client compares) and how it is now
static void put_change(struct xdr *x, const struct stat *before, const char *path)
{
    put(x, before != NULL && before->st_nlink != 0);
    if (before != NULL && before->st_nlink != 0)
    {
        put64(x, (uint64_t)before->st_size);
        put_time(x, &before->st_mtim);
        put_time(x, &before->st_ctim);
    }
    put_attr(x, path);
}

struct set { bool mode_given, size_given, times; uint32_t mode; uint64_t size; struct timespec t[2]; };

static void get_set(struct xdr *x, struct set *s)
{
    *s = (struct set){ 0 };
    if ((s->mode_given = get(x)))
        s->mode = get(x) & 07777;
    for (int i = 0; i < 2; i++) // owner and group: only root could
        if (get(x))
            get(x);
    if ((s->size_given = get(x)))
        s->size = get64(x);
    for (int i = 0; i < 2; i++)
    {
        uint32_t how = get(x); // 0: no change, 1: now, 2: the client's
        s->t[i].tv_nsec = how == 0 ? UTIME_OMIT : UTIME_NOW;
        if (how == 2)
        {
            s->t[i].tv_sec = get(x);
            s->t[i].tv_nsec = get(x);
        }
        s->times |= how != 0;
    }
}

static int apply(const char *path, const struct set *s)
{
    struct stat st;
    if (lstat(path, &st) < 0)
        return errno;
    if (S_ISLNK(st.st_mode))
        return 0; // a link has none of these here, and its target isn't meant
    if (s->mode_given && chmod(path, s->mode & 01777) < 0) // no setuid programs from a network
        return errno;
    if (s->size_given && (s->size > INT64_MAX || truncate(path, (off_t)s->size) < 0))
        return s->size > INT64_MAX ? EFBIG : errno;
    return s->times && utimensat(AT_FDCWD, path, s->t, 0) < 0 ? errno : 0;
}

// files stay open for a while: each read and write names its file anew
static struct { char *path; int fd; bool writes; uint64_t used; } opened[16];
static uint64_t uses;

static void close_file(const char *path) // NULL: all
{
    for (int i = 0; i < 16; i++)
        if (opened[i].path != NULL && (path == NULL || strcmp(opened[i].path, path) == 0))
        {
            close(opened[i].fd);
            free(opened[i].path);
            opened[i].path = NULL;
        }
}

static int open_file(const char *path, bool writes)
{
    struct stat a, b;
    int oldest = 0;
    for (int i = 0; i < 16; i++)
    {
        if (opened[i].path != NULL && opened[i].writes == writes && strcmp(opened[i].path, path) == 0)
        {
            if (stat(path, &a) == 0 && fstat(opened[i].fd, &b) == 0 && a.st_ino == b.st_ino && a.st_dev == b.st_dev)
                return opened[i].used = ++uses, opened[i].fd;
            close_file(path); // another file has its name now
        }
        if (opened[i].path == NULL || (opened[oldest].path != NULL && opened[i].used < opened[oldest].used))
            oldest = i;
    }
    if (lstat(path, &a) == 0 && !S_ISREG(a.st_mode))
        return errno = S_ISDIR(a.st_mode) ? EISDIR : EINVAL, -1;
    int fd = open(path, (writes ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 && writes)
        fd = open(path, O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (opened[oldest].path != NULL)
    {
        close(opened[oldest].fd);
        free(opened[oldest].path);
    }
    opened[oldest].path = strdup(path);
    opened[oldest].fd = fd;
    opened[oldest].writes = writes;
    opened[oldest].used = ++uses;
    return fd;
}

// directories being listed: read once, at the first request, so that what a client deletes on the way doesn't move the rest
struct name { char *name; uint64_t ino; };
static struct list { char *path; struct name *names; uint32_t n; uint64_t used; } lists[8];

static struct list *listing(const char *path, bool anew)
{
    struct list *l = &lists[0];
    for (int i = 0; i < 8; i++)
    {
        if (lists[i].path != NULL && strcmp(lists[i].path, path) == 0)
        {
            l = &lists[i];
            if (!anew)
                return l->used = ++uses, l;
            break;
        }
        if (lists[i].used < l->used)
            l = &lists[i];
    }
    DIR *d = opendir(path);
    if (d == NULL)
        return NULL;
    for (uint32_t i = 0; i < l->n; i++)
        free(l->names[i].name);
    free(l->names);
    free(l->path);
    *l = (struct list){ .path = strdup(path), .used = ++uses };
    uint32_t space = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;)
    {
        if (l->n == space)
            l->names = realloc(l->names, (space = space * 2 + 64) * sizeof(*l->names));
        if (l->names == NULL)
            exit(1);
        l->names[l->n++] = (struct name){ strdup(e->d_name), e->d_ino };
    }
    closedir(d);
    return l;
}

static void do_readdir(struct xdr *in, struct xdr *out, const char *path, bool plus)
{
    uint64_t cookie = get64(in);
    get64(in); // the verifier: ours is always 0
    uint32_t most = get(in), all = plus ? get(in) : most;
    struct list *l = in->bad ? NULL : listing(path, cookie == 0);
    if (l == NULL)
    {
        put(out, in->bad ? EINVAL : status_of(errno));
        put_attr(out, path);
        return;
    }
    put(out, 0);
    put_attr(out, path);
    put64(out, 0);
    uint8_t *start = out->at, *limit = out->end;
    if (all > 128 && all - 128 < (size_t)(limit - start))
        limit = start + all - 128;
    for (; cookie < l->n; cookie++)
    {
        struct xdr entry = { out->at, limit - 8, false }; // two words end the list
        struct name *e = &l->names[cookie];
        char at[PATH_MAX];
        struct stat st;
        bool there = plus && join(at, path, e->name) == 0 && lstat(at, &st) == 0;
        put(&entry, 1);
        put64(&entry, there ? st.st_ino : e->ino);
        put_bytes(&entry, e->name, (uint32_t)strlen(e->name));
        put64(&entry, cookie + 1);
        if (plus)
        {
            put(&entry, there);
            if (there)
                put_stat(&entry, &st);
            put(&entry, there);
            if (there)
                put_handle(&entry, at);
        }
        if (entry.bad)
            break;
        out->at = entry.at;
    }
    if (out->at == start && cookie < l->n)
    {
        out->at = start - 8 - 4; // not even one: take the answer back
        out->bad = true;
        return;
    }
    put(out, 0);
    put(out, cookie >= l->n);
}

static void nfs_answer(uint32_t proc, struct xdr *in, struct xdr *out)
{
    char name[NAME_MAX + 1], a[PATH_MAX], b[PATH_MAX], path[PATH_MAX];
    uint32_t status;
    struct stat st, before = { 0 };
    const char *p = get_handle(in, &status);
    if (p != NULL)
        snprintf(path, sizeof(path), "%s", p); // the table may move
    int err = 0;
    bool changes = proc == P_SETATTR || (proc >= P_WRITE && proc <= P_LINK) || proc == P_COMMIT;
    if (p != NULL && changes && proc != P_COMMIT && read_only)
        status = EROFS;
    if (p != NULL && status == 0 && changes)
        lstat(path, &before);
    if (status != 0)
    {
        put(out, status);
        int empty = proc == P_GETATTR ? 0 : proc == P_LINK ? 3 : proc == P_RENAME ? 4 : changes ? 2 : 1; // "nothing follows", for each attribute
        for (int i = 0; i < empty; i++)
            put(out, 0);
        return;
    }
    switch (proc)
    {
    case P_GETATTR:
        if (lstat(path, &st) < 0)
            put(out, errno == ENOENT ? E_STALE : status_of(errno));
        else
            put(out, 0), put_stat(out, &st);
        return;
    case P_SETATTR:
    {
        struct set s;
        get_set(in, &s);
        if (get(in) && !in->bad) // only if nobody changed it since
        {
            struct timespec t = { .tv_sec = get(in) };
            t.tv_nsec = get(in);
            if ((uint32_t)before.st_ctim.tv_sec != (uint32_t)t.tv_sec || before.st_ctim.tv_nsec != t.tv_nsec)
                err = -1;
        }
        put(out, err < 0 ? 10002 : in->bad ? EINVAL : status_of(apply(path, &s)));
        put_change(out, &before, path);
        return;
    }
    case P_LOOKUP:
        if (!get_text(in, name, sizeof(name)))
            err = ENAMETOOLONG;
        else if ((err = join(a, path, name)) == 0 && lstat(a, &st) < 0)
            err = errno;
        put(out, status_of(err));
        if (err == 0)
            put_handle(out, a), put_attr(out, a);
        put_attr(out, path);
        return;
    case P_ACCESS:
    {
        uint32_t want = get(in), may = 0;
        if (lstat(path, &st) < 0)
        {
            put(out, status_of(errno));
            put_attr(out, NULL);
            return;
        }
        bool link = S_ISLNK(st.st_mode);
        if (link || access(path, R_OK) == 0)
            may |= 1; // read
        if (link || access(path, X_OK) == 0)
            may |= S_ISDIR(st.st_mode) ? 2 : 0x20; // look up, or run
        if (!read_only && !link && access(path, W_OK) == 0)
            may |= 4 | 8 | (S_ISDIR(st.st_mode) ? 0x10 : 0); // modify, extend, delete in it
        put(out, 0);
        put_attr(out, path);
        put(out, want & may);
        return;
    }
    case P_READLINK:
    {
        ssize_t n = readlink(path, a, sizeof(a));
        put(out, n < 0 ? status_of(errno) : 0);
        put_attr(out, path);
        if (n >= 0)
            put_bytes(out, a, (uint32_t)n);
        return;
    }
    case P_READ:
    {
        uint64_t at = get64(in);
        uint32_t want = get(in);
        int fd = open_file(path, false);
        want = want < MAX_IO ? want : MAX_IO;
        uint8_t *status_at = out->at;
        put(out, 0);
        put_attr(out, path);
        // the numbers come before the data: it is read to its place, and they follow once known
        uint8_t *numbers = out->at;
        ssize_t n = fd < 0 ? -1 : at > INT64_MAX ? 0 : pread(fd, numbers + 12, want, (off_t)at);
        if (n < 0)
        {
            out->at = status_at;
            put(out, status_of(errno));
            put_attr(out, path);
            return;
        }
        put(out, (uint32_t)n);
        put(out, fstat(fd, &st) == 0 && at + (uint64_t)n >= (uint64_t)st.st_size);
        put_bytes(out, numbers + 12, (uint32_t)n);
        return;
    }
    case P_WRITE:
    {
        uint64_t at = get64(in);
        uint32_t want = get(in), stable = get(in), len = get(in);
        uint8_t *data = get_bytes(in, len);
        int fd = data == NULL ? (errno = EINVAL, -1) : open_file(path, true);
        ssize_t n = fd < 0 ? -1 : at > INT64_MAX ? (errno = EFBIG, -1) : pwrite(fd, data, want < len ? want : len, (off_t)at);
        if (n >= 0 && stable != 0 && fsync(fd) < 0)
            n = -1;
        put(out, n < 0 ? status_of(errno) : 0);
        put_change(out, &before, path);
        if (n >= 0)
            put(out, (uint32_t)n), put(out, stable != 0 ? 2 : 0), put64(out, run); // another run: what wasn't committed is sent again
        return;
    }
    case P_CREATE:
    case P_MKDIR:
    case P_SYMLINK:
    case P_MKNOD:
    {
        struct set s = { 0 };
        uint32_t how = 0;
        uint64_t mark = 0;
        if (!get_text(in, name, sizeof(name)))
            err = ENAMETOOLONG;
        else if (proc == P_CREATE && (how = get(in)) == 2)
            mark = get64(in);
        else if (proc != P_MKNOD)
            get_set(in, &s);
        if (err == 0 && proc == P_SYMLINK && !get_text(in, b, sizeof(b)))
            err = ENAMETOOLONG;
        if (err == 0 && in->bad)
            err = EINVAL;
        if (err == 0)
            err = join(a, path, name);
        // shortcut: no pipes, sockets and devices from a client
        if (err == 0 && proc == P_MKNOD)
            err = EOPNOTSUPP;
        else if (err == 0 && proc == P_MKDIR)
            err = mkdir(a, s.mode_given ? s.mode & 01777 : 0755) < 0 ? errno : 0;
        else if (err == 0 && proc == P_SYMLINK)
            err = symlink(b, a) < 0 ? errno : 0;
        else if (err == 0)
        {
            int fd = open(a, O_WRONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK | (how != 0 ? O_EXCL : 0), s.mode_given ? s.mode & 0777 : 0644);
            // an exclusive one asked for twice, because its answer got lost, is told by the times it was given
            s.t[0].tv_sec = (time_t)(mark >> 32 & 0x7FFFFFFF);
            s.t[1].tv_sec = (time_t)(mark & 0x7FFFFFFF);
            if (fd < 0)
                err = errno;
            else
                close(fd);
            if (how == 2 && err == EEXIST && lstat(a, &st) == 0 && st.st_atim.tv_sec == s.t[0].tv_sec && st.st_mtim.tv_sec == s.t[1].tv_sec && st.st_size == 0)
                err = 0;
            else if (err == 0)
                err = how == 2 ? (utimensat(AT_FDCWD, a, s.t, 0) < 0 ? errno : 0) : (s.mode_given = false, apply(a, &s));
        }
        put(out, status_of(err));
        if (err == 0)
            put(out, 1), put_handle(out, a), put_attr(out, a);
        put_change(out, &before, path);
        return;
    }
    case P_REMOVE:
    case P_RMDIR:
        err = !get_text(in, name, sizeof(name)) ? ENAMETOOLONG : join(a, path, name);
        if (err == 0 && (proc == P_REMOVE ? unlink(a) : rmdir(a)) < 0)
            err = errno;
        if (err == 0)
            close_file(a);
        put(out, status_of(err));
        put_change(out, &before, path);
        return;
    case P_RENAME:
    {
        char to[PATH_MAX] = "";
        struct stat before_to = { 0 };
        err = !get_text(in, name, sizeof(name)) ? ENAMETOOLONG : join(a, path, name);
        const char *q = err == 0 ? get_handle(in, &status) : NULL;
        if (q != NULL)
        {
            snprintf(to, sizeof(to), "%s", q);
            lstat(to, &before_to);
            err = !get_text(in, name, sizeof(name)) ? ENAMETOOLONG : join(b, to, name);
            if (err == 0 && rename(a, b) < 0)
                err = errno;
            if (err == 0 && strcmp(a, b) != 0)
                close_file(NULL), renamed(a, b);
        }
        put(out, q == NULL && err == 0 ? status : status_of(err));
        put_change(out, &before, path);
        put_change(out, &before_to, q != NULL ? to : NULL);
        return;
    }
    case P_LINK: // path: the file; then the directory
    {
        char to[PATH_MAX] = "";
        const char *q = get_handle(in, &status);
        before = (struct stat){ 0 };
        if (q != NULL)
        {
            snprintf(to, sizeof(to), "%s", q);
            lstat(to, &before);
            err = !get_text(in, name, sizeof(name)) ? ENAMETOOLONG : join(b, to, name);
            if (err == 0 && link(path, b) < 0)
                err = errno;
        }
        put(out, q == NULL ? status : status_of(err));
        put_attr(out, path);
        put_change(out, &before, q != NULL ? to : NULL);
        return;
    }
    case P_READDIR:
    case P_READDIRPLUS:
    {
        uint8_t *start = out->at;
        do_readdir(in, out, path, proc == P_READDIRPLUS);
        if (out->bad)
        {
            out->at = start;
            out->bad = false;
            put(out, E_TOOSMALL);
            put(out, 0);
        }
        return;
    }
    case P_FSSTAT:
    {
        struct statvfs v;
        err = statvfs(path, &v) < 0 ? errno : 0;
        put(out, status_of(err));
        put_attr(out, path);
        if (err != 0)
            return;
        put64(out, (uint64_t)v.f_blocks * v.f_frsize);
        put64(out, (uint64_t)v.f_bfree * v.f_frsize);
        put64(out, (uint64_t)v.f_bavail * v.f_frsize);
        put64(out, v.f_files);
        put64(out, v.f_ffree);
        put64(out, v.f_ffree);
        put(out, 0);
        return;
    }
    case P_FSINFO:
        put(out, 0);
        put_attr(out, path);
        for (int i = 0; i < 2; i++) // reads, then writes: at most, best, in steps of
            put(out, MAX_IO), put(out, MAX_IO), put(out, 4096);
        put(out, 65536); // directories
        put64(out, INT64_MAX);
        put(out, 0), put(out, 1); // times to the nanosecond
        put(out, 0x1B); // links, symlinks, the same everywhere, times can be set
        return;
    case P_PATHCONF:
        put(out, 0);
        put_attr(out, path);
        put(out, 32000);
        put(out, NAME_MAX);
        put(out, 1), put(out, 1), put(out, 0), put(out, 1); // too long names are refused, only root gives files away, case matters
        return;
    case P_COMMIT:
    {
        int fd = open_file(path, true);
        put(out, fd < 0 || fsync(fd) < 0 ? status_of(errno) : 0);
        put_change(out, &before, path);
        put64(out, run);
        return;
    }
    }
}

// requests come as length, procedure, arguments; answers go as length, results
static int worker(int fd)
{
    static uint8_t in[MAX_RECORD], out[MAX_RECORD];
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    run = ((uint64_t)t.tv_sec << 20 ^ (uint64_t)t.tv_nsec >> 10) | 1;
    umask(0); // the client's program has taken its own off
    files = malloc((room = 64) * sizeof(*files));
    files[nfiles++] = (struct file){ "/", 0 };
    uint32_t head[2];
    while (read_all(fd, head, 8) && head[0] <= sizeof(in) && read_all(fd, in, head[0]))
    {
        struct xdr from = { in, in + head[0], false }, to = { out + 4, out + sizeof(out), false };
        nfs_answer(head[1], &from, &to);
        uint32_t len = to.bad ? 0 : (uint32_t)(to.at - out - 4);
        memcpy(out, &len, 4);
        if (!write_all(fd, out, len + 4))
            break;
    }
    return 0;
}

// ---- the network ----

static bool allowed(const struct export *e, uint32_t from)
{
    return (from & e->mask) == e->net;
}

// one call: its answer after the RPC header, or false for "no such procedure"
static bool answer(uint32_t prog, uint32_t proc, struct xdr *in, struct xdr *out, uint32_t from)
{
    char path[PATH_MAX];
    if (proc == 0)
        return true;
    if (prog == PMAP)
    {
        if (proc != 3)
            return false;
        uint32_t what = get(in);
        get(in);
        put(out, (what == NFS || what == MOUNT) && get(in) == IPPROTO_TCP ? NFS_PORT : 0);
        return true;
    }
    if (prog == MOUNT)
    {
        switch (proc)
        {
        case 1: // mount
            if (!get_text(in, path, sizeof(path)))
                path[0] = '\0';
            for (size_t n = strlen(path); n > 1 && path[n - 1] == '/'; n--)
                path[n - 1] = '\0';
            for (int i = 0; i < nexports; i++)
                if (allowed(&exports[i], from) && strcmp(exports[i].path, path) == 0)
                {
                    uint8_t h[FH_SIZE] = { [16] = (uint8_t)i };
                    put(out, 0);
                    put_bytes(out, h, FH_SIZE);
                    put(out, 1);
                    put(out, 1); // AUTH_SYS
                    return true;
                }
            put(out, EACCES); // also if there is no such folder: who may not have it needn't know
            return true;
        case 2: // the list of mounts, which nobody keeps
            put(out, 0);
            return true;
        case 3:
        case 4:
            return true;
        case 5: // the list of folders
            for (int i = 0; i < nexports; i++)
                if (allowed(&exports[i], from))
                {
                    put(out, 1);
                    put_bytes(out, exports[i].path, (uint32_t)strlen(exports[i].path));
                    put(out, 0);
                }
            put(out, 0);
            return true;
        }
        return false;
    }
    if (proc > P_COMMIT)
        return false;
    // the handle at the front says whose it is
    int i = in->end - in->at >= 4 + FH_SIZE ? in->at[4 + 16] : MAX_EXPORTS;
    if (i >= nexports || !allowed(&exports[i], from))
    {
        put(out, i >= nexports ? E_BADHANDLE : EACCES);
        for (int k = 0; k < 4; k++) // enough for every procedure; what is too much is ignored
            put(out, 0);
        return true;
    }
    struct export *e = &exports[i];
    uint32_t head[2] = { (uint32_t)(in->end - in->at), proc }, len = 0;
    pthread_mutex_lock(&e->lock);
    bool ok = write_all(e->worker, head, 8) && write_all(e->worker, in->at, head[0]) && read_all(e->worker, &len, 4)
        && len <= (size_t)(out->end - out->at) && read_all(e->worker, out->at, len);
    pthread_mutex_unlock(&e->lock);
    if (!ok)
        exit(1); // a folder's process is gone: vsvc starts everything again
    out->at += len;
    out->bad = len == 0;
    return true;
}

static int nconns;

static void *serve(void *arg)
{
    int s = (int)(intptr_t)arg;
    uint8_t *in = malloc(MAX_RECORD), *out = malloc(MAX_RECORD);
    struct sockaddr_in6 peer;
    socklen_t n = sizeof(peer);
    uint32_t from = 0;
    getpeername(s, (struct sockaddr *)&peer, &n);
    from = ntohl(((struct sockaddr_in *)&peer)->sin_addr.s_addr);
    for (; in != NULL && out != NULL;)
    {
        uint32_t len = 0, mark = 0;
        while (!(mark & 0x80000000)) // a record may come in pieces
        {
            if (!read_all(s, &mark, 4) || ((mark = ntohl(mark)) & 0x7FFFFFFF) > MAX_RECORD - len || !read_all(s, in + len, mark & 0x7FFFFFFF))
                goto out;
            len += mark & 0x7FFFFFFF;
        }
        struct xdr x = { in, in + len, false }, to = { out + 4, out + MAX_RECORD, false };
        uint32_t id = get(&x), type = get(&x), rpc = get(&x), prog = get(&x), version = get(&x), proc = get(&x);
        for (int i = 0; i < 2; i++) // who asks, and a proof of it: not believed
            get(&x), get_bytes(&x, get(&x));
        if (x.bad || type != 0 || rpc != 2)
            break;
        uint32_t want = prog == PMAP ? 2 : 3;
        put(&to, id);
        put(&to, 1), put(&to, 0); // an answer, accepted
        put(&to, 0), put(&to, 0);
        if (prog != PMAP && prog != NFS && prog != MOUNT)
            put(&to, 1);
        else if (version != want && proc != 0)
            put(&to, 2), put(&to, want), put(&to, want);
        else
        {
            uint8_t *verdict = to.at;
            put(&to, 0);
            bool known = answer(prog, proc, &x, &to, from);
            if (!known || to.bad)
            {
                to.at = verdict;
                to.bad = false;
                put(&to, known ? 4 : 3); // garbage, or no such procedure
            }
        }
        len = htonl((uint32_t)(to.at - out - 4) | 0x80000000);
        memcpy(out, &len, 4);
        if (!write_all(s, out, (size_t)(to.at - out)))
            break;
    }
out:
    free(in);
    free(out);
    close(s);
    __atomic_sub_fetch(&nconns, 1, __ATOMIC_RELAXED);
    return NULL;
}

static int listen_on(int port)
{
    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(s, 16) < 0)
        return fprintf(stderr, "nfsd: port %d: %s\n", port, strerror(errno)), close(s), -1;
    return s;
}

static void *accept_all(void *arg)
{
    int l = (int)(intptr_t)arg, one = 1;
    for (;;)
    {
        int s = accept(l, NULL, NULL);
        pthread_t t;
        if (s < 0)
        {
            usleep(100000);
            continue;
        }
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (__atomic_add_fetch(&nconns, 1, __ATOMIC_RELAXED) > MAX_CONNS || pthread_create(&t, NULL, serve, (void *)(intptr_t)s) != 0)
        {
            __atomic_sub_fetch(&nconns, 1, __ATOMIC_RELAXED);
            close(s);
        }
        else
            pthread_detach(t);
    }
}

static bool load(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[PATH_MAX + 256], clients[64], more[16];
    if (f == NULL)
        return perror(path), false;
    for (int n = 1; fgets(line, sizeof(line), f) != NULL; n++)
    {
        struct export *e = &exports[nexports];
        struct in_addr a;
        int bits = 32, got;
        if (line[strspn(line, " \t\n")] == '\0' || line[0] == '#')
            continue;
        more[0] = '\0';
        got = nexports < MAX_EXPORTS ? sscanf(line, "%4095s %63s %63s %15s", e->path, clients, e->user, more) : 0;
        char *slash = strchr(clients, '/');
        if (got >= 3 && slash != NULL)
            *slash = '\0', bits = atoi(slash + 1);
        if (got < 3 || e->path[0] != '/' || (got == 4 && strcmp(more, "ro") != 0) || inet_pton(AF_INET, clients, &a) != 1 || bits < 0 || bits > 32)
            return fprintf(stderr, "nfsd: %s, line %d: PATH ADDRESS[/BITS] USER [ro]\n", path, n), fclose(f), false;
        for (size_t k = strlen(e->path); k > 1 && e->path[k - 1] == '/'; k--)
            e->path[k - 1] = '\0';
        e->mask = bits == 0 ? 0 : ~0u << (32 - bits);
        e->net = ntohl(a.s_addr) & e->mask;
        e->ro = got == 4;
        nexports++;
    }
    fclose(f);
    if (nexports == 0)
        fprintf(stderr, "nfsd: %s names no folder\n", path);
    return nexports > 0;
}

// becomes nobody but the user, with root as "/" if it isn't NULL
static bool confine(const char *root, const struct passwd *pw)
{
    return RAW1(SYS_UNSHARE, SYS_CLONE_NEWNS) == 0 && (root == NULL || (RAW2(SYS_PIVOT_ROOT, root, 0) == 0 && chdir("/") == 0))
        && (getuid() != 0 || (setgroups(0, NULL) == 0 && setgid(pw->pw_gid) == 0 && setuid(pw->pw_uid) == 0)) && RAW0(SYS_NO_NEW_PRIVS) == 0;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (!load(argc > 1 ? argv[1] : "/etc/exports"))
        return 1;
    if (getuid() != 0 && RAW0(SYS_NO_NEW_PRIVS) < 0) // then every USER has to be the one who runs it
        return 1;
    int nfs = listen_on(NFS_PORT), pmap = getuid() == 0 ? listen_on(111) : -1;
    if (nfs < 0)
        return 1;
    for (int i = 0; i < nexports; i++)
    {
        int s[2];
        struct passwd *pw = getpwnam(exports[i].user);
        if (pw == NULL || (getuid() != 0 && pw->pw_uid != getuid()) || socketpair(AF_UNIX, SOCK_STREAM, 0, s) < 0)
            return fprintf(stderr, "nfsd: %s: no user %s to act as\n", exports[i].path, exports[i].user), 1;
        if (fork() == 0)
        {
            for (int fd = 3; fd < 256; fd++)
                if (fd != s[1])
                    close(fd);
            me = i;
            read_only = exports[i].ro;
            if (!confine(exports[i].path, pw))
                return fprintf(stderr, "nfsd: %s: %s\n", exports[i].path, strerror(errno)), 1;
            return worker(s[1]);
        }
        close(s[1]);
        exports[i].worker = s[0];
        pthread_mutex_init(&exports[i].lock, NULL);
    }
    struct passwd *nobody = getpwnam("nobody"), us = { .pw_uid = 65534, .pw_gid = 65534 };
    mkdir("/var/empty", 0755);
    if (getuid() == 0 && !confine("/var/empty", nobody != NULL ? nobody : &us))
        return perror("nfsd: /var/empty"), 1;
    printf("nfsd: %d folders\n", nexports);
    fflush(stdout);
    pthread_t t;
    if (pmap >= 0 && pthread_create(&t, NULL, accept_all, (void *)(intptr_t)pmap) != 0)
        return 1;
    accept_all((void *)(intptr_t)nfs);
}
