// dockervm (M60b): Docker, in a small Linux virtual machine of the user's own, as on macOS and Windows.
//   dockervm start | stop | status | log      docker ...  (the same program: starts the machine, then runs Docker's own client)
// The machine is QEMU with a Linux kernel and a read-only disk (/usr/share/dockervm, made by tools/dockervm-image.sh) and a disk for
// images and volumes (~/.local/share/dockervm/data.img). Docker's API is the socket $XDG_RUNTIME_DIR/docker/api.sock, which only
// the user can reach. Published ports open on VEL OS too, and the home directory is in the machine at the same path, so -v works.
// ~/.config/dockervm may say memory=MiB, cpus=N, disk=GiB (when it is made) and share=DIR (more than one line; share= for none).
// docs/DESIGN.md, "How M60b works"
// shortcut: containers' file changes from VEL OS's side cause no inotify events in them, and chown in a shared folder does nothing
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "json.h"
#include "raw_syscall.h"

#define CLIENT "/compat/linux/usr/bin/docker"
#define QEMU "/usr/bin/qemu-system-x86_64"
#define MAX_SHARES 8
#define SHARE_PORT 564 // the first share's, at 10.0.2.100

static char run_dir[128], image[256] = "/usr/share/dockervm", data_disk[PATH_MAX], shares[MAX_SHARES][PATH_MAX];
static int nshares, memory, cpus, disk_gib = 64;

// ---- the shared folders: a 9P server (9P2000.L, what Linux's own client speaks), one process for each ----
// Its root is the shared folder itself, so no name, ".." or symlink leads out of it, whatever the machine sends.

#define MSIZE (128 * 1024 + 24)
#define MAX_QUEUED (64u << 20)

enum { RLERROR = 7, TSTATFS = 8, TLOPEN = 12, TLCREATE = 14, TSYMLINK = 16, TRENAME = 20, TREADLINK = 22, TGETATTR = 24, TSETATTR = 26,
       TREADDIR = 40, TFSYNC = 50, TLOCK = 52, TGETLOCK = 54, TLINK = 70, TMKDIR = 72, TRENAMEAT = 74, TUNLINKAT = 76, TVERSION = 100,
       TATTACH = 104, TFLUSH = 108, TWALK = 110, TREAD = 116, TWRITE = 118, TCLUNK = 120, TREMOVE = 122 };

struct entry { char name[NAME_MAX + 1]; uint64_t ino; uint8_t type; };
struct fid { uint32_t id; int fd; char path[PATH_MAX]; struct entry *entries; size_t n; struct fid *next; };
struct message { struct message *next; uint32_t len; uint8_t data[]; };

static struct fid *fids[256];
static struct message *queue, **queue_end = &queue;
static size_t queued;
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t queue_more = PTHREAD_COND_INITIALIZER;

// a message being read or written; bad once something didn't fit
struct cursor { uint8_t *at, *end; bool bad; };

static uint64_t take(struct cursor *c, size_t n)
{
    uint64_t v = 0;
    if ((size_t)(c->end - c->at) < n)
        return c->bad = true, 0;
    memcpy(&v, c->at, n);
    c->at += n;
    return v;
}

// a name: one part of a path
static bool take_name(struct cursor *c, char *out, size_t size)
{
    size_t n = take(c, 2);
    if (c->bad || (size_t)(c->end - c->at) < n || n >= size)
        return !(c->bad = true);
    memcpy(out, c->at, n);
    out[n] = '\0';
    c->at += n;
    return strlen(out) == n || !(c->bad = true);
}

static void put(struct cursor *c, uint64_t v, size_t n)
{
    if ((size_t)(c->end - c->at) < n)
    {
        c->bad = true;
        return;
    }
    memcpy(c->at, &v, n);
    c->at += n;
}

static void put_text(struct cursor *c, const char *s)
{
    size_t n = strlen(s);
    put(c, n, 2);
    if ((size_t)(c->end - c->at) < n)
        c->bad = true;
    else
        memcpy(c->at, s, n), c->at += n;
}

static void put_qid(struct cursor *c, const struct stat *st)
{
    put(c, S_ISDIR(st->st_mode) ? 0x80 : S_ISLNK(st->st_mode) ? 2 : 0, 1);
    put(c, (uint32_t)(st->st_mtim.tv_sec ^ st->st_mtim.tv_nsec ^ st->st_size << 8), 4); // changes when the file does
    put(c, st->st_ino ^ (uint64_t)st->st_dev << 48, 8);
}

static struct fid *fid_of(uint32_t id)
{
    struct fid *f = fids[id % 256];
    while (f != NULL && f->id != id)
        f = f->next;
    return f;
}

static struct fid *fid_new(uint32_t id, const char *path)
{
    struct fid *f = fid_of(id) == NULL ? calloc(1, sizeof(*f)) : NULL;
    if (f == NULL)
        return NULL;
    f->id = id;
    f->fd = -1;
    snprintf(f->path, sizeof(f->path), "%s", path);
    f->next = fids[id % 256];
    return fids[id % 256] = f;
}

static void fid_drop(struct fid *f)
{
    struct fid **at = &fids[f->id % 256];
    while (*at != f)
        at = &(*at)->next;
    *at = f->next;
    if (f->fd >= 0)
        close(f->fd);
    free(f->entries);
    free(f);
}

// dir's path and a name in it
static int join(char *out, const char *dir, const char *name)
{
    if (strchr(name, '/') != NULL || name[0] == '\0' || strcmp(name, ".") == 0)
        return -EINVAL;
    if (strcmp(name, "..") == 0)
    {
        snprintf(out, PATH_MAX, "%s", dir);
        char *slash = strrchr(out, '/');
        slash[slash == out] = '\0'; // "/" stays
        return 0;
    }
    return snprintf(out, PATH_MAX, "%s/%s", strcmp(dir, "/") == 0 ? "" : dir, name) < PATH_MAX ? 0 : -ENAMETOOLONG;
}

static int moved(const char *from, const char *to)
{
    if (rename(from, to) < 0)
        return -errno;
    size_t n = strlen(from);
    for (int i = 0; i < 256; i++) // what the machine has open below it moved too
        for (struct fid *f = fids[i]; f != NULL; f = f->next)
            if (strncmp(f->path, from, n) == 0 && (f->path[n] == '/' || f->path[n] == '\0'))
            {
                char rest[PATH_MAX];
                snprintf(rest, sizeof(rest), "%s", f->path + n);
                if (snprintf(f->path, sizeof(f->path), "%s%s", to, rest) >= PATH_MAX)
                    snprintf(f->path, sizeof(f->path), "%s", to);
            }
    return 0;
}

static int read_entries(struct fid *f)
{
    DIR *d = opendir(f->path);
    if (d == NULL)
        return -errno;
    free(f->entries);
    f->entries = NULL;
    f->n = 0;
    size_t room = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;)
    {
        if (f->n == room)
        {
            struct entry *more = realloc(f->entries, (room = room * 2 + 64) * sizeof(*more));
            if (more == NULL)
                return closedir(d), -ENOMEM;
            f->entries = more;
        }
        struct entry *to = &f->entries[f->n++];
        snprintf(to->name, sizeof(to->name), "%s", e->d_name);
        to->ino = e->d_ino;
        to->type = e->d_type;
    }
    closedir(d);
    return 0;
}

static int nine_getattr(struct fid *f, struct cursor *out)
{
    struct stat st;
    if ((f->fd >= 0 ? fstat(f->fd, &st) : lstat(f->path, &st)) < 0)
        return -errno;
    // a container's users have other numbers than ours: each may do what the owner may, since the server acts as the owner anyway
    uint32_t rights = st.st_mode >> 6 & 7;
    put(out, 0x7FF, 8); // the basic fields
    put_qid(out, &st);
    put(out, (st.st_mode & S_IFMT) | (st.st_mode & S_ISVTX) | rights << 6 | rights << 3 | rights, 4);
    put(out, st.st_uid, 4);
    put(out, st.st_gid, 4);
    put(out, st.st_nlink, 8);
    put(out, 0, 8);
    put(out, (uint64_t)st.st_size, 8);
    put(out, 4096, 8);
    put(out, (uint64_t)st.st_blocks, 8);
    const struct timespec *t[] = { &st.st_atim, &st.st_mtim, &st.st_ctim, &st.st_ctim };
    for (int i = 0; i < 4; i++)
        put(out, (uint64_t)t[i]->tv_sec, 8), put(out, (uint64_t)t[i]->tv_nsec, 8);
    put(out, 0, 8);
    put(out, 0, 8);
    return 0;
}

static int nine_setattr(struct fid *f, struct cursor *in)
{
    uint32_t valid = (uint32_t)take(in, 4), mode = (uint32_t)take(in, 4);
    take(in, 8); // owner and group: only root could
    off_t size = (off_t)take(in, 8);
    struct timespec t[2];
    for (int i = 0; i < 2; i++)
    {
        t[i].tv_sec = (time_t)take(in, 8);
        t[i].tv_nsec = (long)take(in, 8);
        if (!(valid & 0x10u << i))
            t[i].tv_nsec = UTIME_OMIT;
        else if (!(valid & 0x80u << i))
            t[i].tv_nsec = UTIME_NOW;
    }
    if (in->bad || size < 0)
        return -EINVAL;
    struct stat st;
    if (lstat(f->path, &st) == 0 && S_ISLNK(st.st_mode))
        return 0; // a link has none of these here, and its target isn't meant
    if ((valid & 1) && chmod(f->path, mode & 01777) < 0) // no setuid programs from in there
        return -errno;
    if ((valid & 8) && (f->fd >= 0 && ftruncate(f->fd, size) == 0 ? 0 : truncate(f->path, size)) < 0)
        return -errno;
    if ((valid & 0x30) && utimensat(AT_FDCWD, f->path, t, 0) < 0)
        return -errno;
    return 0;
}

// Linux's numbers, on the wire
static int open_flags(uint32_t linux_flags)
{
    static const int how[] = { O_RDONLY, O_WRONLY, O_RDWR, O_RDWR };
    return how[linux_flags & 3] | (linux_flags & 0200 ? O_EXCL : 0) | (linux_flags & 01000 ? O_TRUNC : 0) | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
}

// answers one message: the answer's length after its 7 bytes in *out, or -errno
static int nine_answer(int type, struct cursor *in, struct cursor *out)
{
    char name[NAME_MAX + 1], name2[PATH_MAX], path[PATH_MAX], path2[PATH_MAX];
    struct stat st;
    int err;
    if (type == TVERSION)
    {
        uint32_t size = (uint32_t)take(in, 4);
        for (int i = 0; i < 256; i++)
            while (fids[i] != NULL)
                fid_drop(fids[i]);
        put(out, size < MSIZE ? size : MSIZE, 4);
        put_text(out, take_name(in, name, sizeof(name)) && strcmp(name, "9P2000.L") == 0 ? name : "unknown");
        return 0;
    }
    if (type == TFLUSH)
        return 0; // one message is done before the next begins
    uint32_t id = (uint32_t)take(in, 4);
    if (type == TATTACH)
    {
        if (in->bad || lstat("/", &st) < 0 || fid_new(id, "/") == NULL)
            return -EINVAL;
        put_qid(out, &st);
        return 0;
    }
    struct fid *f = fid_of(id);
    if (f == NULL)
        return -EBADF;
    switch (type)
    {
    case TWALK:
    {
        uint32_t new_id = (uint32_t)take(in, 4), n = (uint32_t)take(in, 2);
        uint8_t *count = out->at;
        put(out, 0, 2);
        snprintf(path, sizeof(path), "%s", f->path);
        uint32_t done = 0;
        for (err = 0; done < n; done++)
        {
            if (!take_name(in, name, sizeof(name)))
                return -EINVAL;
            if ((err = join(path2, path, name)) < 0)
                break;
            if (lstat(path2, &st) < 0)
            {
                err = -errno;
                break;
            }
            strcpy(path, path2);
            put_qid(out, &st);
        }
        if (n > 0 && done == 0)
            return err;
        count[0] = (uint8_t)done, count[1] = (uint8_t)(done >> 8);
        if (done < n)
            return 0; // the new fid isn't one then
        if (new_id == id && f->fd < 0)
            strcpy(f->path, path);
        else if (fid_new(new_id, path) == NULL)
            return -EINVAL;
        return 0;
    }
    case TCLUNK:
        fid_drop(f);
        return 0;
    case TREMOVE:
        err = remove(f->path) < 0 ? -errno : 0;
        fid_drop(f);
        return err;
    case TGETATTR:
        return nine_getattr(f, out);
    case TSETATTR:
        return nine_setattr(f, in);
    case TSTATFS:
    {
        struct statvfs fs;
        if (statvfs("/", &fs) < 0)
            return -errno;
        put(out, 0x01021997, 4);
        put(out, fs.f_bsize, 4);
        put(out, fs.f_blocks, 8);
        put(out, fs.f_bfree, 8);
        put(out, fs.f_bavail, 8);
        put(out, fs.f_files, 8);
        put(out, fs.f_ffree, 8);
        put(out, 0, 8);
        put(out, NAME_MAX, 4);
        return 0;
    }
    case TLOPEN:
    {
        uint32_t flags = (uint32_t)take(in, 4);
        if (in->bad || f->fd >= 0 || lstat(f->path, &st) < 0)
            return -EINVAL;
        if (!S_ISDIR(st.st_mode))
        {
            if (!S_ISREG(st.st_mode))
                return -ENXIO; // a pipe or device here isn't one there
            if ((f->fd = open(f->path, open_flags(flags))) < 0)
                return -errno;
            fstat(f->fd, &st);
        }
        put_qid(out, &st);
        put(out, 0, 4); // as much at a time as fits
        return 0;
    }
    case TLCREATE:
    {
        if (!take_name(in, name, sizeof(name)))
            return -EINVAL;
        uint32_t flags = (uint32_t)take(in, 4), mode = (uint32_t)take(in, 4);
        if (in->bad || f->fd >= 0)
            return -EINVAL;
        if ((err = join(path, f->path, name)) < 0)
            return err;
        if ((f->fd = open(path, open_flags(flags) | O_CREAT, mode & 0777)) < 0)
            return -errno;
        strcpy(f->path, path);
        fstat(f->fd, &st);
        put_qid(out, &st);
        put(out, 0, 4);
        return 0;
    }
    case TREAD:
    case TWRITE:
    {
        off_t at = (off_t)take(in, 8);
        size_t n = (size_t)take(in, 4);
        if (in->bad || f->fd < 0)
            return -EBADF;
        if (type == TWRITE)
        {
            if ((size_t)(in->end - in->at) < n)
                return -EINVAL;
            ssize_t put_n = pwrite(f->fd, in->at, n, at);
            return put_n < 0 ? -errno : (put(out, (uint64_t)put_n, 4), 0);
        }
        size_t room = (size_t)(out->end - out->at) - 4;
        ssize_t got = pread(f->fd, out->at + 4, n < room ? n : room, at);
        if (got < 0)
            return -errno;
        put(out, (uint64_t)got, 4);
        out->at += got;
        return 0;
    }
    case TREADDIR:
    {
        uint64_t at = take(in, 8);
        uint32_t n = (uint32_t)take(in, 4);
        if (at == 0 && (err = read_entries(f)) < 0)
            return err;
        uint8_t *count = out->at;
        put(out, 0, 4);
        uint8_t *start = out->at;
        if (n < (size_t)(out->end - out->at))
            out->end = out->at + n;
        for (; at < f->n; at++)
        {
            const struct entry *e = &f->entries[at];
            if ((size_t)(out->end - out->at) < 24 + strlen(e->name))
                break;
            put(out, e->type == DT_DIR ? 0x80 : e->type == DT_LNK ? 2 : 0, 1);
            put(out, 0, 4);
            put(out, e->ino, 8);
            put(out, at + 1, 8);
            put(out, e->type, 1);
            put_text(out, e->name);
        }
        uint32_t used = (uint32_t)(out->at - start);
        memcpy(count, &used, 4);
        return 0;
    }
    case TFSYNC:
        return f->fd >= 0 && fsync(f->fd) < 0 ? -errno : 0;
    case TLOCK: // shortcut: locks hold between the containers (Linux keeps those itself), not against VEL OS's programs
        put(out, 0, 1);
        return 0;
    case TGETLOCK:
        put(out, 2, 1); // F_UNLCK, and the rest as it was asked
        take(in, 1);
        for (int i = 0; i < 20; i++)
            put(out, take(in, 1), 1);
        put_text(out, take_name(in, name, sizeof(name)) ? name : "");
        return 0;
    case TREADLINK:
    {
        ssize_t n = readlink(f->path, name2, sizeof(name2) - 1);
        if (n < 0)
            return -errno;
        name2[n] = '\0';
        put_text(out, name2);
        return 0;
    }
    case TSYMLINK:
    case TMKDIR:
        if (!take_name(in, name, sizeof(name)))
            return -EINVAL;
        if ((err = join(path, f->path, name)) < 0)
            return err;
        if (type == TSYMLINK ? !take_name(in, name2, sizeof(name2)) : false)
            return -EINVAL;
        if ((type == TSYMLINK ? symlink(name2, path) : mkdir(path, (mode_t)take(in, 4) & 0777)) < 0 || lstat(path, &st) < 0)
            return -errno;
        put_qid(out, &st);
        return 0;
    case TLINK: // f: the directory
    {
        struct fid *old = fid_of((uint32_t)take(in, 4));
        if (old == NULL || !take_name(in, name, sizeof(name)))
            return -EINVAL;
        if ((err = join(path, f->path, name)) < 0)
            return err;
        return link(old->path, path) < 0 ? -errno : 0;
    }
    case TRENAME:
    {
        struct fid *dir = fid_of((uint32_t)take(in, 4));
        if (dir == NULL || !take_name(in, name, sizeof(name)))
            return -EINVAL;
        strcpy(path2, f->path);
        return (err = join(path, dir->path, name)) < 0 ? err : moved(path2, path);
    }
    case TRENAMEAT:
    {
        if (!take_name(in, name, sizeof(name)))
            return -EINVAL;
        struct fid *dir = fid_of((uint32_t)take(in, 4));
        if (dir == NULL || (err = join(path, f->path, name)) < 0 || !take_name(in, name, sizeof(name)))
            return -EINVAL;
        return (err = join(path2, dir->path, name)) < 0 ? err : moved(path, path2);
    }
    case TUNLINKAT:
    {
        if (!take_name(in, name, sizeof(name)))
            return -EINVAL;
        bool dir = take(in, 4) & 0x200;
        if ((err = join(path, f->path, name)) < 0)
            return err;
        return (dir ? rmdir(path) : unlink(path)) < 0 ? -errno : 0;
    }
    }
    return -EOPNOTSUPP; // extended attributes, device files
}

static bool read_all(int fd, void *buf, size_t n)
{
    for (uint8_t *p = buf; n > 0;)
    {
        ssize_t r = read(fd, p, n);
        if (r <= 0 && errno == EINTR && r < 0)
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

// always reads: QEMU stands still while it can't get rid of a message, so an answer that waits for QEMU would wait forever
static void *nine_reader(void *arg)
{
    int fd = (int)(intptr_t)arg;
    uint32_t len;
    while (read_all(fd, &len, 4) && len >= 7 && len <= MSIZE)
    {
        struct message *m = malloc(sizeof(*m) + len);
        if (m == NULL || !read_all(fd, m->data, len - 4))
            break;
        m->next = NULL;
        m->len = len - 4;
        pthread_mutex_lock(&queue_lock);
        queued += len;
        bool much = queued > MAX_QUEUED;
        *queue_end = m;
        queue_end = &m->next;
        pthread_cond_signal(&queue_more);
        pthread_mutex_unlock(&queue_lock);
        if (much)
            break;
    }
    exit(0);
}

static int nine_serve(int fd)
{
    static uint8_t answer[MSIZE];
    pthread_t t;
    umask(0); // the machine's programs have taken theirs off
    signal(SIGPIPE, SIG_IGN);
    if (pthread_create(&t, NULL, nine_reader, (void *)(intptr_t)fd) != 0)
        return 1;
    for (;;)
    {
        pthread_mutex_lock(&queue_lock);
        while (queue == NULL)
            pthread_cond_wait(&queue_more, &queue_lock);
        struct message *m = queue;
        queue = m->next;
        if (queue == NULL)
            queue_end = &queue;
        queued -= m->len + 4;
        pthread_mutex_unlock(&queue_lock);
        struct cursor in = { m->data + 3, m->data + m->len, false }, out = { answer + 7, answer + sizeof(answer), false };
        int err = nine_answer(m->data[0], &in, &out);
        if (err == 0 && out.bad)
            err = -EMSGSIZE;
        answer[4] = err < 0 ? RLERROR : m->data[0] + 1;
        if (err < 0)
        {
            out = (struct cursor){ answer + 7, answer + sizeof(answer), false };
            put(&out, (uint64_t)-err, 4); // VEL OS's errno values are Linux's
        }
        uint32_t len = (uint32_t)(out.at - answer);
        memcpy(answer, &len, 4);
        memcpy(answer + 5, m->data + 1, 2);
        free(m);
        if (!write_all(fd, answer, len))
            return 0;
    }
}

// a child with dir as its root and no network, at the other end of the returned socket
static int share_start(const char *dir)
{
    int s[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) < 0)
        return -1;
    if (fork() == 0)
    {
        for (int fd = 3; fd < 256; fd++)
            if (fd != s[1])
                close(fd);
        if (RAW0(SYS_NO_NEW_PRIVS) < 0 || RAW1(SYS_UNSHARE, SYS_CLONE_NEWNS | SYS_CLONE_NEWNET) < 0 || RAW2(SYS_PIVOT_ROOT, dir, 0) < 0 || chdir("/") < 0)
        {
            fprintf(stderr, "dockervm: %s can't be shared\n", dir);
            _exit(1);
        }
        _exit(nine_serve(s[1]));
    }
    close(s[1]);
    return s[0];
}

// ---- settings ----

static bool settings(void)
{
    const char *home = getenv("HOME"), *run = getenv("XDG_RUNTIME_DIR"), *at = getenv("DOCKERVM_IMAGE");
    if (home == NULL || home[0] != '/')
        return fprintf(stderr, "dockervm: HOME is not set\n"), false;
    if (run != NULL)
        snprintf(run_dir, sizeof(run_dir), "%s/docker", run);
    else
        snprintf(run_dir, sizeof(run_dir), "/run/user/%u/docker", getuid());
    if (at != NULL)
        snprintf(image, sizeof(image), "%s", at);
    struct stat st;
    mkdir(run_dir, 0700);
    if (lstat(run_dir, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077))
        return fprintf(stderr, "dockervm: %s is not a directory of only yours\n", run_dir), false;
    snprintf(data_disk, sizeof(data_disk), "%s/.local/share/dockervm/data.img", home);
    memory = (int)(sysconf(_SC_PHYS_PAGES) / 256 / 2); // MiB, half of the memory and at most 4 GiB
    memory = memory > 4096 ? 4096 : memory;
    cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    cpus = cpus > 4 ? 4 : cpus;
    char path[PATH_MAX], line[PATH_MAX + 16];
    snprintf(path, sizeof(path), "%s/.config/dockervm", home);
    FILE *f = fopen(path, "r");
    bool said = false;
    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
    {
        line[strcspn(line, "\n")] = '\0';
        sscanf(line, "memory=%d", &memory);
        sscanf(line, "cpus=%d", &cpus);
        sscanf(line, "disk=%d", &disk_gib);
        if (strncmp(line, "share=", 6) == 0)
        {
            said = true;
            if (line[6] == '/' && nshares < MAX_SHARES)
                snprintf(shares[nshares++], PATH_MAX, "%s", line + 6);
        }
    }
    if (f != NULL)
        fclose(f);
    if (!said)
        snprintf(shares[nshares++], PATH_MAX, "%s", home);
    for (int i = 0; i < nshares; i++)
        if (strpbrk(shares[i], " ,\t\"\\") != NULL) // it goes through the kernel's command line
            return fprintf(stderr, "dockervm: a folder with a space, comma, quote or backslash in its path can't be shared: %s\n", shares[i]), false;
    if (memory < 256 || cpus < 1 || cpus > 64 || disk_gib < 1 || disk_gib > 2048)
        return fprintf(stderr, "dockervm: %s: memory from 256 (MiB), cpus from 1 to 64, disk from 1 to 2048 (GiB)\n", path), false;
    return true;
}

// ---- the daemon: one for each user, as long as the machine runs ----

static FILE *log_file;
static int console_in, console_out, monitor;
static volatile sig_atomic_t stopping;

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(log_file, fmt, ap);
    va_end(ap);
    fflush(log_file);
}

static int api_connect(void)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof(a.sun_path), "%s/api.sock", run_dir);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s >= 0 && connect(s, (struct sockaddr *)&a, sizeof(a)) < 0)
        close(s), s = -1;
    return s;
}

// asks; -1 when nobody is there
static int api_ask(const char *path)
{
    char ask[256];
    int s = api_connect(), n = snprintf(ask, sizeof(ask), "GET %s HTTP/1.0\r\nHost: docker\r\n\r\n", path);
    if (s >= 0 && !write_all(s, ask, (size_t)n))
        close(s), s = -1;
    return s;
}

// the whole answer to one question, or NULL; to be freed
static char *api_get(const char *path, int timeout_ms)
{
    int s = api_ask(path);
    if (s < 0)
        return NULL;
    char *text = NULL;
    size_t have = 0;
    for (;;)
    {
        struct pollfd p = { s, POLLIN, 0 };
        char *more = poll(&p, 1, timeout_ms) == 1 && have < 16u << 20 ? realloc(text, have + 65536 + 1) : NULL;
        if (more == NULL)
            return close(s), free(text), NULL;
        text = more;
        ssize_t n = read(s, text + have, 65536);
        if (n <= 0)
            break;
        have += (size_t)n;
    }
    close(s);
    text[have] = '\0';
    char *body = strstr(text, "\r\n\r\n");
    if (strncmp(text, "HTTP/1.", 7) != 0 || atoi(text + 9) != 200 || body == NULL)
        return free(text), NULL;
    memmove(text, body + 4, strlen(body + 4) + 1);
    return text;
}

// a line for QEMU's own monitor; true if it had nothing to say against it
static bool monitor_do(const char *line)
{
    char ask[512], buf[4096] = "";
    int n = snprintf(ask, sizeof(ask), "{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"%s\"},\"id\":\"x\"}\n", line);
    if (!write_all(monitor, ask, (size_t)n))
        return false;
    for (size_t have = 0; have < sizeof(buf) - 1;) // events may come before the answer
    {
        struct pollfd p = { monitor, POLLIN, 0 };
        ssize_t r = poll(&p, 1, 5000) == 1 ? read(monitor, buf + have, sizeof(buf) - 1 - have) : 0;
        if (r <= 0)
            return false;
        have += (size_t)r;
        buf[have] = '\0';
        char *at = strstr(buf, "\"id\": \"x\"");
        if (at != NULL && strchr(at, '\n') != NULL)
            break;
    }
    return strstr(buf, "\"return\": \"\"") != NULL;
}

// published ports, "tcp:127.0.0.1:8080"
static struct { char what[64]; int port; bool open, wanted; } ports[256];

static void ports_refresh(void)
{
    char *text = api_get("/containers/json", 10000);
    if (text == NULL)
        return;
    const char *p = text;
    struct json *all = json_value(&p, 0);
    for (size_t i = 0; i < 256; i++)
        ports[i].wanted = false;
    for (struct json *c = all != NULL ? all->child : NULL; c != NULL; c = c->next)
    {
        struct json *list = c->child;
        while (list != NULL && strcmp(list->key, "Ports") != 0)
            list = list->next;
        for (struct json *one = list != NULL ? list->child : NULL; one != NULL; one = one->next)
        {
            const char *ip = NULL, *type = NULL;
            int port = 0;
            for (struct json *k = one->child; k != NULL; k = k->next)
                if (k->text != NULL && k->key != NULL)
                {
                    if (strcmp(k->key, "IP") == 0)
                        ip = k->text;
                    else if (strcmp(k->key, "Type") == 0)
                        type = k->text;
                    else if (strcmp(k->key, "PublicPort") == 0)
                        port = atoi(k->text);
                }
            // digits and dots: it goes into a line for the monitor. shortcut: published on IPv6 addresses only stays closed
            if (ip == NULL || type == NULL || port < 1 || port > 65535 || strspn(ip, "0123456789.") != strlen(ip) || strlen(ip) > 15
                || (strcmp(type, "tcp") != 0 && strcmp(type, "udp") != 0))
                continue;
            char what[64];
            snprintf(what, sizeof(what), "%s:%s:%d", type, ip, port);
            size_t i = 0, empty = 256;
            for (; i < 256 && strcmp(ports[i].what, what) != 0; i++)
                if (ports[i].what[0] == '\0' && empty == 256)
                    empty = i;
            if (i == 256 && (i = empty) == 256)
                continue;
            strcpy(ports[i].what, what);
            ports[i].port = port;
            ports[i].wanted = true;
        }
    }
    json_free(all);
    free(text);
    char line[128];
    for (int adding = 0; adding < 2; adding++) // one that moved to another container's name is closed first
        for (size_t i = 0; i < 256; i++)
        {
            if (ports[i].what[0] == '\0' || ports[i].wanted != adding || ports[i].open == adding)
                continue;
            snprintf(line, sizeof(line), adding ? "hostfwd_add n %s-:%d" : "hostfwd_remove n %s", ports[i].what, ports[i].port);
            bool ok = monitor_do(line) || !adding; // hostfwd_remove always says something
            say("dockervm: port %s %s\n", ports[i].what, !adding ? "closed" : ok ? "open" : "is in use on VEL OS, or only root may open it");
            ports[i].open = adding && ok;
            if (!adding)
                ports[i].what[0] = '\0';
        }
}

static void on_signal(int sig)
{
    if (sig != SIGCHLD) // that one only ends the wait
        stopping = 1;
}

static int64_t seconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

// the data disk: an empty file, which the machine formats
static bool make_disk(void)
{
    char dir[PATH_MAX];
    struct stat st;
    if (stat(data_disk, &st) == 0)
        return true;
    for (char *s = strchr(data_disk + 1, '/'); s != NULL; s = strchr(s + 1, '/'))
    {
        snprintf(dir, sizeof(dir), "%.*s", (int)(s - data_disk), data_disk);
        mkdir(dir, 0700);
    }
    int fd = open(data_disk, O_WRONLY | O_CREAT | O_EXCL, 0600);
    bool ok = fd >= 0 && ftruncate(fd, (off_t)disk_gib << 30) == 0;
    if (fd >= 0)
        close(fd);
    if (!ok && fd >= 0)
        unlink(data_disk);
    return ok;
}

// from: 0 and 1 of QEMU are the machine's console
static pid_t start_machine(void)
{
    static char kernel[300], root[340], initrd[300], data[PATH_MAX + 64], net[4096], cmdline[MAX_SHARES * PATH_MAX + 256], mem[16], smp[16], mon[64], chardev[MAX_SHARES][64];
    char *argv[96];
    int n = 0, in[2], out[2], qmp[2];
    snprintf(kernel, sizeof(kernel), "%s/kernel", image);
    snprintf(initrd, sizeof(initrd), "%s/initrd", image);
    snprintf(root, sizeof(root), "file=%s/root.img,if=virtio,format=raw,readonly=on", image);
    if (access(kernel, R_OK) < 0)
        return fprintf(stderr, "dockervm: %s: %s. The Linux for it comes in the package \"docker\"\n", kernel, strerror(errno)), -1;
    if (!make_disk())
        return fprintf(stderr, "dockervm: %s: %s\n", data_disk, strerror(errno)), -1;
    if (strchr(data_disk, ',') != NULL)
        return fprintf(stderr, "dockervm: no comma can be in %s\n", data_disk), -1;
    snprintf(data, sizeof(data), "file=%s,if=virtio,format=raw", data_disk);
    snprintf(mem, sizeof(mem), "%dM", memory);
    snprintf(smp, sizeof(smp), "%d", cpus);
    if (pipe(in) < 0 || pipe(out) < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, qmp) < 0)
        return -1;
    snprintf(mon, sizeof(mon), "socket,id=m,fd=%d", qmp[1]);
    size_t used = (size_t)snprintf(net, sizeof(net), "user,id=n,hostfwd=unix:%s/api.sock-:2375", run_dir);
    size_t line = (size_t)snprintf(cmdline, sizeof(cmdline), "console=ttyS0 root=/dev/vda ro init=/init quiet panic=-1 no_timer_check");
#define ADD(...) do { char *more[] = { __VA_ARGS__ }; for (size_t i = 0; i < sizeof(more) / sizeof(*more); i++) argv[n++] = more[i]; } while (0)
    ADD(QEMU, "-M", "q35", "-accel", "kvm", "-accel", "tcg", "-cpu", "max", "-nodefaults", "-display", "none", "-no-reboot", "-m", mem, "-smp", smp, "-kernel", kernel, "-drive", root,
        "-drive", data, "-chardev", "stdio,id=c,signal=off", "-serial", "chardev:c", "-chardev", mon, "-mon", "chardev=m,mode=control",
        "-device", "virtio-rng-pci");
    if (access(initrd, R_OK) == 0)
        ADD("-initrd", initrd);
    int share_fds[MAX_SHARES];
    for (int i = 0; i < nshares; i++)
    {
        if ((share_fds[i] = share_start(shares[i])) < 0)
            return -1;
        snprintf(chardev[i], sizeof(chardev[i]), "socket,id=s%d,fd=%d", i, share_fds[i]);
        ADD("-chardev", chardev[i]);
        used += (size_t)snprintf(net + used, sizeof(net) - used, ",guestfwd=tcp:10.0.2.100:%d-chardev:s%d", SHARE_PORT + i, i);
        line += (size_t)snprintf(cmdline + line, sizeof(cmdline) - line, " vel.share=%s", shares[i]);
    }
    if (line > 2000)
        return fprintf(stderr, "dockervm: the shared folders' paths are too long together\n"), -1;
    ADD("-netdev", net, "-device", "virtio-net-pci,netdev=n,romfile=", "-append", cmdline, NULL);
#undef ADD
    char sock[160];
    snprintf(sock, sizeof(sock), "%s/api.sock", run_dir);
    unlink(sock); // of one that crashed
    pid_t pid = fork();
    if (pid == 0)
    {
        dup2(in[0], 0);
        dup2(out[1], 1);
        dup2(out[1], 2);
        close(in[1]), close(out[0]), close(qmp[0]);
        execv(QEMU, argv);
        perror(QEMU);
        _exit(127);
    }
    close(in[0]), close(out[1]), close(qmp[1]);
    for (int i = 0; i < nshares; i++)
        close(share_fds[i]);
    console_in = in[1], console_out = out[0], monitor = qmp[0];
    for (int i = 0; i < 3; i++)
        fcntl((int[]){ console_in, console_out, monitor }[i], F_SETFD, FD_CLOEXEC);
    return pid;
}

static bool console_read(void) // false: nobody writes there any more
{
    char buf[4096];
    ssize_t n = read(console_out, buf, sizeof(buf));
    if (n > 0)
    {
        if (ftell(log_file) > 1 << 20) // it starts over
            rewind(log_file), ftruncate(fileno(log_file), 0);
        fwrite(buf, 1, (size_t)n, log_file);
        fflush(log_file);
    }
    return n > 0;
}

static int daemon_run(int lock)
{
    char path[160], buf[4096];
    snprintf(path, sizeof(path), "%s/log", run_dir);
    // QEMU holds the lock too: should we be killed, nobody starts a second machine on the same disk
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    pid_t machine = start_machine();
    if (machine < 0)
        return 1;
    char pids[48];
    ftruncate(lock, 0);
    pwrite(lock, pids, (size_t)snprintf(pids, sizeof(pids), "%d %d\n", getpid(), machine), 0);
    sigaction(SIGCHLD, &sa, NULL);
    if ((log_file = fopen(path, "w")) == NULL)
        return 1;
    fcntl(fileno(log_file), F_SETFD, FD_CLOEXEC);
    write_all(monitor, "{\"execute\":\"qmp_capabilities\"}\n", 31);
    int events = -1, status = 0;
    int64_t asked = 0, stopped = 0;
    bool ready = false;
    char ready_path[160];
    snprintf(ready_path, sizeof(ready_path), "%s/ready", run_dir);
    for (;;)
    {
        bool over = false;
        for (pid_t pid; !over && (pid = waitpid(-1, &status, WNOHANG)) > 0;)
            over = pid == machine; // or a shared folder's server, whose machine hung up
        if (over)
            break;
        if (stopping && stopped == 0)
        {
            stopped = seconds();
            write_all(console_in, "stop\n", 5);
        }
        if (stopped != 0 && seconds() - stopped > 180)
            kill(machine, SIGKILL);
        if (events < 0 && stopped == 0 && seconds() != asked)
        {
            asked = seconds();
            char *pong = api_get("/_ping", 5000);
            free(pong);
            if (pong != NULL && (events = api_ask("/events?filters=%7B%22type%22%3A%5B%22container%22%5D%7D")) >= 0)
            {
                ports_refresh(); // containers with a restart policy run already
                if (!ready)
                    close(open(ready_path, O_WRONLY | O_CREAT, 0600));
                ready = true;
            }
        }
        struct pollfd p[] = { { console_out, POLLIN, 0 }, { events, POLLIN, 0 } };
        if (poll(p, 2, 1000) <= 0)
            continue;
        if (p[0].revents && !console_read())
            usleep(100000); // the machine is about to end
        if (p[1].revents)
        {
            if (read(events, buf, sizeof(buf)) <= 0)
                close(events), events = -1;
            else
                ports_refresh();
        }
    }
    for (struct pollfd p = { console_out, POLLIN, 0 }; poll(&p, 1, 0) == 1 && console_read();)
        ;
    say("dockervm: the machine ended (%d)\n", status);
    unlink(ready_path);
    snprintf(ready_path, sizeof(ready_path), "%s/api.sock", run_dir);
    unlink(ready_path);
    return 0;
}

// ---- the commands ----

static int lock_open(void)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/lock", run_dir);
    return open(path, O_RDWR | O_CREAT, 0600);
}

static bool running(void)
{
    int fd = lock_open();
    bool yes = fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) < 0;
    close(fd);
    return yes;
}

static bool ready(void)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/ready", run_dir);
    return access(path, F_OK) == 0;
}

static int show_log(int to)
{
    char path[160], buf[4096];
    snprintf(path, sizeof(path), "%s/log", run_dir);
    int fd = open(path, O_RDONLY);
    for (ssize_t n; fd >= 0 && (n = read(fd, buf, sizeof(buf))) > 0;)
        write_all(to, buf, (size_t)n);
    return fd < 0;
}

// starts it unless it runs, and waits until Docker answers
static bool ensure(void)
{
    if (running() && ready())
        return true;
    char path[160];
    snprintf(path, sizeof(path), "%s/ready", run_dir);
    int lock = lock_open();
    if (lock >= 0 && flock(lock, LOCK_EX | LOCK_NB) == 0)
    {
        unlink(path);
        pid_t pid = fork(); // the lock goes with it
        if (pid == 0)
        {
            setsid();
            if (fork() != 0)
                _exit(0);
            int null = open("/dev/null", O_RDWR);
            dup2(null, 0);
            dup2(null, 1); // what goes wrong before there is a log is said on this terminal
            close(null);
            chdir("/");
            _exit(daemon_run(lock));
        }
        waitpid(pid, NULL, 0);
    }
    close(lock);
    fprintf(stderr, "dockervm: starting Linux for Docker ...\n");
    while (!ready())
    {
        if (!running())
            return fprintf(stderr, "dockervm: it didn't start:\n"), show_log(2), false;
        usleep(200000);
    }
    return true;
}

static int stop(void)
{
    int fd = lock_open();
    char pids[48] = "";
    int ours = 0, machine = 0;
    if (!running())
        return fprintf(stderr, "dockervm: not running\n"), 1;
    pread(fd, pids, sizeof(pids) - 1, 0);
    if (sscanf(pids, "%d %d", &ours, &machine) != 2 || ours < 2 || machine < 2)
        return fprintf(stderr, "dockervm: it is just starting\n"), 1;
    if (kill(ours, SIGTERM) < 0)
        kill(machine, SIGTERM); // it lost its keeper
    flock(fd, LOCK_EX); // it is gone when this is ours
    return 0;
}

static int client(char **argv)
{
    const char *first = argv[1] != NULL ? argv[1] : "";
    if (getenv("DOCKER_HOST") == NULL && first[0] != '\0' && strcmp(first, "help") != 0 && first[0] != '-')
    {
        char host[160];
        if (!settings() || !ensure())
            return 1;
        snprintf(host, sizeof(host), "unix://%s/api.sock", run_dir);
        setenv("DOCKER_HOST", host, 1);
    }
    execv(CLIENT, argv);
    fprintf(stderr, "docker: %s: %s. It comes in the package \"docker\"\n", CLIENT, strerror(errno));
    return 127;
}

int main(int argc, char **argv)
{
    const char *name = strrchr(argv[0], '/'), *what = argc == 2 ? argv[1] : "";
    if (strcmp(name != NULL ? name + 1 : argv[0], "docker") == 0)
        return client(argv);
    if (argc == 3 && strcmp(argv[1], "--share") == 0) // for tests: the folder's server on descriptor 0
        return RAW0(SYS_NO_NEW_PRIVS) < 0 || RAW1(SYS_UNSHARE, SYS_CLONE_NEWNS | SYS_CLONE_NEWNET) < 0 || RAW2(SYS_PIVOT_ROOT, argv[2], 0) < 0 ? 1 : nine_serve(0);
    if (argc != 2 || !settings())
        return argc != 2 ? fprintf(stderr, "usage: dockervm start | stop | status | log\n"), 2 : 1;
    if (strcmp(what, "start") == 0)
        return ensure() ? 0 : 1;
    if (strcmp(what, "stop") == 0)
        return stop();
    if (strcmp(what, "log") == 0)
        return show_log(1);
    if (strcmp(what, "status") != 0)
        return fprintf(stderr, "dockervm: %s?\n", what), 2;
    puts(!running() ? "stopped" : ready() ? "running" : "starting");
    printf("memory %d MiB, %d processors, %s\n", memory, cpus, data_disk);
    for (int i = 0; i < nshares; i++)
        printf("shared: %s\n", shares[i]);
    return running() ? 0 : 1;
}
