// vstore (M58b): files that live on several machines at once. Every machine of the cluster (vcluster, M57) that runs the service
// "vstore" shows the same directory, /cluster; the content of each file is on two of them (copies=), its name and size on all.
//   vstore init                 on the first machine: a new, empty store
//   vstore add NAME             lets another machine of the cluster in (its service "vstore" runs already); remove NAME for good
//   vstore status               the machines, and how many pieces have fewer copies than they should
//   vstore daemon               the service. /etc/vstore: mount=/cluster copies=2 grace=300 (seconds until a missing machine's
//                               pieces are copied elsewhere)
// Two parts: pieces of files of up to 1 MiB, each named by its hash (/var/lib/vstore/chunks), and everything else (names, sizes,
// which pieces, who has them), a small database that all machines keep in the same order of changes with the Raft protocol. So
// as long as more than half of the machines are there, changes go on; with fewer, files can only be read.
// docs/DESIGN.md, "How M58b works"
// shortcut: all names and sizes are in memory (about 200 bytes a file and 100 a MiB); what a program has written is on two machines
// when it closes the file or calls fsync, and others see it when they open it 0.1 s later; no locks between machines, no S3 access
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "monocypher.h"
#include "fuse.h"

#define CHUNK (1u << 20)
#define MAX_NODES 16
#define MAX_MESSAGE (CHUNK + 4096)
#define MAX_STATE (256u << 20)
#define LOG_MAX 20000       // entries until the state is written out whole and the log starts anew

static const char *base = "/var/lib/vstore", *mountpoint_ = "/cluster", *link_command;
static char sock_path[108] = "/run/vstore/sock";
static int copies = 2, grace = 300, beat_ms = 300;

typedef uint8_t hash_t[32];

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static uint64_t wall_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}

static void die(const char *what)
{
    fprintf(stderr, "vstore: %s: %s\n", what, strerror(errno));
    exit(1);
}

// ---- bytes: what goes to disk and over the wire ----

struct buf { uint8_t *p; size_t n, room; };

static void put(struct buf *b, const void *p, size_t n)
{
    if (b->n + n > b->room && (b->p = realloc(b->p, b->room = (b->n + n) * 2 + 64)) == NULL)
        die("memory");
    memcpy(b->p + b->n, p, n);
    b->n += n;
}

static void put64(struct buf *b, uint64_t v) { put(b, &v, 8); }
static void put_str(struct buf *b, const char *s) { put64(b, strlen(s)); put(b, s, strlen(s)); }

struct in { const uint8_t *p, *end; bool bad; };

static const void *take(struct in *i, size_t n)
{
    static const uint8_t zeros[64];
    if ((size_t)(i->end - i->p) < n)
        return i->bad = true, n <= sizeof(zeros) ? zeros : NULL;
    i->p += n;
    return i->p - n;
}

static uint64_t take64(struct in *i)
{
    uint64_t v;
    memcpy(&v, take(i, 8), 8);
    return v;
}

static char *take_str(struct in *i) // to be freed; "" if it is wrong
{
    uint64_t n = take64(i);
    const char *p = n <= 4096 && !i->bad ? take(i, n) : NULL;
    if (p == NULL)
        i->bad = true;
    return p != NULL ? strndup(p, n) : strdup("");
}

static bool io_all(int fd, void *buf, size_t n, bool out, int timeout_ms)
{
    for (uint8_t *p = buf; n > 0;)
    {
        struct pollfd w = { fd, out ? POLLOUT : POLLIN, 0 };
        if (timeout_ms >= 0 && poll(&w, 1, timeout_ms) != 1)
            return false;
        ssize_t r = out ? write(fd, p, n) : read(fd, p, n);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return false;
        p += r, n -= (size_t)r;
    }
    return true;
}

// ---- the database: files by number, pieces by hash ----

struct name { char *name; uint64_t ino; };
struct node { uint64_t ino, size, mtime, ctime, atime; uint32_t mode, uid, gid, nlink; uint64_t parent;
              union { struct { struct name *names; uint32_t n, room; } dir; struct { hash_t *chunks; uint64_t n; } file; char *target; };
              struct node *next; };
struct chunk { hash_t hash; uint64_t refs, holders; struct chunk *next; }; // holders: a bit for each machine
struct member { bool used; char name[64]; };
struct done { uint8_t id[16]; int64_t result; };

#define BUCKETS (1 << 16)
#define DONE 4096
static struct state
{
    struct node *nodes[BUCKETS];
    struct chunk *chunks[BUCKETS];
    uint64_t next_ino, files, pieces, applied, applied_term;
    struct member members[MAX_NODES];
    struct done done[DONE]; // the last changes, by who asked: one that is asked for twice happens once
} db;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; // the database, the log, the elections
static pthread_cond_t moved = PTHREAD_COND_INITIALIZER; // something in them changed

enum op { OP_NONE, OP_MAKE, OP_UNLINK, OP_RMDIR, OP_RENAME, OP_LINK, OP_ATTR, OP_WRITE, OP_HOLD, OP_MEMBER };

static struct node *node_of(uint64_t ino)
{
    struct node *n = db.nodes[ino % BUCKETS];
    while (n != NULL && n->ino != ino)
        n = n->next;
    return n;
}

static struct chunk *chunk_of(const uint8_t *hash, bool make)
{
    uint32_t b;
    memcpy(&b, hash, 4);
    struct chunk *c = db.chunks[b % BUCKETS];
    while (c != NULL && memcmp(c->hash, hash, 32) != 0)
        c = c->next;
    if (c == NULL && make)
    {
        c = calloc(1, sizeof(*c));
        memcpy(c->hash, hash, 32);
        c->next = db.chunks[b % BUCKETS];
        db.chunks[b % BUCKETS] = c;
        db.pieces++;
    }
    return c;
}

static bool is_hole(const uint8_t *hash)
{
    static const hash_t none;
    return memcmp(hash, none, 32) == 0;
}

static void chunk_drop(const uint8_t *hash)
{
    if (is_hole(hash))
        return;
    struct chunk *c = chunk_of(hash, false);
    if (c == NULL || --c->refs > 0)
        return;
    uint32_t b;
    memcpy(&b, hash, 4);
    struct chunk **at = &db.chunks[b % BUCKETS];
    while (*at != c)
        at = &(*at)->next;
    *at = c->next;
    free(c);
    db.pieces--;
}

// where name is in dir, or where it would go
static uint32_t name_at(const struct node *dir, const char *name, bool *there)
{
    uint32_t low = 0, high = dir->dir.n;
    *there = false;
    while (low < high)
    {
        uint32_t mid = (low + high) / 2;
        int c = strcmp(dir->dir.names[mid].name, name);
        if (c == 0)
            return *there = true, mid;
        if (c < 0)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}

static void name_add(struct node *dir, const char *name, uint64_t ino)
{
    bool there;
    uint32_t at = name_at(dir, name, &there);
    if (dir->dir.n == dir->dir.room)
        dir->dir.names = realloc(dir->dir.names, (dir->dir.room = dir->dir.room * 2 + 8) * sizeof(struct name));
    memmove(dir->dir.names + at + 1, dir->dir.names + at, (dir->dir.n - at) * sizeof(struct name));
    dir->dir.names[at] = (struct name){ strdup(name), ino };
    dir->dir.n++;
}

static void name_remove(struct node *dir, uint32_t at)
{
    free(dir->dir.names[at].name);
    dir->dir.n--;
    memmove(dir->dir.names + at, dir->dir.names + at + 1, (dir->dir.n - at) * sizeof(struct name));
}

static struct node *node_new(uint64_t ino, uint32_t mode)
{
    struct node *n = calloc(1, sizeof(*n));
    n->ino = ino;
    n->mode = mode;
    n->next = db.nodes[ino % BUCKETS];
    db.nodes[ino % BUCKETS] = n;
    db.files++;
    return n;
}

static void node_free(struct node *n)
{
    struct node **at = &db.nodes[n->ino % BUCKETS];
    while (*at != n)
        at = &(*at)->next;
    *at = n->next;
    if (S_ISDIR(n->mode))
    {
        for (uint32_t i = 0; i < n->dir.n; i++)
            free(n->dir.names[i].name);
        free(n->dir.names);
    }
    else if (S_ISLNK(n->mode))
        free(n->target);
    else
    {
        for (uint64_t i = 0; i < n->file.n; i++)
            chunk_drop(n->file.chunks[i]);
        free(n->file.chunks);
    }
    free(n);
    db.files--;
}

static void chunks_resize(struct node *f, uint64_t n)
{
    for (uint64_t i = n; i < f->file.n; i++)
        chunk_drop(f->file.chunks[i]);
    if (n > f->file.n || n == 0)
        f->file.chunks = realloc(f->file.chunks, (n != 0 ? n : 1) * sizeof(hash_t));
    if (n > f->file.n)
        memset(f->file.chunks + f->file.n, 0, (n - f->file.n) * sizeof(hash_t));
    f->file.n = n;
}

// one name less
static void node_unlink(struct node *n, uint64_t now)
{
    n->ctime = now;
    if (--n->nlink == 0)
        node_free(n);
}

static uint64_t chunks_in(uint64_t size) { return (size + CHUNK - 1) / CHUNK; }

// OP_MEMBER: name, there or gone. The place it has in m, or -errno
static int64_t member_op(struct member *m, struct in *i)
{
    char *name = take_str(i);
    bool there = take64(i);
    int k = 0, empty = -1;
    for (; k < MAX_NODES && !(m[k].used && strcmp(m[k].name, name) == 0); k++)
        if (!m[k].used && empty < 0)
            empty = k;
    bool known = k < MAX_NODES;
    if (known && !there)
        m[k].used = false;
    else if (!known && there && empty >= 0 && name[0] != '\0' && strlen(name) < 64)
    {
        m[k = empty].used = known = true;
        strcpy(m[k].name, name);
    }
    free(name);
    return known ? k : there ? -ENOSPC : -ENOENT;
}

// Makes one change; every machine does the same ones in the same order and must come to the same result, so nothing in here may
// depend on the machine or the clock. 0 or a number, or -errno
static int64_t apply_op(struct in *i)
{
    uint64_t op = take64(i), now = take64(i);
    switch (op)
    {
    case OP_MAKE: // parent, name, mode, uid, gid, target
    {
        struct node *dir = node_of(take64(i));
        char *name = take_str(i), *target;
        uint32_t mode = (uint32_t)take64(i), uid = (uint32_t)take64(i), gid = (uint32_t)take64(i);
        target = take_str(i);
        bool there = false;
        int64_t r = i->bad || name[0] == '\0' ? -EINVAL : dir == NULL ? -ENOENT : !S_ISDIR(dir->mode) ? -ENOTDIR : (name_at(dir, name, &there), there ? -EEXIST : 0);
        if (r == 0)
        {
            struct node *n = node_new(db.next_ino++, mode);
            n->uid = uid, n->gid = gid, n->parent = dir->ino;
            n->mtime = n->ctime = n->atime = now;
            n->nlink = 1;
            if (S_ISLNK(mode))
                n->target = strdup(target), n->size = strlen(target);
            name_add(dir, name, n->ino);
            dir->mtime = dir->ctime = now;
            r = (int64_t)n->ino;
        }
        free(name), free(target);
        return r;
    }
    case OP_UNLINK:
    case OP_RMDIR: // parent, name
    {
        struct node *dir = node_of(take64(i)), *n;
        char *name = take_str(i);
        bool there = false;
        uint32_t at = 0;
        int64_t r = i->bad ? -EINVAL : dir == NULL || !S_ISDIR(dir->mode) ? -ENOENT : (at = name_at(dir, name, &there), there ? 0 : -ENOENT);
        free(name);
        if (r != 0)
            return r;
        n = node_of(dir->dir.names[at].ino);
        if (op == OP_RMDIR ? !S_ISDIR(n->mode) : S_ISDIR(n->mode))
            return op == OP_RMDIR ? -ENOTDIR : -EISDIR;
        if (op == OP_RMDIR && n->dir.n != 0)
            return -ENOTEMPTY;
        name_remove(dir, at);
        dir->mtime = dir->ctime = now;
        node_unlink(n, now);
        return 0;
    }
    case OP_RENAME: // parent, name, new parent, new name
    {
        struct node *from = node_of(take64(i));
        char *a = take_str(i);
        struct node *to = node_of(take64(i));
        char *b = take_str(i);
        bool there = false, taken = false;
        int64_t r = i->bad || b[0] == '\0' ? -EINVAL : from == NULL || to == NULL || !S_ISDIR(from->mode) || !S_ISDIR(to->mode) ? -ENOENT : 0;
        uint32_t at = r == 0 ? name_at(from, a, &there) : 0, over = r == 0 ? name_at(to, b, &taken) : 0;
        if (r == 0 && !there)
            r = -ENOENT;
        struct node *n = r == 0 ? node_of(from->dir.names[at].ino) : NULL, *old = r == 0 && taken ? node_of(to->dir.names[over].ino) : NULL;
        for (struct node *up = r == 0 && S_ISDIR(n->mode) ? to : NULL; up != NULL && r == 0; up = up->ino != 1 ? node_of(up->parent) : NULL)
            if (up == n)
                r = -EINVAL; // into itself
        if (r == 0 && old != NULL && old != n)
            r = S_ISDIR(old->mode) && !S_ISDIR(n->mode) ? -EISDIR : !S_ISDIR(old->mode) && S_ISDIR(n->mode) ? -ENOTDIR : S_ISDIR(old->mode) && old->dir.n != 0 ? -ENOTEMPTY : 0;
        if (r == 0 && old != n)
        {
            if (old != NULL)
                name_remove(to, over), node_unlink(old, now);
            name_remove(from, name_at(from, a, &there));
            name_add(to, b, n->ino);
            n->parent = to->ino;
            n->ctime = from->mtime = from->ctime = to->mtime = to->ctime = now;
        }
        free(a), free(b);
        return r;
    }
    case OP_LINK: // file, new parent, new name
    {
        struct node *n = node_of(take64(i)), *dir = node_of(take64(i));
        char *name = take_str(i);
        bool there = false;
        int64_t r = i->bad ? -EINVAL : n == NULL || dir == NULL || !S_ISDIR(dir->mode) ? -ENOENT : S_ISDIR(n->mode) ? -EPERM : (name_at(dir, name, &there), there ? -EEXIST : 0);
        if (r == 0)
        {
            name_add(dir, name, n->ino);
            n->nlink++;
            n->ctime = dir->mtime = dir->ctime = now;
        }
        free(name);
        return r;
    }
    case OP_ATTR: // file, which (1 mode, 2 uid, 4 gid, 8 atime, 16 mtime), the five
    {
        struct node *n = node_of(take64(i));
        uint64_t which = take64(i), v[5];
        for (int k = 0; k < 5; k++)
            v[k] = take64(i);
        if (i->bad || n == NULL)
            return i->bad ? -EINVAL : -ENOENT;
        if (which & 1)
            n->mode = (n->mode & S_IFMT) | (v[0] & 07777);
        if (which & 2)
            n->uid = (uint32_t)v[1];
        if (which & 4)
            n->gid = (uint32_t)v[2];
        if (which & 8)
            n->atime = v[3];
        if (which & 16)
            n->mtime = v[4];
        n->ctime = now;
        return 0;
    }
    case OP_WRITE: // file, its size now, how many pieces: which one, hash, holders
    {
        struct node *n = node_of(take64(i));
        uint64_t size = take64(i), count = take64(i);
        if (i->bad || n == NULL || !S_ISREG(n->mode))
            return i->bad ? -EINVAL : -ENOENT;
        chunks_resize(n, chunks_in(size));
        for (uint64_t k = 0; k < count; k++)
        {
            uint64_t at = take64(i);
            const uint8_t *hash = take(i, 32);
            uint64_t holders = take64(i);
            if (i->bad)
                return -EINVAL;
            if (at >= n->file.n)
                continue;
            hash_t old;
            memcpy(old, n->file.chunks[at], 32);
            if (!is_hole(hash))
            {
                struct chunk *c = chunk_of(hash, true);
                c->refs++;
                c->holders |= holders;
            }
            memcpy(n->file.chunks[at], hash, 32);
            chunk_drop(old);
        }
        n->size = size;
        n->mtime = n->ctime = now;
        return 0;
    }
    case OP_HOLD: // how many: hash, holders to add, holders to take away
    {
        uint64_t count = take64(i);
        for (uint64_t k = 0; k < count && !i->bad; k++)
        {
            struct chunk *c = chunk_of(take(i, 32), false);
            uint64_t more = take64(i), fewer = take64(i);
            if (c != NULL && !i->bad)
                c->holders = (c->holders | more) & ~fewer;
        }
        return 0;
    }
    case OP_MEMBER: // name, there or gone
    {
        struct in same = *i;
        free(take_str(&same));
        bool there = take64(&same);
        int64_t r = member_op(db.members, i);
        for (int b = 0; b < BUCKETS && r >= 0 && !there; b++)
            for (struct chunk *c = db.chunks[b]; c != NULL; c = c->next)
                c->holders &= ~(1ull << r);
        return r;
    }
    }
    return op == OP_NONE ? 0 : -EINVAL;
}

// an entry of the log: 16 bytes of who asked, then the change
static int64_t apply(const uint8_t *p, size_t n)
{
    struct in i = { p, p + n, false };
    const uint8_t *id = take(&i, 16);
    uint32_t slot;
    memcpy(&slot, id, 4);
    struct done *d = &db.done[slot % DONE];
    static const uint8_t nobody[16];
    bool asked = memcmp(id, nobody, 16) != 0;
    if (asked && memcmp(d->id, id, 16) == 0)
        return d->result;
    int64_t r = apply_op(&i);
    if (asked)
        memcpy(d->id, id, 16), d->result = r;
    return r;
}

static void db_clear(void)
{
    for (int b = 0; b < BUCKETS; b++)
        while (db.nodes[b] != NULL)
            node_free(db.nodes[b]);
    memset(&db, 0, sizeof(db));
    db.next_ino = 2;
}

static void db_save(struct buf *b)
{
    put(b, "VSTORE1\n", 8);
    put64(b, db.applied), put64(b, db.applied_term), put64(b, db.next_ino);
    put(b, db.members, sizeof(db.members));
    put(b, db.done, sizeof(db.done));
    put64(b, db.pieces);
    for (int k = 0; k < BUCKETS; k++)
        for (struct chunk *c = db.chunks[k]; c != NULL; c = c->next)
            put(b, c->hash, 32), put64(b, c->holders);
    put64(b, db.files);
    for (int k = 0; k < BUCKETS; k++)
        for (struct node *n = db.nodes[k]; n != NULL; n = n->next)
        {
            put(b, n, offsetof(struct node, parent) + 8);
            if (S_ISDIR(n->mode))
            {
                put64(b, n->dir.n);
                for (uint32_t j = 0; j < n->dir.n; j++)
                    put64(b, n->dir.names[j].ino), put_str(b, n->dir.names[j].name);
            }
            else if (S_ISLNK(n->mode))
                put_str(b, n->target);
            else
                put64(b, n->file.n), put(b, n->file.chunks, n->file.n * 32);
        }
}

static bool db_load(const uint8_t *p, size_t len)
{
    struct in i = { p, p + len, false };
    if (memcmp(take(&i, 8), "VSTORE1\n", 8) != 0)
        return false;
    db_clear();
    db.applied = take64(&i), db.applied_term = take64(&i), db.next_ino = take64(&i);
    const void *m = take(&i, sizeof(db.members)), *d = take(&i, sizeof(db.done));
    if (i.bad)
        return false;
    memcpy(db.members, m, sizeof(db.members));
    memcpy(db.done, d, sizeof(db.done));
    for (uint64_t n = take64(&i); n > 0 && !i.bad; n--)
    {
        struct chunk *c = chunk_of(take(&i, 32), true);
        c->holders = take64(&i);
    }
    for (uint64_t k = take64(&i); k > 0 && !i.bad; k--)
    {
        struct node head;
        memcpy(&head, take(&i, offsetof(struct node, parent) + 8) ?: &(struct node){ 0 }, offsetof(struct node, parent) + 8);
        if (i.bad)
            break;
        struct node *n = node_new(head.ino, head.mode);
        memcpy(n, &head, offsetof(struct node, parent) + 8);
        if (S_ISDIR(n->mode))
        {
            uint64_t names = take64(&i);
            for (; names > 0 && !i.bad; names--)
            {
                uint64_t ino = take64(&i);
                char *name = take_str(&i);
                if (!i.bad)
                    name_add(n, name, ino);
                free(name);
            }
        }
        else if (S_ISLNK(n->mode))
            n->target = take_str(&i);
        else
        {
            uint64_t c = take64(&i);
            const uint8_t *all = c <= (uint64_t)(i.end - i.p) / 32 ? take(&i, c * 32) : (i.bad = true, NULL);
            if (all == NULL || i.bad)
                break;
            chunks_resize(n, c);
            memcpy(n->file.chunks, all, c * 32);
            for (uint64_t j = 0; j < c; j++)
                if (!is_hole(all + j * 32))
                    chunk_of(all + j * 32, true)->refs++;
        }
    }
    return !i.bad;
}

// ---- the log on disk ----
// log: an entry is its length, term and a hash of everything in it, then the bytes. Entry k of it is number base_index + 1 + k.
// state: the database as it was after entry base_index. vote: the term, and whom this machine chose in it.

struct entry { uint64_t term, at; uint32_t len; uint8_t *data; }; // at: where it is in the file
static struct entry *entries;
static uint64_t nentries, entries_room, base_index, base_term, log_end;
static int log_fd = -1, dir_fd = -1;
static uint64_t term, commit;
static int voted = -1, me = -1; // me: this machine's place in db.members; -1 as long as it isn't in a store

// Who belongs to the store as the log has it, agreed on or not: votes and majorities are counted among them (one that restarts
// doesn't know yet what is agreed on, and must not take itself for the only one)
static struct member conf[MAX_NODES];
static uint64_t next_[MAX_NODES], match[MAX_NODES]; // the leader: the entry machine k gets next, and the last it surely has
static uint64_t told[MAX_NODES];        // the commit that machine k knows of
static int64_t up[MAX_NODES];           // when machine k answered last; a new leader gives everybody `grace` from its start

static void conf_entry(const uint8_t *p, uint32_t n)
{
    struct in i = { p + 16, p + n, false };
    if (take64(&i) != OP_MEMBER)
        return;
    take64(&i);
    int64_t k = member_op(conf, &i);
    if (k >= 0) // what is known about that place was another machine's
        match[k] = told[k] = 0, next_[k] = 1, up[k] = now_ms();
}

static void conf_reset(void)
{
    memcpy(conf, db.members, sizeof(conf));
    for (uint64_t k = db.applied - base_index; k < nentries; k++)
        conf_entry(entries[k].data, entries[k].len);
}

static char *in_base(const char *name)
{
    static _Thread_local char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", base, name);
    return path;
}

static uint64_t last_index(void) { return base_index + nentries; }
static uint64_t term_at(uint64_t index) { return index <= base_index ? base_term : entries[index - base_index - 1].term; }

static void write_whole(const char *name, const void *p, size_t n)
{
    char new[64];
    snprintf(new, sizeof(new), "%s.new", name);
    int fd = open(in_base(new), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0 || !io_all(fd, (void *)p, n, true, -1) || fsync(fd) < 0 || close(fd) < 0)
        die(in_base(new));
    char from[PATH_MAX];
    strcpy(from, in_base(new));
    if (rename(from, in_base(name)) < 0 || fsync(dir_fd) < 0)
        die(in_base(name));
}

static uint8_t *read_whole(const char *name, size_t *n)
{
    int fd = open(in_base(name), O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0)
        return NULL;
    fstat(fd, &st);
    uint8_t *p = malloc((size_t)st.st_size + 1);
    *n = (size_t)st.st_size;
    if (p == NULL || !io_all(fd, p, *n, false, -1))
        die(in_base(name));
    close(fd);
    return p;
}

static void vote_save(void)
{
    write_whole("vote", (uint64_t[]){ term, (uint64_t)(int64_t)voted, (uint64_t)(int64_t)me }, 24);
}

static void entry_hash(uint8_t out[16], uint64_t t, const uint8_t *data, uint32_t len)
{
    crypto_blake2b_ctx c;
    crypto_blake2b_init(&c, 16);
    crypto_blake2b_update(&c, (uint8_t *)&t, 8);
    crypto_blake2b_update(&c, data, len);
    crypto_blake2b_final(&c, out);
}

static void log_add(uint64_t t, const uint8_t *data, uint32_t len, bool disk)
{
    if (nentries == entries_room)
        entries = realloc(entries, (entries_room = entries_room * 2 + 256) * sizeof(*entries));
    struct entry *e = &entries[nentries++];
    *e = (struct entry){ t, log_end, len, malloc(len) };
    memcpy(e->data, data, len);
    conf_entry(data, len);
    if (disk)
    {
        struct buf b = { 0 };
        uint8_t h[16];
        entry_hash(h, t, data, len);
        put64(&b, len), put64(&b, t), put(&b, h, 16), put(&b, data, len);
        if (pwrite(log_fd, b.p, b.n, (off_t)log_end) != (ssize_t)b.n)
            die("log"); // the disk is full or broken: better gone than wrong
        free(b.p);
    }
    log_end += 32 + len;
}

static void log_sync(void)
{
    if (fdatasync(log_fd) < 0)
        die("log");
}

// entries after index are gone (another machine's were agreed on)
static void log_cut(uint64_t index)
{
    while (last_index() > index)
    {
        log_end = entries[nentries - 1].at;
        free(entries[--nentries].data);
    }
    conf_reset();
    if (ftruncate(log_fd, (off_t)log_end) < 0)
        die("log");
}

// the log starts over behind what the database has; kept: the entries that are still to come
static void log_restart(void)
{
    struct buf b = { 0 };
    uint64_t skip = db.applied - base_index;
    db_save(&b);
    write_whole("state", b.p, b.n);
    free(b.p);
    struct entry *old = entries;
    uint64_t n = nentries;
    entries = NULL;
    nentries = entries_room = log_end = 0;
    int fd = open(in_base("log.new"), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        die(in_base("log.new"));
    close(log_fd);
    log_fd = fd;
    base_index = db.applied;
    base_term = db.applied_term;
    if (pwrite(log_fd, (uint64_t[]){ base_index, base_term }, 16, 0) != 16)
        die("log");
    log_end = 16;
    for (uint64_t k = 0; k < n; k++)
    {
        if (k >= skip)
            log_add(old[k].term, old[k].data, old[k].len, true);
        free(old[k].data);
    }
    free(old);
    conf_reset();
    log_sync();
    char from[PATH_MAX];
    strcpy(from, in_base("log.new"));
    if (rename(from, in_base("log")) < 0 || fsync(dir_fd) < 0)
        die("log");
}

static void log_open(void)
{
    size_t n = 0, at = 16;
    mkdir(base, 0700);
    mkdir(in_base("chunks"), 0700);
    dir_fd = open(base, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int lock = open(in_base("lock"), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    struct flock w = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    if (dir_fd < 0 || lock < 0 || fcntl(lock, F_SETLK, &w) < 0)
        die(base);
    uint8_t *v = read_whole("vote", &n);
    if (v != NULL && n >= 24)
    {
        uint64_t x[3];
        memcpy(x, v, 24);
        term = x[0], voted = (int)(int64_t)x[1], me = (int)(int64_t)x[2];
    }
    free(v);
    db_clear();
    uint8_t *s = read_whole("state", &n);
    if (s != NULL && !db_load(s, n))
        fprintf(stderr, "vstore: %s is damaged. Move it and %s/log away and let this machine in again\n", in_base("state"), base), exit(1);
    free(s);
    uint8_t *l = read_whole("log", &n);
    log_fd = open(in_base("log"), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (log_fd < 0)
        die("log");
    base_index = commit = db.applied;
    base_term = db.applied_term;
    conf_reset();
    if (l == NULL || n < 16)
    {
        if (pwrite(log_fd, (uint64_t[]){ base_index, base_term }, 16, 0) != 16)
            die("log");
        log_end = 16;
        free(l);
        return;
    }
    // the state may be newer than the log: a power cut between the two
    uint64_t index;
    memcpy(&index, l, 8);
    log_end = 16;
    bool rewrite = index != base_index;
    while (n - at >= 32)
    {
        uint64_t len, t;
        uint8_t h[16];
        memcpy(&len, l + at, 8), memcpy(&t, l + at + 8, 8);
        if (len > n - at - 32)
            break;
        entry_hash(h, t, l + at + 32, (uint32_t)len);
        if (memcmp(h, l + at + 16, 16) != 0)
            break; // half written when the power went: nobody was told that it is there
        if (++index > base_index)
            log_add(t, l + at + 32, (uint32_t)len, false);
        at += 32 + len;
    }
    free(l);
    if (rewrite)
        log_restart();
    else if (ftruncate(log_fd, (off_t)log_end) < 0)
        die("log");
}

// ---- pieces on this machine's disk ----

static void chunk_path(char out[PATH_MAX], const uint8_t *hash)
{
    int n = snprintf(out, PATH_MAX, "%s/chunks/%02x/", base, hash[0]);
    for (int i = 1; i < 32; i++)
        n += sprintf(out + n, "%02x", hash[i]);
}

static void hash_of(hash_t out, const void *p, size_t n)
{
    crypto_blake2b(out, 32, p, n);
}

static bool chunk_here(const uint8_t *hash)
{
    char path[PATH_MAX];
    chunk_path(path, hash);
    return access(path, F_OK) == 0;
}

static pthread_mutex_t sweeping = PTHREAD_MUTEX_INITIALIZER;

static int chunk_store(const uint8_t *hash, const void *p, size_t n)
{
    static uint32_t count;
    char path[PATH_MAX], new[PATH_MAX];
    chunk_path(path, hash);
    pthread_mutex_lock(&sweeping);
    bool here = utimensat(AT_FDCWD, path, NULL, 0) == 0; // sweep() leaves new ones alone
    pthread_mutex_unlock(&sweeping);
    if (here)
        return 0;
    snprintf(new, sizeof(new), "%s/chunks/%02x", base, hash[0]);
    mkdir(new, 0700);
    snprintf(new, sizeof(new), "%s/chunks/%02x/new-%u", base, hash[0], __atomic_add_fetch(&count, 1, __ATOMIC_RELAXED));
    int fd = open(new, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return -errno;
    int err = !io_all(fd, (void *)p, n, true, -1) || fdatasync(fd) < 0 ? -errno : 0;
    close(fd);
    if (err == 0 && rename(new, path) < 0)
        err = -errno;
    if (err != 0)
        unlink(new);
    else
    {
        snprintf(new, sizeof(new), "%s/chunks/%02x", base, hash[0]);
        int dir = open(new, O_RDONLY | O_DIRECTORY | O_CLOEXEC); // its name must survive too
        fsync(dir);
        close(dir);
    }
    return err;
}

// its length, or -1; one that isn't what its name says is deleted, and copied from elsewhere later
static ssize_t chunk_load(const uint8_t *hash, uint8_t *out)
{
    char path[PATH_MAX];
    struct stat st;
    hash_t is;
    chunk_path(path, hash);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    bool ok = fstat(fd, &st) == 0 && st.st_size <= CHUNK && io_all(fd, out, (size_t)st.st_size, false, -1);
    close(fd);
    if (ok)
        hash_of(is, out, (size_t)st.st_size);
    if (ok && memcmp(is, hash, 32) == 0)
        return (ssize_t)st.st_size;
    fprintf(stderr, "vstore: %s is damaged\n", path);
    unlink(path);
    return -1;
}

// ---- the other machines ----
// Three links to each, so that a long one doesn't hold up a short one: elections and the log; changes; pieces. A link is a
// process whose input and output lead to the other machine's vstore: SSH, or $VSTORE_LINK for the tests. A message is its
// length (4 bytes), its kind (1) and the rest; each has one answer.

enum msg { M_VOTE = 1, M_APPEND, M_STATE, M_CHANGE, M_FRESH, M_PUT, M_GET, M_COPY, M_STATUS, M_MEMBER, M_HELLO };
enum { L_LOG, L_CHANGE, L_PIECE, LINKS };

struct link { pthread_mutex_t lock; pid_t pid; int in, out; int64_t again; };
static struct link links[MAX_NODES][LINKS];

static void link_drop(struct link *l)
{
    if (l->pid > 0)
    {
        close(l->in), close(l->out);
        kill(l->pid, SIGKILL);
        waitpid(l->pid, NULL, 0);
    }
    l->pid = 0;
    l->again = now_ms() + 1000;
}

static bool link_up(struct link *l, const char *name)
{
    int a[2], b[2];
    if (l->pid > 0)
        return true;
    if (now_ms() < l->again)
        return false;
    if (pipe2(a, O_CLOEXEC) < 0)
        return false;
    if (pipe2(b, O_CLOEXEC) < 0)
        return close(a[0]), close(a[1]), false;
    pid_t pid = fork();
    if (pid == 0)
    {
        dup2(a[0], 0), dup2(b[1], 1);
        signal(SIGPIPE, SIG_DFL);
        if (link_command != NULL)
            execl("/bin/sh", "sh", "-c", link_command, "sh", name, (char *)NULL);
        else
            execl("/bin/vcluster", "vcluster", "connect", name, "store", (char *)NULL);
        _exit(127);
    }
    close(a[0]), close(b[1]);
    if (pid < 0)
        return close(a[1]), close(b[0]), false;
    l->pid = pid, l->out = a[1], l->in = b[0];
    return true;
}

static bool send_msg(int fd, int kind, const struct buf *b, int timeout)
{
    uint8_t head[5];
    uint32_t n = (uint32_t)(b != NULL ? b->n : 0);
    memcpy(head, &n, 4);
    head[4] = (uint8_t)kind;
    return io_all(fd, head, 5, true, timeout) && (n == 0 || io_all(fd, b->p, n, true, timeout));
}

// room is made in b; the kind of the message, or 0
static int get_msg(int fd, struct buf *b, size_t most, int timeout)
{
    uint8_t head[5];
    uint32_t n;
    if (!io_all(fd, head, 5, false, timeout))
        return 0;
    memcpy(&n, head, 4);
    if (n > most)
        return 0;
    if (b->room < n && (b->p = realloc(b->p, b->room = n)) == NULL)
        die("memory");
    b->n = n;
    return n == 0 || io_all(fd, b->p, n, false, timeout < 0 ? 10000 : timeout) ? head[4] : 0;
}

// asks machine k; false: it can't be reached. mu must not be held
static bool ask(int k, int which, int kind, const struct buf *q, struct buf *a, int timeout)
{
    char name[64];
    pthread_mutex_lock(&mu);
    strcpy(name, conf[k].name);
    pthread_mutex_unlock(&mu);
    struct link *l = &links[k][which];
    pthread_mutex_lock(&l->lock);
    bool ok = link_up(l, name) && send_msg(l->out, kind, q, timeout) && get_msg(l->in, a, kind == M_GET ? MAX_MESSAGE : 65536, timeout) != 0;
    if (!ok && l->pid > 0)
        link_drop(l);
    pthread_mutex_unlock(&l->lock);
    return ok;
}

// ---- Raft (Ongaro and Ousterhout, "In Search of an Understandable Consensus Algorithm") ----

static enum { FOLLOWER, CANDIDATE, LEADER } role;
static int leader = -1;                 // as far as this machine knows
static int64_t heard, patience;         // when the leader was heard last; how long until this one tries to be it
static int64_t seen[MAX_NODES];         // when machine k was asked what it answered last
static uint64_t member_change;          // the entry with the last change of who belongs to the store
static int64_t trust;                   // when a leader was heard last, or this program began: until a while later nobody else gets a vote
static bool voted_for_me[MAX_NODES];

static void new_patience(void)
{
    uint32_t r;
    if (getentropy(&r, 4) != 0)
        die("getentropy");
    heard = now_ms();
    patience = beat_ms * 5 + r % (uint32_t)(beat_ms * 5);
}

static int majority(void)
{
    int n = 0;
    for (int k = 0; k < MAX_NODES; k++)
        n += conf[k].used;
    return n / 2 + 1;
}

static void step_down(uint64_t t)
{
    if (t > term)
    {
        term = t;
        voted = -1;
        vote_save();
    }
    if (role != FOLLOWER)
        new_patience();
    role = FOLLOWER;
    pthread_cond_broadcast(&moved);
}

static void apply_all(void)
{
    bool some = false;
    for (; db.applied < commit; some = true)
    {
        struct entry *e = &entries[db.applied - base_index];
        apply(e->data, e->len);
        db.applied++;
        db.applied_term = e->term;
    }
    if (role == LEADER && !db.members[me].used) // it took itself out
        role = FOLLOWER, leader = -1;
    if (some && nentries > LOG_MAX && db.applied - base_index > LOG_MAX / 2)
        log_restart();
    if (some)
        pthread_cond_broadcast(&moved);
}

// the leader: what a majority has is agreed on
static void count_commit(void)
{
    match[me] = last_index();
    for (uint64_t i = last_index(); i > commit && term_at(i) == term; i--)
    {
        int n = 0;
        for (int k = 0; k < MAX_NODES; k++)
            n += conf[k].used && match[k] >= i;
        if (n >= majority())
        {
            commit = i;
            apply_all();
            return;
        }
    }
}

static void become_leader(void)
{
    static const uint8_t nothing[16 + 16]; // OP_NONE: with it everything before is agreed on, too
    role = LEADER;
    leader = me;
    for (int k = 0; k < MAX_NODES; k++)
        next_[k] = last_index() + 1, match[k] = told[k] = 0, up[k] = now_ms();
    member_change = last_index() + 1; // one may be under way from the last leader
    log_add(term, nothing, sizeof(nothing), true);
    log_sync();
    count_commit();
    pthread_cond_broadcast(&moved);
}

// whether a majority answered so lately that nobody else can be the leader
static bool leads_surely(void)
{
    int n = 0;
    for (int k = 0; k < MAX_NODES; k++)
        n += conf[k].used && (k == me || now_ms() - seen[k] < beat_ms * 4);
    return role == LEADER && n >= majority() && commit >= base_index && term_at(commit) == term;
}

// for each other machine: votes, the log, or a sign of life
static void *peer_thread(void *arg)
{
    int k = (int)(intptr_t)arg;
    struct buf q = { 0 }, a = { 0 };
    for (;;)
    {
        pthread_mutex_lock(&mu);
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += (long)beat_ms * 1000000;
        until.tv_sec += until.tv_nsec / 1000000000;
        until.tv_nsec %= 1000000000;
        bool mine = conf[k].used && k != me && me >= 0;
        while (!mine || role == FOLLOWER || (role == CANDIDATE && voted_for_me[k]) || (role == LEADER && next_[k] > last_index() && told[k] == commit))
        {
            if (pthread_cond_timedwait(&moved, &mu, &until) == ETIMEDOUT)
                break;
            mine = conf[k].used && k != me && me >= 0;
        }
        mine = conf[k].used && k != me && me >= 0;
        if (!mine || role == FOLLOWER || (role == CANDIDATE && voted_for_me[k]))
        {
            pthread_mutex_unlock(&mu);
            continue;
        }
        q.n = 0;
        int kind;
        uint64_t asked_term = term, prev = 0, sent = 0, commit_sent = commit;
        put64(&q, term), put64(&q, (uint64_t)me), put64(&q, (uint64_t)k); // k: a machine that was just let in learns its number here
        if (role == CANDIDATE)
        {
            kind = M_VOTE;
            put64(&q, last_index()), put64(&q, term_at(last_index()));
        }
        else if (next_[k] <= base_index)
        {
            // it is too far behind for the log, or new
            kind = M_STATE;
            db_save(&q);
            sent = db.applied;
        }
        else
        {
            kind = M_APPEND;
            prev = next_[k] - 1;
            put64(&q, prev), put64(&q, term_at(prev)), put64(&q, commit);
            uint64_t n = 0;
            size_t at = q.n;
            put64(&q, 0);
            for (uint64_t i = prev + 1; i <= last_index() && q.n < CHUNK / 2; i++, n++)
            {
                struct entry *e = &entries[i - base_index - 1];
                put64(&q, e->term), put64(&q, e->len), put(&q, e->data, e->len);
            }
            memcpy(q.p + at, &n, 8);
            sent = prev + n;
        }
        pthread_mutex_unlock(&mu);
        int64_t started = now_ms();
        bool ok = ask(k, L_LOG, kind, &q, &a, kind == M_STATE ? 60000 : beat_ms * 20);
        pthread_mutex_lock(&mu);
        struct in i = { a.p, a.p + a.n, false };
        uint64_t t = ok ? take64(&i) : 0, yes = ok ? take64(&i) : 0, last = ok ? take64(&i) : 0;
        if (ok && !i.bad)
        {
            seen[k] = up[k] = started; // when it was asked is what the leader may count on
            if (t > term)
                step_down(t);
            else if (term == asked_term && role == CANDIDATE && kind == M_VOTE && yes)
            {
                voted_for_me[k] = true;
                int n = 0;
                for (int j = 0; j < MAX_NODES; j++)
                    n += conf[j].used && voted_for_me[j];
                if (n >= majority())
                    become_leader();
            }
            else if (term == asked_term && role == LEADER && kind != M_VOTE)
            {
                if (yes)
                {
                    match[k] = sent > match[k] ? sent : match[k];
                    next_[k] = match[k] + 1;
                    told[k] = kind == M_STATE ? sent : commit_sent;
                    count_commit();
                }
                else
                    next_[k] = last + 1 < next_[k] ? last + 1 : next_[k] > 1 ? next_[k] - 1 : 1;
                pthread_cond_broadcast(&moved);
            }
        }
        pthread_mutex_unlock(&mu);
        if (!ok || (kind == M_STATE && !yes))
            usleep((useconds_t)beat_ms * 1000);
    }
    return NULL;
}

// starts elections when the leader is silent
static void *clock_thread(void *unused)
{
    (void)unused;
    for (;;)
    {
        usleep((useconds_t)beat_ms * 200);
        pthread_mutex_lock(&mu);
        if (me >= 0 && conf[me].used && role != LEADER && now_ms() - heard > patience)
        {
            term++;
            voted = me;
            vote_save();
            role = CANDIDATE;
            leader = -1;
            memset(voted_for_me, 0, sizeof(voted_for_me));
            voted_for_me[me] = true;
            new_patience();
            if (majority() == 1)
                become_leader();
            pthread_cond_broadcast(&moved);
        }
        pthread_mutex_unlock(&mu);
    }
    return NULL;
}

// a message about elections and the log, from machine `from`; the answer in a
static void raft_message(int kind, struct in *i, struct buf *a)
{
    pthread_mutex_lock(&mu);
    uint64_t t = take64(i), yes = 0;
    int from = (int)take64(i), number = (int)take64(i);
    if (i->bad || from < 0 || from >= MAX_NODES || number < 0 || number >= MAX_NODES || (me >= 0 && number != me))
        goto out;
    if (kind == M_VOTE)
    {
        uint64_t last = take64(i), last_term = take64(i);
        if (role == LEADER ? leads_surely() : now_ms() - trust < beat_ms * 5)
            goto out; // there is a leader: one that was cut off for a while doesn't unseat it
        if (t > term)
            step_down(t);
        bool as_new = last_term > term_at(last_index()) || (last_term == term_at(last_index()) && last >= last_index());
        if (!i->bad && me >= 0 && t == term && as_new && (voted == -1 || voted == from))
        {
            voted = from;
            vote_save();
            new_patience();
            yes = 1;
        }
        goto out;
    }
    if (t < term)
        goto out;
    if (t > term || role != FOLLOWER)
        step_down(t);
    leader = from;
    new_patience();
    trust = now_ms();
    if (kind == M_STATE)
    {
        if (me < 0)
        {
            me = number;
            vote_save();
        }
        struct in peek = { i->p + 8, i->end, false };
        uint64_t index = take64(&peek), index_term = take64(&peek);
        if (!peek.bad && index > db.applied && index <= last_index() && term_at(index) == index_term)
        {
            commit = index; // it is all here; the entries behind it stay, the leader may count on them
            apply_all();
        }
        else if (!peek.bad && index > db.applied)
        {
            if (!db_load(i->p, (size_t)(i->end - i->p)))
                die("a state that can't be read"); // the old one is on the disk still
            log_cut(base_index);
            base_index = 0; // nothing of the old log is kept
            nentries = 0;
            commit = db.applied;
            base_index = db.applied;
            log_restart();
        }
        yes = 1;
        pthread_cond_broadcast(&moved);
        goto out;
    }
    uint64_t prev = take64(i), prev_term = take64(i), agreed = take64(i), n = take64(i);
    if (i->bad || me < 0 || prev > last_index() || (prev >= base_index && term_at(prev) != prev_term))
        goto out; // the leader goes back, or sends everything
    bool added = false;
    uint64_t index = prev;
    for (; n > 0; n--)
    {
        uint64_t et = take64(i), len = take64(i);
        const uint8_t *data = len <= MAX_MESSAGE ? take(i, len) : (i->bad = true, NULL);
        if (i->bad || data == NULL)
            goto out;
        index++;
        if (index <= base_index)
            continue;
        if (index <= last_index() && term_at(index) != et)
            log_cut(index - 1);
        if (index > last_index())
            log_add(et, data, (uint32_t)len, true), added = true;
    }
    if (added)
        log_sync();
    if (agreed > index)
        agreed = index;
    if (agreed > commit)
    {
        commit = agreed;
        apply_all();
    }
    yes = 1;
out:
    put64(a, term), put64(a, yes), put64(a, last_index());
    pthread_mutex_unlock(&mu);
}

// the leader: adds a change to the log and waits until it is agreed on. -EAGAIN: it isn't the leader (any more), or too many are away
static int64_t change_here(const uint8_t *p, size_t n)
{
    pthread_mutex_lock(&mu);
    if (role != LEADER)
        return pthread_mutex_unlock(&mu), -EAGAIN;
    uint64_t t = term, op;
    memcpy(&op, p + 16, 8);
    if (op == OP_MEMBER && db.applied < member_change) // one at a time, or two halves could each think they are the majority
        return pthread_mutex_unlock(&mu), -EAGAIN;
    log_add(t, p, (uint32_t)n, true);
    uint64_t index = last_index();
    if (op == OP_MEMBER)
        member_change = index;
    pthread_cond_broadcast(&moved); // the others get it while the disk works
    log_sync();
    count_commit();
    int64_t until = now_ms() + 10000, r = -EAGAIN;
    while (db.applied < index && term == t && role == LEADER && now_ms() < until)
    {
        struct timespec w;
        clock_gettime(CLOCK_REALTIME, &w);
        w.tv_sec++;
        pthread_cond_timedwait(&moved, &mu, &w);
    }
    if (db.applied >= index && (index <= base_index || term_at(index) == t))
    {
        uint32_t slot;
        memcpy(&slot, p, 4);
        r = memcmp(db.done[slot % DONE].id, p, 16) == 0 ? db.done[slot % DONE].result : 0;
    }
    pthread_mutex_unlock(&mu);
    return r;
}

// a change, from any machine: goes to the leader until somebody says how it went, and is seen here then
static int64_t change(struct buf *b)
{
    struct buf a = { 0 };
    int64_t r = -EAGAIN, until = now_ms() + 30000;
    while (r == -EAGAIN && now_ms() < until)
    {
        pthread_mutex_lock(&mu);
        int k = role == LEADER ? me : leader;
        pthread_mutex_unlock(&mu);
        if (k >= 0 && k == me)
            r = change_here(b->p, b->n);
        else if (k >= 0 && ask(k, L_CHANGE, M_CHANGE, b, &a, 15000) && a.n == 16)
        {
            struct in i = { a.p, a.p + a.n, false };
            r = (int64_t)take64(&i);
            uint64_t index = take64(&i);
            pthread_mutex_lock(&mu);
            while (r != -EAGAIN && db.applied < index && now_ms() < until)
            {
                struct timespec w;
                clock_gettime(CLOCK_REALTIME, &w);
                w.tv_sec++;
                pthread_cond_timedwait(&moved, &mu, &w);
            }
            pthread_mutex_unlock(&mu);
        }
        if (r == -EAGAIN)
            usleep((useconds_t)beat_ms * 500);
    }
    free(a.p);
    return r == -EAGAIN ? -EIO : r;
}

static struct buf new_change(enum op op)
{
    struct buf b = { 0 };
    uint8_t id[16];
    if (getentropy(id, 16) != 0)
        die("getentropy");
    put(&b, id, 16);
    put64(&b, op), put64(&b, wall_ns());
    return b;
}

static int64_t change_done(struct buf *b)
{
    int64_t r = change(b);
    free(b->p);
    return r;
}

// waits until this machine has seen every change that was finished before now. With too few machines there is nobody to ask:
// then what is known here has to do
static void fresh(void)
{
    static _Atomic int64_t last, no_use; // no_use: nobody answered, it isn't tried by every call
    static struct buf none;
    int64_t started = now_ms(), until = started + 3000;
    if (started - last < 100 || started < no_use)
        return;
    bool ok = false;
    for (;  !ok && now_ms() < until;)
    {
        pthread_mutex_lock(&mu);
        int k = role == LEADER ? me : leader;
        ok = k == me && leads_surely();
        pthread_mutex_unlock(&mu);
        struct buf a = { 0 };
        if (!ok && k >= 0 && k != me && ask(k, L_CHANGE, M_FRESH, &none, &a, 3000) && a.n == 8)
        {
            uint64_t index;
            memcpy(&index, a.p, 8);
            pthread_mutex_lock(&mu);
            while (index != 0 && db.applied < index && now_ms() < until)
            {
                struct timespec w;
                clock_gettime(CLOCK_REALTIME, &w);
                w.tv_sec++;
                pthread_cond_timedwait(&moved, &mu, &w);
            }
            ok = index != 0;
            pthread_mutex_unlock(&mu);
        }
        free(a.p);
        if (!ok)
            usleep((useconds_t)beat_ms * 300);
    }
    last = started;
    no_use = ok ? 0 : now_ms() + 5000;
}

// ---- pieces on several machines ----

static bool alive(int k)
{
    return k == me || (db.members[k].used && (role == LEADER ? now_ms() - seen[k] < beat_ms * 10 : links[k][L_PIECE].pid > 0 || now_ms() >= links[k][L_PIECE].again));
}

static bool chunk_send(int k, const uint8_t *hash, const uint8_t *p, size_t n)
{
    struct buf q = { 0 }, a = { 0 };
    put(&q, hash, 32), put(&q, p, n);
    bool ok = ask(k, L_PIECE, M_PUT, &q, &a, 30000) && a.n == 1 && a.p[0] == 1;
    free(q.p), free(a.p);
    return ok;
}

// stores a piece here and on others; who has it now, or 0 if they are too few
static uint64_t chunk_spread(hash_t hash, const uint8_t *p, size_t n)
{
    hash_of(hash, p, n);
    int err = chunk_store(hash, p, n), have = err == 0;
    uint64_t holders = err == 0 ? 1ull << me : 0;
    if (err != 0)
        fprintf(stderr, "vstore: a piece can't be written here: %s\n", strerror(-err));
    int order[MAX_NODES], all = 0;
    uint32_t score[MAX_NODES];
    pthread_mutex_lock(&mu);
    for (int k = 0; k < MAX_NODES; k++)
        if (db.members[k].used && k != me)
        {
            uint8_t mix[4];
            crypto_blake2b_ctx c; // the pieces spread evenly, and each to the same machines whoever writes it
            crypto_blake2b_init(&c, 4);
            crypto_blake2b_update(&c, hash, 32);
            crypto_blake2b_update(&c, (uint8_t *)&k, sizeof(k));
            crypto_blake2b_final(&c, mix);
            memcpy(&score[k], mix, 4);
            int at = all++;
            for (; at > 0 && score[order[at - 1]] < score[k]; at--)
                order[at] = order[at - 1];
            order[at] = k;
        }
    int want = copies < all + 1 ? copies : all + 1;
    pthread_mutex_unlock(&mu);
    for (int64_t until = now_ms() + 30000; have < want; usleep((useconds_t)beat_ms * 1000)) // the other one may be starting
    {
        for (int i = 0; i < all && have < want; i++)
            if (!(holders >> order[i] & 1) && chunk_send(order[i], hash, p, n))
                holders |= 1ull << order[i], have++;
        if (have >= want || have >= 2 || now_ms() > until)
            break;
    }
    return have >= want || have >= 2 ? holders : 0;
}

// the last pieces that were read
static struct { hash_t hash; uint8_t *data; size_t n; uint64_t used; } cache[32];
static uint64_t cache_uses;
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

// a piece from wherever it is: its length, or -EIO
static ssize_t chunk_get(const uint8_t *hash, uint8_t *out)
{
    pthread_mutex_lock(&cache_lock);
    for (int i = 0; i < 32; i++)
        if (cache[i].data != NULL && memcmp(cache[i].hash, hash, 32) == 0)
        {
            size_t n = cache[i].n;
            memcpy(out, cache[i].data, n);
            cache[i].used = ++cache_uses;
            pthread_mutex_unlock(&cache_lock);
            return (ssize_t)n;
        }
    pthread_mutex_unlock(&cache_lock);
    ssize_t n = chunk_load(hash, out);
    if (n < 0)
    {
        pthread_mutex_lock(&mu);
        struct chunk *c = chunk_of(hash, false);
        uint64_t holders = c != NULL ? c->holders : 0;
        pthread_mutex_unlock(&mu);
        struct buf q = { 0 }, a = { 0 };
        put(&q, hash, 32);
        for (int k = 0; k < MAX_NODES && n < 0; k++)
        {
            hash_t is;
            if (k == me || !(holders >> k & 1) || !ask(k, L_PIECE, M_GET, &q, &a, 15000) || a.n < 1 || a.p[0] != 1 || a.n - 1 > CHUNK)
                continue;
            hash_of(is, a.p + 1, a.n - 1);
            if (memcmp(is, hash, 32) == 0)
                memcpy(out, a.p + 1, a.n - 1), n = (ssize_t)a.n - 1;
        }
        free(q.p), free(a.p);
    }
    if (n < 0)
        return -EIO;
    pthread_mutex_lock(&cache_lock);
    int old = 0;
    for (int i = 1; i < 32; i++)
        if (cache[i].used < cache[old].used)
            old = i;
    if (cache[old].data == NULL)
        cache[old].data = malloc(CHUNK);
    memcpy(cache[old].hash, hash, 32);
    memcpy(cache[old].data, out, (size_t)n);
    cache[old].n = (size_t)n;
    cache[old].used = ++cache_uses;
    pthread_mutex_unlock(&cache_lock);
    return n;
}

// The leader looks for pieces with too few copies (a machine is gone for longer than `grace`) and too many (it came back), and
// every machine for ones that nobody needs, or that it should have and doesn't.
static uint64_t lacking; // for `status`

static void repair(void)
{
    struct { hash_t hash; int from, to; uint64_t fewer; } *todo = malloc(256 * sizeof(*todo));
    int n = 0;
    uint64_t few = 0, gone = 0;
    pthread_mutex_lock(&mu);
    bool lead = leads_surely();
    int all = 0;
    for (int k = 0; k < MAX_NODES; k++)
        if (db.members[k].used)
        {
            if (k != me && now_ms() - up[k] > (int64_t)grace * 1000)
                gone |= 1ull << k;
            else
                all++;
        }
    int want = copies < all ? copies : all;
    static uint32_t turn;
    for (uint32_t b = 0; b < BUCKETS && lead; b++)
        for (struct chunk *c = db.chunks[(b + turn) % BUCKETS]; c != NULL; c = c->next)
        {
            uint64_t there = c->holders & ~gone;
            int have = __builtin_popcountll(there);
            few += have < copies;
            if (n == 256 || have == want || there == 0)
                continue;
            memcpy(todo[n].hash, c->hash, 32);
            todo[n].to = -1;
            todo[n].fewer = 0;
            if (have > want) // the fullest would be better: shortcut, the last of them
                todo[n].fewer = 1ull << (63 - __builtin_clzll(there));
            else
            {
                todo[n].from = there >> me & 1 ? me : __builtin_ctzll(there);
                for (int k = 0, at = (int)(c->hash[1] % MAX_NODES); k < MAX_NODES; k++, at = (at + 1) % MAX_NODES)
                    if (db.members[at].used && !(there >> at & 1) && !(gone >> at & 1) && alive(at))
                        todo[n].to = at;
                if (todo[n].to < 0)
                    continue;
            }
            n++;
        }
    lacking = few;
    turn += 4099;
    pthread_mutex_unlock(&mu);
    struct buf b = new_change(OP_HOLD);
    size_t at = b.n;
    uint64_t count = 0;
    put64(&b, 0);
    uint8_t *data = malloc(CHUNK);
    for (int i = 0; i < n; i++)
    {
        uint64_t more = 0, fewer = todo[i].fewer;
        if (todo[i].to >= 0)
        {
            bool ok, missing = false;
            ssize_t len = todo[i].from == me ? chunk_load(todo[i].hash, data) : -1;
            if (todo[i].from == me)
                ok = len >= 0 && (todo[i].to == me || chunk_send(todo[i].to, todo[i].hash, data, (size_t)len)), missing = len < 0;
            else // its holder sends it
            {
                struct buf q = { 0 }, a = { 0 };
                put(&q, todo[i].hash, 32), put64(&q, (uint64_t)todo[i].to);
                ok = ask(todo[i].from, L_PIECE, M_COPY, &q, &a, 60000) && a.n == 1 && a.p[0] == 1;
                missing = a.n == 1 && a.p[0] == 2;
                free(q.p), free(a.p);
            }
            if (ok)
                more = 1ull << todo[i].to;
            if (missing) // it was wrong about having it
                fewer = 1ull << todo[i].from;
        }
        if (more != 0 || fewer != 0)
            put(&b, todo[i].hash, 32), put64(&b, more), put64(&b, fewer), count++;
    }
    free(data);
    free(todo);
    memcpy(b.p + at, &count, 8);
    if (count > 0)
        change(&b);
    free(b.p);
}

static void sweep(void)
{
    struct buf b = new_change(OP_HOLD);
    size_t at = b.n;
    uint64_t count = 0;
    put64(&b, 0);
    fresh();
    for (int top = 0; top < 256; top++)
    {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/chunks/%02x", base, top);
        DIR *d = opendir(path);
        for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
        {
            hash_t hash = { (uint8_t)top };
            struct stat st;
            char file[PATH_MAX + 300];
            unsigned v;
            bool named = strlen(e->d_name) == 62;
            for (int i = 1; named && i < 32; i++)
                named = sscanf(e->d_name + i * 2 - 2, "%2x", &v) == 1, hash[i] = (uint8_t)v;
            snprintf(file, sizeof(file), "%s/%s", path, e->d_name);
            if (e->d_name[0] == '.')
                continue;
            pthread_mutex_lock(&sweeping);
            pthread_mutex_lock(&mu);
            struct chunk *c = named ? chunk_of(hash, false) : NULL;
            bool needed = c != NULL && (c->holders >> me & 1);
            // a new one's file isn't closed yet, perhaps
            if (!needed && stat(file, &st) == 0 && time(NULL) - st.st_mtime >= (grace > 600 ? grace : 2 * grace))
                unlink(file);
            pthread_mutex_unlock(&mu);
            pthread_mutex_unlock(&sweeping);
        }
        if (d != NULL)
            closedir(d);
    }
    pthread_mutex_lock(&mu);
    for (int k = 0; k < BUCKETS; k++)
        for (struct chunk *c = db.chunks[k]; c != NULL; c = c->next)
            if ((c->holders >> me & 1) && !chunk_here(c->hash) && count < 4096) // a new disk, or a damaged piece
                put(&b, c->hash, 32), put64(&b, 0), put64(&b, 1ull << me), count++;
    pthread_mutex_unlock(&mu);
    memcpy(b.p + at, &count, 8);
    if (count > 0)
        change(&b);
    free(b.p);
}

static void *repair_thread(void *unused)
{
    (void)unused;
    for (int64_t swept = 0;;)
    {
        usleep((useconds_t)(grace < 50 ? grace * 100 : 5000) * 1000);
        pthread_mutex_lock(&mu);
        bool in = me >= 0 && db.members[me].used && (role == LEADER || leader >= 0);
        pthread_mutex_unlock(&mu);
        if (!in)
            continue;
        repair();
        if (swept == 0 || now_ms() - swept > (int64_t)grace * 4000)
            sweep(), swept = now_ms();
    }
    return NULL;
}

// ---- the filesystem ----

// A file that is open here. What was written stays here, a piece at a time, until it is full of them, closed or synced.
#define MAX_DIRTY 8
struct ofile { uint64_t ino, size; int users; bool changed; int error; hash_t *chunks; uint64_t n; pthread_mutex_t lock;
               struct { uint64_t at; uint8_t *data; } dirty[MAX_DIRTY]; int ndirty; struct ofile *next; };
static struct ofile *ofiles;
static pthread_mutex_t ofiles_lock = PTHREAD_MUTEX_INITIALIZER;

// under mu
static struct node *walk(const char *path, const char **last)
{
    struct node *n = node_of(1);
    char part[256];
    for (const char *p = path; n != NULL;)
    {
        p += strspn(p, "/");
        size_t len = strcspn(p, "/");
        if (len == 0)
            return n;
        if (last != NULL && p[len] == '\0')
            return *last = p, S_ISDIR(n->mode) ? n : NULL;
        if (len > 255 || !S_ISDIR(n->mode))
            return NULL;
        memcpy(part, p, len);
        part[len] = '\0';
        bool there;
        uint32_t at = name_at(n, part, &there);
        n = there ? node_of(n->dir.names[at].ino) : NULL;
        p += len;
    }
    return NULL;
}

static struct ofile *ofile_of(uint64_t ino) // one more user, or NULL
{
    pthread_mutex_lock(&ofiles_lock);
    struct ofile *f = ofiles;
    while (f != NULL && f->ino != ino)
        f = f->next;
    if (f != NULL)
        f->users++;
    pthread_mutex_unlock(&ofiles_lock);
    return f;
}

// under f->lock: what the database says, unless something is written here
static void ofile_refresh(struct ofile *f)
{
    if (f->changed)
        return;
    pthread_mutex_lock(&mu);
    struct node *n = node_of(f->ino); // deleted: what was known last is still readable
    if (n != NULL && S_ISREG(n->mode))
    {
        f->size = n->size;
        f->n = n->file.n;
        f->chunks = realloc(f->chunks, (f->n != 0 ? f->n : 1) * 32);
        if (f->n != 0)
            memcpy(f->chunks, n->file.chunks, f->n * 32);
    }
    pthread_mutex_unlock(&mu);
}

// under f->lock: everything written goes to the machines, then into the database
static int ofile_sync(struct ofile *f)
{
    if (!f->changed)
        return 0;
    struct buf b = new_change(OP_WRITE);
    put64(&b, f->ino), put64(&b, f->size), put64(&b, (uint64_t)f->ndirty);
    int err = 0;
    for (int i = 0; i < f->ndirty && err == 0; i++)
    {
        uint64_t start = f->dirty[i].at * CHUNK;
        size_t len = start >= f->size ? 0 : f->size - start < CHUNK ? (size_t)(f->size - start) : CHUNK;
        hash_t hash = { 0 };
        uint64_t holders = 0;
        if (len != 0 && (holders = chunk_spread(hash, f->dirty[i].data, len)) == 0)
            err = -EIO;
        put64(&b, f->dirty[i].at), put(&b, hash, 32), put64(&b, holders);
        if (f->dirty[i].at < f->n)
            memcpy(f->chunks[f->dirty[i].at], hash, 32);
    }
    int64_t r = err != 0 ? err : change(&b);
    free(b.p);
    if (r == -ENOENT)
        r = 0; // deleted meanwhile
    if (r < 0)
        return (int)r; // it stays here, for the next try
    for (int i = 0; i < f->ndirty; i++)
        free(f->dirty[i].data);
    f->ndirty = 0;
    f->changed = false;
    return 0;
}

static void ofile_put(struct ofile *f)
{
    pthread_mutex_lock(&ofiles_lock);
    bool last = --f->users == 0;
    if (last)
        for (struct ofile **at = &ofiles; *at != NULL; at = &(*at)->next)
            if (*at == f)
            {
                *at = f->next;
                break;
            }
    pthread_mutex_unlock(&ofiles_lock);
    if (!last)
        return;
    for (int i = 0; i < f->ndirty; i++)
        free(f->dirty[i].data);
    free(f->chunks);
    pthread_mutex_destroy(&f->lock);
    free(f);
}

static struct ofile *ofile_open(uint64_t ino)
{
    struct ofile *f = ofile_of(ino);
    if (f == NULL)
    {
        struct ofile *new = calloc(1, sizeof(*new));
        *new = (struct ofile){ .ino = ino, .users = 1 };
        pthread_mutex_init(&new->lock, NULL);
        pthread_mutex_lock(&ofiles_lock);
        for (f = ofiles; f != NULL && f->ino != ino; f = f->next)
            ;
        if (f != NULL)
            f->users++, free(new);
        else
            new->next = ofiles, ofiles = f = new;
        pthread_mutex_unlock(&ofiles_lock);
    }
    pthread_mutex_lock(&f->lock);
    ofile_refresh(f);
    pthread_mutex_unlock(&f->lock);
    return f;
}

// under f->lock: piece `at` as it is now, all CHUNK bytes of it; a hole and what is behind the end are zeros
static int ofile_piece(struct ofile *f, uint64_t at, uint8_t *out)
{
    for (int i = 0; i < f->ndirty; i++)
        if (f->dirty[i].at == at)
            return memcpy(out, f->dirty[i].data, CHUNK), 0;
    ssize_t n = 0;
    if (at < f->n && !is_hole(f->chunks[at]) && (n = chunk_get(f->chunks[at], out)) < 0)
        return (int)n;
    memset(out + n, 0, CHUNK - (size_t)n);
    return 0;
}

// under f->lock: the piece to write into
static uint8_t *ofile_dirty(struct ofile *f, uint64_t at, bool whole, int *err)
{
    for (int i = 0; i < f->ndirty; i++)
        if (f->dirty[i].at == at)
            return f->dirty[i].data;
    if (f->ndirty == MAX_DIRTY && (*err = ofile_sync(f)) < 0)
        return NULL;
    uint8_t *p = malloc(CHUNK);
    if (p == NULL || (!whole && (*err = ofile_piece(f, at, p)) < 0))
        return free(p), *err = p == NULL ? -ENOMEM : *err, NULL;
    f->dirty[f->ndirty].at = at;
    f->dirty[f->ndirty++].data = p;
    f->changed = true;
    return p;
}

static void ofile_size(struct ofile *f, uint64_t size)
{
    uint64_t n = chunks_in(size);
    if (n > f->n)
    {
        f->chunks = realloc(f->chunks, n * 32);
        memset(f->chunks + f->n, 0, (n - f->n) * 32);
    }
    f->n = n;
    f->size = size;
    f->changed = true;
}

static struct ofile *handle_of(uint64_t fh) { return (struct ofile *)(uintptr_t)fh; }

static int s_stat(const char *path, struct stat *st)
{
    fresh();
    pthread_mutex_lock(&mu);
    struct node *n = walk(path, NULL);
    if (n != NULL)
    {
        *st = (struct stat){ .st_ino = n->ino, .st_size = (off_t)n->size, .st_mode = n->mode, .st_nlink = S_ISDIR(n->mode) ? 2 : n->nlink, .st_uid = n->uid, .st_gid = n->gid };
        st->st_mtime = (time_t)(n->mtime / 1000000000), st->st_ctime = (time_t)(n->ctime / 1000000000), st->st_atime = (time_t)(n->atime / 1000000000);
    }
    pthread_mutex_unlock(&mu);
    if (n == NULL)
        return -ENOENT;
    struct ofile *f = S_ISREG(st->st_mode) ? ofile_of(st->st_ino) : NULL;
    if (f != NULL) // this machine's programs see what isn't closed yet, too
    {
        pthread_mutex_lock(&f->lock);
        if (f->changed)
            st->st_size = (off_t)f->size;
        pthread_mutex_unlock(&f->lock);
        ofile_put(f);
    }
    return 0;
}

static int s_list(const char *path, fs_add *add, void *ctx)
{
    fresh();
    pthread_mutex_lock(&mu);
    struct node *n = walk(path, NULL);
    int err = n == NULL ? -ENOENT : !S_ISDIR(n->mode) ? -ENOTDIR : 0;
    if (err == 0)
    {
        add(ctx, ".", S_IFDIR);
        add(ctx, "..", S_IFDIR);
        for (uint32_t i = 0; i < n->dir.n; i++)
        {
            struct node *c = node_of(n->dir.names[i].ino);
            add(ctx, n->dir.names[i].name, c != NULL ? c->mode & S_IFMT : S_IFREG);
        }
    }
    pthread_mutex_unlock(&mu);
    return err;
}

static int make(const char *path, uint32_t mode, const char *target, uint64_t *ino)
{
    const char *name = NULL;
    pthread_mutex_lock(&mu);
    struct node *dir = walk(path, &name);
    uint64_t parent = dir != NULL ? dir->ino : 0;
    pthread_mutex_unlock(&mu);
    if (parent == 0 || name == NULL)
        return -ENOENT;
    struct buf b = new_change(OP_MAKE);
    put64(&b, parent), put_str(&b, name), put64(&b, mode), put64(&b, fs_uid), put64(&b, fs_gid), put_str(&b, target);
    int64_t r = change_done(&b);
    if (r > 0 && ino != NULL)
        *ino = (uint64_t)r;
    return r < 0 ? (int)r : 0;
}

static int s_open(const char *path, int flags, mode_t mode, uint64_t *fh)
{
    uint64_t ino = 0;
    if (flags & O_CREAT)
    {
        int err = make(path, S_IFREG | (mode & 07777), "", &ino);
        if (err < 0)
            return err;
    }
    else
    {
        fresh();
        pthread_mutex_lock(&mu);
        struct node *n = walk(path, NULL);
        ino = n != NULL && S_ISREG(n->mode) ? n->ino : 0;
        pthread_mutex_unlock(&mu);
        if (ino == 0)
            return -ENOENT;
    }
    *fh = (uintptr_t)ofile_open(ino);
    return 0;
}

static ssize_t s_read(const char *path, uint64_t fh, void *buf, size_t len, off_t at)
{
    (void)path;
    struct ofile *f = handle_of(fh);
    uint8_t *piece = malloc(CHUNK);
    size_t done = 0;
    int err = piece == NULL ? -ENOMEM : 0;
    pthread_mutex_lock(&f->lock);
    while (err == 0 && done < len && (uint64_t)at + done < f->size)
    {
        uint64_t pos = (uint64_t)at + done, from = pos % CHUNK, n = CHUNK - from;
        n = n < len - done ? n : len - done;
        n = n < f->size - pos ? n : f->size - pos;
        if ((err = ofile_piece(f, pos / CHUNK, piece)) == 0)
            memcpy((char *)buf + done, piece + from, n), done += n;
    }
    pthread_mutex_unlock(&f->lock);
    free(piece);
    return done > 0 ? (ssize_t)done : err;
}

static ssize_t s_write(const char *path, uint64_t fh, const void *buf, size_t len, off_t at)
{
    (void)path;
    struct ofile *f = handle_of(fh);
    size_t done = 0;
    int err = 0;
    pthread_mutex_lock(&f->lock);
    while (err == 0 && done < len)
    {
        uint64_t pos = (uint64_t)at + done, from = pos % CHUNK, n = CHUNK - from;
        n = n < len - done ? n : len - done;
        uint8_t *p = ofile_dirty(f, pos / CHUNK, n == CHUNK || pos - from >= f->size, &err);
        if (p == NULL)
            break;
        if (pos - from >= f->size && n != CHUNK) // new: nothing was read into it
            memset(p, 0, CHUNK);
        memcpy(p + from, (const char *)buf + done, n);
        done += n;
        if (pos + n > f->size)
            ofile_size(f, pos + n);
    }
    pthread_mutex_unlock(&f->lock);
    return done > 0 ? (ssize_t)done : err;
}

static int s_flush(const char *path, uint64_t fh)
{
    (void)path;
    struct ofile *f = handle_of(fh);
    pthread_mutex_lock(&f->lock);
    int err = ofile_sync(f);
    pthread_mutex_unlock(&f->lock);
    return err;
}

static void s_close(const char *path, uint64_t fh)
{
    s_flush(path, fh);
    ofile_put(handle_of(fh));
}

static int s_truncate(const char *path, off_t size)
{
    uint64_t fh;
    int err = s_open(path, O_RDWR, 0, &fh);
    if (err < 0)
        return err;
    struct ofile *f = handle_of(fh);
    pthread_mutex_lock(&f->lock);
    if ((uint64_t)size < f->size && size % CHUNK != 0) // what is cut off must not come back when it grows again
    {
        uint8_t *p = ofile_dirty(f, (uint64_t)size / CHUNK, false, &err);
        if (p != NULL)
            memset(p + size % CHUNK, 0, CHUNK - (size_t)(size % CHUNK));
    }
    for (int i = 0; i < f->ndirty && err == 0;)
        if (f->dirty[i].at >= chunks_in((uint64_t)size))
            free(f->dirty[i].data), f->dirty[i] = f->dirty[--f->ndirty];
        else
            i++;
    if (err == 0)
    {
        if (chunks_in((uint64_t)size) == 0)
            f->n = 0;
        ofile_size(f, (uint64_t)size);
        err = ofile_sync(f);
    }
    pthread_mutex_unlock(&f->lock);
    ofile_put(f);
    return err;
}

static int by_name(enum op op, const char *path)
{
    const char *name = NULL;
    pthread_mutex_lock(&mu);
    struct node *dir = walk(path, &name);
    uint64_t parent = dir != NULL ? dir->ino : 0;
    pthread_mutex_unlock(&mu);
    if (parent == 0 || name == NULL)
        return parent == 0 ? -ENOENT : -EBUSY;
    struct buf b = new_change(op);
    put64(&b, parent), put_str(&b, name);
    return (int)change_done(&b);
}

static int s_unlink(const char *path) { return by_name(OP_UNLINK, path); }
static int s_rmdir(const char *path) { return by_name(OP_RMDIR, path); }
static int s_mkdir(const char *path, mode_t mode) { return make(path, S_IFDIR | (mode & 07777), "", NULL); }
static int s_symlink(const char *target, const char *path) { return make(path, S_IFLNK | 0777, target, NULL); }

static int s_two(enum op op, const char *from, const char *to)
{
    const char *a = NULL, *b_ = NULL;
    fresh();
    pthread_mutex_lock(&mu);
    struct node *x = op == OP_LINK ? walk(from, NULL) : walk(from, &a), *y = walk(to, &b_);
    uint64_t p = x != NULL ? x->ino : 0, q = y != NULL ? y->ino : 0;
    pthread_mutex_unlock(&mu);
    if (p == 0 || q == 0 || b_ == NULL || (op == OP_RENAME && a == NULL))
        return -ENOENT;
    struct buf b = new_change(op);
    put64(&b, p);
    if (op == OP_RENAME)
        put_str(&b, a);
    put64(&b, q), put_str(&b, b_);
    return (int)change_done(&b);
}

static int s_rename(const char *from, const char *to) { return s_two(OP_RENAME, from, to); }
static int s_link(const char *from, const char *to) { return s_two(OP_LINK, from, to); }

static int s_readlink(const char *path, char *buf, size_t size)
{
    pthread_mutex_lock(&mu);
    struct node *n = walk(path, NULL);
    int r = n == NULL ? -ENOENT : !S_ISLNK(n->mode) ? -EINVAL : (int)strlen(n->target) >= (int)size ? -ENAMETOOLONG : (int)strlen(n->target);
    if (r >= 0)
        memcpy(buf, n->target, (size_t)r);
    pthread_mutex_unlock(&mu);
    return r;
}

static int attr(const char *path, uint64_t which, uint64_t mode, uint64_t uid, uint64_t gid, uint64_t atime, uint64_t mtime)
{
    pthread_mutex_lock(&mu);
    struct node *n = walk(path, NULL);
    uint64_t ino = n != NULL ? n->ino : 0;
    pthread_mutex_unlock(&mu);
    if (ino == 0)
        return -ENOENT;
    struct ofile *f = which & 16 ? ofile_of(ino) : NULL;
    if (f != NULL) // else closing it would set the time once more
    {
        pthread_mutex_lock(&f->lock);
        ofile_sync(f);
        pthread_mutex_unlock(&f->lock);
        ofile_put(f);
    }
    struct buf b = new_change(OP_ATTR);
    put64(&b, ino), put64(&b, which), put64(&b, mode), put64(&b, uid), put64(&b, gid), put64(&b, atime), put64(&b, mtime);
    return (int)change_done(&b);
}

static int s_chmod(const char *path, mode_t mode) { return attr(path, 1, mode, 0, 0, 0, 0); }
static int s_chown(const char *path, uid_t uid, gid_t gid) { return attr(path, (uid != (uid_t)-1 ? 2 : 0) | (gid != (gid_t)-1 ? 4 : 0), 0, uid, gid, 0, 0); }
static int s_utimes(const char *path, time_t atime, time_t mtime) { return attr(path, 24, 0, 0, 0, (uint64_t)atime * 1000000000, (uint64_t)mtime * 1000000000); }

static int s_space(struct fs_space *out) // shortcut: this machine's disk, as if all were like it
{
    struct statvfs v;
    if (statvfs(base, &v) < 0)
        return -errno;
    pthread_mutex_lock(&mu);
    uint64_t n = 0;
    for (int k = 0; k < MAX_NODES; k++)
        n += db.members[k].used;
    uint64_t by = (uint64_t)copies < n ? (uint64_t)copies : n;
    *out = (struct fs_space){ v.f_frsize, v.f_blocks * n / by, v.f_bavail * n / by, 1 << 30, (1 << 30) - db.files };
    pthread_mutex_unlock(&mu);
    return 0;
}

static const struct fs filesystem = { .stat = s_stat, .list = s_list, .open = s_open, .read = s_read, .write = s_write, .flush = s_flush, .close = s_close,
    .unlink = s_unlink, .mkdir = s_mkdir, .rmdir = s_rmdir, .rename = s_rename, .link = s_link, .symlink = s_symlink, .readlink = s_readlink,
    .truncate = s_truncate, .chmod = s_chmod, .chown = s_chown, .utimes = s_utimes, .space = s_space };

// ---- what others ask this machine ----

static void status_text(struct buf *a)
{
    char line[256];
    pthread_mutex_lock(&mu);
    int n = snprintf(line, sizeof(line), me < 0 ? "this machine is in no store yet\n" : "%lu files, %lu pieces, %s\n", db.files > 0 ? db.files - 1 : 0, db.pieces,
                     role == LEADER ? leads_surely() ? "leader" : "leader, but too few machines answer" : leader >= 0 ? "follower" : "no leader: files can only be read");
    put(a, line, (size_t)n);
    for (int k = 0; k < MAX_NODES; k++)
        if (db.members[k].used)
        {
            uint64_t pieces = 0;
            for (int b = 0; b < BUCKETS; b++)
                for (struct chunk *c = db.chunks[b]; c != NULL; c = c->next)
                    pieces += c->holders >> k & 1;
            n = snprintf(line, sizeof(line), "%-20s %8lu pieces  %s\n", db.members[k].name, pieces,
                         k == me ? "this one" : role != LEADER ? k == leader ? "leader" : "" : now_ms() - seen[k] < beat_ms * 10 ? "up" : "DOWN");
            put(a, line, (size_t)n);
        }
    if (role == LEADER)
        n = snprintf(line, sizeof(line), "%lu pieces have fewer copies than %d\n", lacking, copies), put(a, line, (size_t)n);
    pthread_mutex_unlock(&mu);
}

static void *serve_thread(void *arg)
{
    int s = (int)(intptr_t)arg, kind;
    struct buf q = { 0 }, a = { 0 };
    uint8_t *data = malloc(CHUNK);
    while ((kind = get_msg(s, &q, MAX_STATE, -1)) != 0)
    {
        struct in i = { q.p, q.p + q.n, false };
        a.n = 0;
        if (kind == M_VOTE || kind == M_APPEND || kind == M_STATE)
            raft_message(kind, &i, &a);
        else if (kind == M_CHANGE && q.n >= 32)
        {
            int64_t r = change_here(q.p, q.n);
            pthread_mutex_lock(&mu);
            put64(&a, (uint64_t)r), put64(&a, db.applied);
            pthread_mutex_unlock(&mu);
        }
        else if (kind == M_FRESH)
        {
            pthread_mutex_lock(&mu);
            put64(&a, leads_surely() ? commit : 0);
            pthread_mutex_unlock(&mu);
        }
        else if (kind == M_PUT && q.n >= 32 && q.n - 32 <= CHUNK)
        {
            hash_t is;
            hash_of(is, q.p + 32, q.n - 32);
            uint8_t ok = memcmp(is, q.p, 32) == 0 && chunk_store(is, q.p + 32, q.n - 32) == 0;
            put(&a, &ok, 1);
        }
        else if (kind == M_GET && q.n == 32)
        {
            ssize_t n = chunk_load(q.p, data);
            uint8_t ok = n >= 0;
            put(&a, &ok, 1);
            if (ok)
                put(&a, data, (size_t)n);
        }
        else if (kind == M_COPY && q.n == 40)
        {
            const uint8_t *hash = take(&i, 32);
            uint64_t to = take64(&i);
            ssize_t n = chunk_load(hash, data);
            uint8_t ok = n < 0 ? 2 : to < MAX_NODES && (int)to != me && chunk_send((int)to, hash, data, (size_t)n);
            put(&a, &ok, 1);
        }
        else if (kind == M_STATUS)
            status_text(&a);
        else if (kind == M_HELLO) // whether it could be let in
        {
            uint8_t ok = me < 0;
            put(&a, &ok, 1);
        }
        else
            break;
        if (!send_msg(s, kind, &a, 60000))
            break;
        if (q.room > MAX_MESSAGE)
            free(q.p), q = (struct buf){ 0 };
    }
    free(q.p), free(a.p), free(data);
    close(s);
    return NULL;
}

static void *listen_thread(void *arg)
{
    int l = (int)(intptr_t)arg;
    for (;;)
    {
        int s = accept4(l, NULL, NULL, SOCK_CLOEXEC);
        pthread_t t;
        if (s < 0)
            usleep(100000);
        else if (pthread_create(&t, NULL, serve_thread, (void *)(intptr_t)s) != 0)
            close(s);
        else
            pthread_detach(t);
    }
    return NULL;
}

static int connect_sock(void)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    strcpy(a.sun_path, sock_path);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) < 0)
        return close(s), -1;
    return s;
}

// ---- the program ----

static int daemon_(void)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    pthread_t t;
    signal(SIGPIPE, SIG_IGN);
    umask(0);
    log_open();
    apply_all();
    new_patience();
    trust = now_ms();
    char *slash = strrchr(strcpy(a.sun_path, sock_path), '/');
    *slash = '\0';
    mkdir(a.sun_path, 0750);
    struct group *g = getgrnam("cluster"); // the other machines come in as this user (vcluster serve)
    gid_t gid = g != NULL ? g->gr_gid : getgid();
    if (chown(a.sun_path, (uid_t)-1, gid) < 0)
        die(a.sun_path);
    *slash = '/';
    unlink(sock_path);
    int l = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    umask(0117);
    if (bind(l, (struct sockaddr *)&a, sizeof(a)) < 0 || chown(sock_path, (uid_t)-1, gid) < 0 || listen(l, 64) < 0)
        die(sock_path);
    umask(0);
    for (int k = 0; k < MAX_NODES; k++)
        for (int i = 0; i < LINKS; i++)
            pthread_mutex_init(&links[k][i].lock, NULL);
    pthread_create(&t, NULL, listen_thread, (void *)(intptr_t)l);
    pthread_create(&t, NULL, clock_thread, NULL);
    pthread_create(&t, NULL, repair_thread, NULL);
    for (int k = 0; k < MAX_NODES; k++)
        pthread_create(&t, NULL, peer_thread, (void *)(intptr_t)k);
    pthread_mutex_lock(&mu);
    while (node_of(1) == NULL) // until it is let in
        pthread_cond_wait(&moved, &mu);
    pthread_mutex_unlock(&mu);
    mkdir(mountpoint_, 0755);
    int err = fs_serve(&filesystem, mountpoint_, "fuse.vstore", SYS_FUSE_OTHERS | SYS_FUSE_MODES, 8, -1);
    if (err < 0)
        errno = -err, die(mountpoint_);
    return 0;
}

static int init(void)
{
    char self[64] = "";
    FILE *f = fopen("/var/lib/vcluster/self", "r"); // the name the others know it by
    if (f != NULL && fscanf(f, "%63s", self) != 1)
        self[0] = '\0';
    if (f != NULL)
        fclose(f);
    const char *name = getenv("VSTORE_NAME") != NULL ? getenv("VSTORE_NAME") : self;
    log_open();
    if (me >= 0 || db.applied != 0)
        return fprintf(stderr, "vstore: this machine is in a store already (%s)\n", base), 1;
    if (name[0] == '\0' || strlen(name) > 63)
        return fprintf(stderr, "vstore: this machine is in no cluster yet: vcluster init (as root)\n"), 1;
    struct node *root = node_new(1, S_IFDIR | 0755);
    root->nlink = 1, root->parent = 1, root->mtime = root->ctime = root->atime = wall_ns();
    db.members[0].used = true;
    strcpy(db.members[0].name, name);
    db.applied = 1; // like a change that everybody has
    db.applied_term = 1;
    base_index = db.applied;
    log_restart();
    me = 0;
    term = 1;
    vote_save();
    printf("vstore: a new store, with %s in it. Start the service: sudo vsvc start vstore\n", name);
    return 0;
}

static int member(const char *name, bool there)
{
    struct buf b = { 0 }, a = { 0 };
    if (there) // it must be reachable, and new: a machine with files of another store would lose them
    {
        struct link l = { .pid = 0 };
        if (!link_up(&l, name) || !send_msg(l.out, M_HELLO, NULL, 20000) || get_msg(l.in, &a, 64, 20000) != M_HELLO || a.n != 1)
            return fprintf(stderr, "vstore: %s doesn't answer. Is it in the cluster, and does its service \"vstore\" run?\n", name), 1;
        link_drop(&l);
        if (a.p[0] != 1)
            return fprintf(stderr, "vstore: %s is in a store already\n", name), 1;
    }
    b = new_change(OP_MEMBER);
    put_str(&b, name), put64(&b, there);
    int64_t until = now_ms() + 20000, r = -EAGAIN;
    while (r == -EAGAIN && now_ms() < until)
    {
        int s = connect_sock();
        if (s < 0)
            return fprintf(stderr, "vstore: the service \"vstore\" doesn't run here, or you may not ask it (%s)\n", strerror(errno)), 1;
        if (send_msg(s, M_CHANGE, &b, 20000) && get_msg(s, &a, 64, 20000) == M_CHANGE && a.n == 16)
            memcpy(&r, a.p, 8);
        close(s);
        if (r == -EAGAIN)
            usleep(300000);
    }
    if (r == -EAGAIN)
        return fprintf(stderr, "vstore: do this on the leader (vstore status)\n"), 1;
    if (r < 0)
        return fprintf(stderr, "vstore: %s: %s\n", name, r == -ENOSPC ? "there are 16 already" : "is not in the store"), 1;
    return 0;
}

int main(int argc, char **argv)
{
    char line[512];
    FILE *f = fopen(getenv("VSTORE_CONFIG") != NULL ? getenv("VSTORE_CONFIG") : "/etc/vstore", "r");
    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
    {
        line[strcspn(line, "\n")] = '\0';
        if (strncmp(line, "mount=/", 7) == 0)
            mountpoint_ = strdup(line + 6);
        else if (strncmp(line, "data=/", 6) == 0)
            base = strdup(line + 5);
        else if (strncmp(line, "socket=/", 8) == 0 && strlen(line + 7) < sizeof(sock_path))
            strcpy(sock_path, line + 7);
        else
            sscanf(line, "copies=%d", &copies), sscanf(line, "grace=%d", &grace), sscanf(line, "beat=%d", &beat_ms);
    }
    if (f != NULL)
        fclose(f);
    link_command = getenv("VSTORE_LINK");
    if (copies < 1 || copies > MAX_NODES || grace < 1 || beat_ms < 10 || beat_ms > 5000)
        return fprintf(stderr, "vstore: /etc/vstore: copies from 1 to %d, grace from 1 (seconds)\n", MAX_NODES), 1;
    const char *what = argc > 1 ? argv[1] : "";
    if (strcmp(what, "daemon") == 0 && argc == 2)
        return daemon_();
    if (strcmp(what, "init") == 0 && argc == 2)
        return init();
    if ((strcmp(what, "add") == 0 || strcmp(what, "remove") == 0) && argc == 3)
        return member(argv[2], what[0] == 'a');
    if (strcmp(what, "status") == 0 && argc == 2)
    {
        struct buf a = { 0 };
        int s = connect_sock();
        if (s < 0 || !send_msg(s, M_STATUS, NULL, 5000) || get_msg(s, &a, 65536, 5000) != M_STATUS)
            return fprintf(stderr, "vstore: the service \"vstore\" doesn't run here, or you may not ask it (%s)\n", strerror(errno)), 1;
        fwrite(a.p, 1, a.n, stdout);
        return 0;
    }
    if (strcmp(what, "relay") == 0 && argc == 2) // what `vcluster serve` runs: this machine's service at the other end of SSH
    {
        int s = connect_sock();
        static uint8_t buf[65536];
        struct pollfd p[] = { { 0, POLLIN, 0 }, { s, POLLIN, 0 } };
        for (ssize_t n; s >= 0 && poll(p, 2, -1) > 0;)
            for (int i = 0; i < 2; i++)
                if (p[i].revents != 0 && ((n = read(p[i].fd, buf, sizeof(buf))) <= 0 || !io_all(i == 0 ? s : 1, buf, (size_t)n, true, -1)))
                    return 0;
        return 1;
    }
    fprintf(stderr, "usage: vstore init | add NAME | remove NAME | status | daemon\n");
    return 2;
}
