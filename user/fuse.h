#pragma once
// A filesystem in a program (M58a): fill in struct fs with what it can do, by path, and call fs_serve. For VEL OS's own
// programs (sshfs, cluster); ones written for Linux bring libfuse or go-fuse and speak the same protocol (kernel/fs/fuse.c).
// Every function gives 0 or a length, or -errno; one left NULL is -ENOSYS. With several threads they run at the same time.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "raw_syscall.h"

#define FS_DATA (128 * 1024)
#define FS_PATH 1024

struct fs_space { uint64_t block, blocks, free, files, files_free; };
typedef void fs_add(void *ctx, const char *name, mode_t type); // S_IFDIR, S_IFREG, S_IFLNK

struct fs { // paths begin with "/", the mount point
    int (*stat)(const char *path, struct stat *st);
    int (*list)(const char *path, fs_add *add, void *ctx);
    int (*open)(const char *path, int flags, mode_t mode, uint64_t *fh); // flags: O_RDONLY or O_RDWR, with O_CREAT | O_EXCL for a new file
    ssize_t (*read)(const char *path, uint64_t fh, void *buf, size_t len, off_t at);
    ssize_t (*write)(const char *path, uint64_t fh, const void *buf, size_t len, off_t at);
    int (*flush)(const char *path, uint64_t fh); // its writer closes the file: the last chance to say that it went wrong
    void (*close)(const char *path, uint64_t fh);
    int (*unlink)(const char *path);
    int (*mkdir)(const char *path, mode_t mode);
    int (*rmdir)(const char *path);
    int (*rename)(const char *from, const char *to);
    int (*link)(const char *from, const char *to);
    int (*symlink)(const char *target, const char *path);
    int (*readlink)(const char *path, char *buf, size_t size); // length
    int (*truncate)(const char *path, off_t size);
    int (*chmod)(const char *path, mode_t mode);
    int (*chown)(const char *path, uid_t uid, gid_t gid); // -1: as it is
    int (*utimes)(const char *path, time_t atime, time_t mtime);
    int (*space)(struct fs_space *out);
};

struct fs_node { uint64_t id, lookups; char *path; struct fs_node *next; };
struct fs_dir { char *buf; size_t len, room, n; };

static __thread uid_t fs_uid; // whose call it is, for what is made new
static __thread gid_t fs_gid;

static struct {
    const struct fs *ops;
    int fd;
    pthread_mutex_t lock;       // the nodes
    struct fs_node *byid[1024];
    uint64_t last;
} fs_;

struct fs_in { uint32_t len, op; uint64_t unique, node; uint32_t uid, gid, pid, pad; };
struct fs_attr { uint64_t ino, size, blocks, atime, mtime, ctime; uint32_t nsec[3], mode, nlink, uid, gid, rdev, blksize, flags; };
struct fs_entry { uint64_t node, generation, entry_valid, attr_valid; uint32_t nsec[2]; struct fs_attr attr; };
struct fs_attr_out { uint64_t valid; uint32_t nsec, pad; struct fs_attr attr; };

static struct fs_node *fs_node_find(uint64_t id)
{
    struct fs_node *n = fs_.byid[id % 1024];
    while (n != NULL && n->id != id)
        n = n->next;
    return n;
}

// the path of id, with "/" and name behind it if there is one; false: too long, or no such node
static bool fs_path(char out[FS_PATH], uint64_t id, const char *name)
{
    pthread_mutex_lock(&fs_.lock);
    struct fs_node *n = id == 1 ? NULL : fs_node_find(id);
    const char *dir = id == 1 ? "" : n != NULL ? n->path : NULL;
    int len = dir == NULL ? FS_PATH : name != NULL ? snprintf(out, FS_PATH, "%s/%s", dir, name) : snprintf(out, FS_PATH, "%s", *dir != '\0' ? dir : "/");
    pthread_mutex_unlock(&fs_.lock);
    return len < FS_PATH;
}

static void fs_attr_of(struct fs_attr *a, const struct stat *st)
{
    *a = (struct fs_attr){ .ino = st->st_ino, .size = (uint64_t)st->st_size, .blocks = (uint64_t)(st->st_size + 511) / 512, .atime = (uint64_t)st->st_atime,
                           .mtime = (uint64_t)st->st_mtime, .ctime = (uint64_t)st->st_ctime, .mode = st->st_mode, .nlink = st->st_nlink != 0 ? (uint32_t)st->st_nlink : 1,
                           .uid = st->st_uid, .gid = st->st_gid, .blksize = 4096 };
}

// path's node, looked up once more: a new one if it has none
static int fs_entry_of(struct fs_entry *e, const char *path)
{
    struct stat st = { 0 };
    int err = fs_.ops->stat(path, &st);
    if (err < 0)
        return err;
    *e = (struct fs_entry){ 0 };
    pthread_mutex_lock(&fs_.lock);
    uint64_t hash = 5381; // a path has the same number as long as somebody knows it
    for (const char *p = path; *p != '\0'; p++)
        hash = hash * 33 + (unsigned char)*p;
    struct fs_node *n = NULL;
    for (uint64_t id = (hash | 1ull << 63) & ~0xFFull;; id += 1024) // the low byte is free for this
    {
        n = fs_node_find(id);
        if (n == NULL)
        {
            n = malloc(sizeof(*n));
            *n = (struct fs_node){ .id = id, .path = strdup(path), .next = fs_.byid[id % 1024] };
            fs_.byid[id % 1024] = n;
            break;
        }
        if (strcmp(n->path, path) == 0)
            break;
    }
    n->lookups++;
    e->node = n->id;
    pthread_mutex_unlock(&fs_.lock);
    fs_attr_of(&e->attr, &st);
    if (e->attr.ino == 0)
        e->attr.ino = e->node;
    return 0;
}

static void fs_forget(uint64_t id, uint64_t times)
{
    pthread_mutex_lock(&fs_.lock);
    for (struct fs_node **at = &fs_.byid[id % 1024]; *at != NULL; at = &(*at)->next)
        if ((*at)->id == id)
        {
            struct fs_node *n = *at;
            n->lookups -= times < n->lookups ? times : n->lookups;
            if (n->lookups == 0)
            {
                *at = n->next;
                free(n->path);
                free(n);
            }
            break;
        }
    pthread_mutex_unlock(&fs_.lock);
}

// from was renamed to to, or removed (to NULL): the nodes at it and below it go along. One that was at to is nowhere now
static void fs_moved(const char *from, const char *to)
{
    size_t len = strlen(from);
    pthread_mutex_lock(&fs_.lock);
    for (int i = 0; i < 1024; i++)
        for (struct fs_node *n = fs_.byid[i]; n != NULL; n = n->next)
        {
            if (to != NULL && strcmp(n->path, to) == 0)
                n->path[0] = '\1'; // no path is like this: the file is gone, though it may still be open
            if (strncmp(n->path, from, len) != 0 || (n->path[len] != '\0' && n->path[len] != '/'))
                continue;
            if (to == NULL)
                n->path[0] = '\1';
            else
            {
                char *path;
                if (asprintf(&path, "%s%s", to, n->path + len) >= 0)
                    free(n->path), n->path = path;
            }
        }
    pthread_mutex_unlock(&fs_.lock);
}

static void fs_dir_add(void *ctx, const char *name, mode_t type)
{
    struct fs_dir *d = ctx;
    size_t len = strlen(name), size = (24 + len + 7) & ~(size_t)7;
    if (len == 0 || len > 255 || strchr(name, '/') != NULL)
        return;
    if (d->len + size > d->room)
        d->buf = realloc(d->buf, d->room = d->room * 2 + size + 4096);
    char *e = d->buf + d->len;
    memset(e, 0, size);
    d->len += size;
    memcpy(e, &(uint64_t){ ++d->n }, 8);
    memcpy(e + 8, &(uint64_t){ d->len }, 8); // where the next one begins
    memcpy(e + 16, (uint32_t[]){ (uint32_t)len, type >> 12 }, 8);
    memcpy(e + 24, name, len);
}

static void fs_answer(uint64_t unique, int err, const void *body, size_t len, char *out)
{
    len = err < 0 ? 0 : len;
    memcpy(out, (uint32_t[]){ (uint32_t)(16 + len), (uint32_t)(err < 0 ? err : 0) }, 8);
    memcpy(out + 8, &unique, 8);
    if (len != 0 && body != out + 16)
        memcpy(out + 16, body, len);
    ssize_t n = write(fs_.fd, out, 16 + len); // ENOENT: who asked was killed
    (void)n;
}

static int fs_setattr(const char *path, const uint32_t *in, struct fs_attr_out *o)
{
    const struct fs *ops = fs_.ops;
    uint64_t size, atime, mtime;
    uint32_t valid = in[0];
    memcpy(&size, (const char *)in + 16, 8);
    memcpy(&atime, (const char *)in + 32, 8);
    memcpy(&mtime, (const char *)in + 40, 8);
    int err = 0;
    if (err == 0 && (valid & 8))
        err = ops->truncate != NULL ? ops->truncate(path, (off_t)size) : -ENOSYS;
    if (err == 0 && (valid & 6))
        err = ops->chown != NULL ? ops->chown(path, valid & 2 ? in[19] : (uid_t)-1, valid & 4 ? in[20] : (gid_t)-1) : -EPERM;
    if (err == 0 && (valid & 1))
        err = ops->chmod != NULL ? ops->chmod(path, in[17] & 07777) : -EPERM;
    if (err == 0 && (valid & 48) && ops->utimes != NULL)
        err = ops->utimes(path, (time_t)atime, (time_t)mtime);
    struct stat st = { 0 };
    if (err == 0)
        err = ops->stat(path, &st);
    fs_attr_of(&o->attr, &st);
    return err;
}

static void *fs_loop(void *unused)
{
    (void)unused;
    const struct fs *ops = fs_.ops;
    char *in = malloc(FS_DATA + 4096 + 8), *out = malloc(FS_DATA + 4096), path[FS_PATH], path2[FS_PATH];
    #define HAVE(f) (ops->f != NULL)
    for (;;)
    {
        ssize_t got = read(fs_.fd, in, FS_DATA + 4096);
        if (got < 0 && (errno == EINTR || errno == ENOENT || errno == EIO))
            continue;
        if (got < 40)
        {
            if (got >= 0 || errno != ENODEV) // else it was unmounted
                perror("/dev/fuse");
            break;
        }
        const struct fs_in *h = (void *)in;
        const char *arg = in + 40;
        in[got] = '\0'; // (there is room)
        fs_uid = h->uid, fs_gid = h->gid;
        const uint32_t *a32 = (void *)arg;
        const uint64_t *a64 = (void *)arg;
        char *body = out + 16;
        uint64_t fh = 0;
        int err = -ENOSYS;
        size_t len = 0;
        if (h->op == 2)
        {
            fs_forget(h->node, a64[0]);
            continue;
        }
        // the name behind the arguments, for the calls that make or find one
        static const uint8_t skip[36] = { [1] = 1, [6] = 1, [8] = 17, [9] = 9, [10] = 1, [11] = 1, [12] = 9, [13] = 9, [35] = 17 };
        const char *name = h->op < 36 && skip[h->op] != 0 ? arg + skip[h->op] - 1 : NULL;
        if (h->op != 26 && h->op != 17 && !fs_path(path, h->node, name))
        {
            fs_answer(h->unique, -ESTALE, NULL, 0, out);
            continue;
        }
        if (path[0] == '\1' && name == NULL && h->op != 15 && h->op != 16 && h->op != 18 && h->op != 25 && h->op != 29 && h->op != 3)
        {
            fs_answer(h->unique, -ENOENT, NULL, 0, out);
            continue;
        }
        switch (h->op)
        {
            case 26: // INIT
            {
                uint32_t o[16] = { 7, 31, a32[2], a32[3] & (1 | 1 << 5) };
                o[5] = FS_DATA;
                o[6] = 1;
                memcpy(body, o, len = sizeof(o));
                err = a32[0] == 7 ? 0 : -EPROTO;
                break;
            }
            case 1: err = fs_entry_of((void *)body, path); len = sizeof(struct fs_entry); break;
            case 3: // GETATTR
            {
                struct fs_attr_out o = { 0 };
                struct stat st = { .st_mode = S_IFREG, .st_nlink = 0 };
                err = path[0] == '\1' ? -ENOENT : ops->stat(path, &st);
                fs_attr_of(&o.attr, &st);
                memcpy(body, &o, len = sizeof(o));
                break;
            }
            case 4: // SETATTR
            {
                struct fs_attr_out o = { 0 };
                err = fs_setattr(path, a32, &o);
                memcpy(body, &o, len = sizeof(o));
                break;
            }
            case 5: // READLINK
                err = HAVE(readlink) ? ops->readlink(path, body, 1024) : -ENOSYS;
                len = err > 0 ? (size_t)err : 0;
                break;
            case 6: // SYMLINK: the name, then the target
                err = HAVE(symlink) ? ops->symlink(arg + strlen(arg) + 1, path) : -EPERM;
                break;
            case 8: // MKNOD: CREATE is what the kernel asks first
                break;
            case 9:  err = HAVE(mkdir) ? ops->mkdir(path, a32[0] & 07777) : -EPERM; break;
            case 10: err = HAVE(unlink) ? ops->unlink(path) : -EPERM; break;
            case 11: err = HAVE(rmdir) ? ops->rmdir(path) : -EPERM; break;
            case 12: // RENAME
                err = !fs_path(path2, a64[0], name + strlen(name) + 1) ? -ESTALE : HAVE(rename) ? ops->rename(path, path2) : -EPERM;
                if (err == 0)
                    fs_moved(path, path2);
                break;
            case 13: // LINK
                err = !fs_path(path2, a64[0], NULL) ? -ESTALE : HAVE(link) ? ops->link(path2, path) : -EPERM;
                break;
            case 14: case 35: // OPEN, CREATE
                err = HAVE(open) ? ops->open(path, h->op == 14 ? (int)a32[0] & O_ACCMODE : O_RDWR | O_CREAT | O_EXCL, h->op == 14 ? 0 : a32[1] & 07777, &fh) : -ENOSYS;
                if (err >= 0 && h->op == 35)
                {
                    err = fs_entry_of((void *)body, path);
                    len = sizeof(struct fs_entry);
                    if (err < 0 && HAVE(close))
                        ops->close(path, fh);
                }
                memcpy(body + len, (uint64_t[]){ fh, 0 }, 16);
                len += 16;
                break;
            case 15: case 16: // READ, WRITE
            {
                ssize_t n = h->op == 15 ? (HAVE(read) ? ops->read(path, a64[0], body, a32[4] < FS_DATA ? a32[4] : FS_DATA, (off_t)a64[1]) : -ENOSYS)
                                        : (HAVE(write) ? ops->write(path, a64[0], arg + 40, a32[4], (off_t)a64[1]) : -EROFS);
                err = n < 0 ? (int)n : 0;
                len = h->op == 15 && n > 0 ? (size_t)n : 0;
                if (h->op == 16)
                    memcpy(body, (uint32_t[]){ (uint32_t)n, 0 }, len = 8);
                break;
            }
            case 17: // STATFS
            {
                struct fs_space s = { .block = 4096 };
                err = HAVE(space) ? ops->space(&s) : 0;
                memset(body, 0, len = 80);
                memcpy(body, (uint64_t[]){ s.blocks, s.free, s.free, s.files, s.files_free }, 40);
                memcpy(body + 40, (uint32_t[]){ (uint32_t)s.block, 255, (uint32_t)s.block }, 12);
                break;
            }
            case 18: // RELEASE
                if (HAVE(close))
                    ops->close(path, a64[0]);
                err = 0;
                break;
            case 20: case 25: err = HAVE(flush) ? ops->flush(path, a64[0]) : 0; break; // FSYNC, FLUSH
            case 27: // OPENDIR: listed whole, for as long as it is open
            {
                struct fs_dir *d = calloc(1, sizeof(*d));
                err = HAVE(list) ? ops->list(path, fs_dir_add, d) : -ENOSYS;
                memcpy(body, (uint64_t[]){ (uintptr_t)d, 0 }, len = 16);
                if (err < 0)
                    free(d->buf), free(d);
                break;
            }
            case 28: // READDIR
            {
                struct fs_dir *d = (void *)(uintptr_t)a64[0];
                if (a64[1] == 0 && d->n != 0) // from the start again: as it is now
                {
                    d->len = d->n = 0;
                    ops->list(path, fs_dir_add, d);
                }
                size_t at = a64[1] < d->len ? (size_t)a64[1] : d->len;
                err = 0;
                while (at < d->len)
                {
                    uint32_t name_len;
                    memcpy(&name_len, d->buf + at + 16, 4);
                    size_t size = (24 + name_len + 7) & ~(size_t)7;
                    if (len + size > a32[4])
                        break;
                    memcpy(body + len, d->buf + at, size);
                    len += size;
                    at += size;
                }
                break;
            }
            case 29: // RELEASEDIR
            {
                struct fs_dir *d = (void *)(uintptr_t)a64[0];
                free(d->buf);
                free(d);
                err = 0;
                break;
            }
            case 38: err = 0; break; // DESTROY
        }
        if (err >= 0 && (h->op == 6 || h->op == 9 || h->op == 13))
        {
            err = fs_entry_of((void *)body, path);
            len = sizeof(struct fs_entry);
        }
        if (err >= 0 && (h->op == 10 || h->op == 11))
            fs_moved(path, NULL);
        fs_answer(h->unique, err, body, len, out);
    }
    #undef HAVE
    free(in);
    free(out);
    return NULL;
}

// Mounts ops on dir and answers for it until it is unmounted. type: "fuse.NAME". ready: a descriptor that is written to and
// closed once it is mounted, or -1. -errno if it can't be mounted
static int fs_serve(const struct fs *ops, const char *dir, const char *type, unsigned flags, int threads, int ready)
{
    fs_.ops = ops;
    pthread_mutex_init(&fs_.lock, NULL);
    fs_.fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    if (fs_.fd < 0)
        return -errno;
    int64_t err = RAW4(SYS_FUSE_MOUNT, fs_.fd, dir, type, flags);
    if (err < 0)
        return (int)err;
    if (ready >= 0)
    {
        int null = open("/dev/null", O_RDWR); // whoever reads what it said until now need not wait for more
        for (int i = 0; i < 3; i++)
            dup2(null, i);
        if (null > 2)
            close(null);
        ssize_t n = write(ready, "", 1);
        (void)n;
        close(ready);
    }
    signal(SIGPIPE, SIG_IGN);
    pthread_t t;
    for (int i = 1; i < threads; i++)
        pthread_create(&t, NULL, fs_loop, NULL);
    fs_loop(NULL);
    return 0;
}
