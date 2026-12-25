#include "fs/fuse.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/syscall.h"
#include "drivers/timer.h"
#include "fs/pcache.h"
#include "lib/string.h"
#include "mm/heap.h"

// A request goes into the connection's queue, the program behind /dev/fuse reads it, and its answer wakes who asked. A file
// is opened there when it is first read or written, and closed when its last reference goes: the vfs has no open and close.
// shortcut: so an error of the last flush is lost, and one of open comes from the first read or write
#define BUCKETS   256
#define MAX_DATA  (128 * 1024) // of one READ or WRITE
#define MIN_READ  8192         // a program must offer this much room, as on Linux
#define DIR_BYTES 8192
#define ROOT_ID   1

enum { LOOKUP = 1, FORGET, GETATTR, SETATTR, READLINK, SYMLINK, MKNOD = 8, MKDIR, UNLINK, RMDIR, RENAME, LINK, OPEN, READ, WRITE,
       STATFS, RELEASE, SETXATTR = 21, GETXATTR, LISTXATTR, REMOVEXATTR, FLUSH, INIT, OPENDIR, READDIR, RELEASEDIR, CREATE = 35 };

struct head { uint32_t len, op; uint64_t unique, node; uint32_t uid, gid, pid, pad; };
struct answer { uint32_t len; int32_t error; uint64_t unique; };
struct attr { uint64_t ino, size, blocks, atime, mtime, ctime; uint32_t atimensec, mtimensec, ctimensec, mode, nlink, uid, gid, rdev, blksize, flags; };
struct entry_out { uint64_t node, generation, entry_valid, attr_valid; uint32_t entry_nsec, attr_nsec; struct attr attr; };
struct attr_out { uint64_t valid; uint32_t nsec, pad; struct attr attr; };
struct setattr_in { uint32_t valid, pad; uint64_t fh, size, lock_owner, atime, mtime, ctime; uint32_t atimensec, mtimensec, ctimensec, mode, unused, uid, gid, unused2; };
struct open_out { uint64_t fh; uint32_t flags, pad; };
struct create_in { uint32_t flags, mode, umask, pad; };
struct io_in { uint64_t fh, offset; uint32_t size, io_flags; uint64_t lock_owner; uint32_t flags, pad; };
struct release_in { uint64_t fh; uint32_t flags, release_flags; uint64_t lock_owner; };
struct init_in { uint32_t major, minor, readahead, flags; };
struct init_out { uint32_t major, minor, readahead, flags; uint16_t background, congestion; uint32_t max_write, time_gran, unused[9]; };
struct statfs_out { uint64_t blocks, bfree, bavail, files, ffree; uint32_t bsize, namelen, frsize, pad, spare[6]; };
struct dirent_out { uint64_t ino, off; uint32_t namelen, type; char name[]; };
_Static_assert(sizeof(struct head) == 40 && sizeof(struct entry_out) == 128 && sizeof(struct attr_out) == 104 && sizeof(struct setattr_in) == 88
               && sizeof(struct io_in) == 40 && sizeof(struct init_out) == 64 && sizeof(struct statfs_out) == 80, "as Linux's");

struct req {
    struct req *next;
    uint64_t unique;
    uint32_t len;            // of in
    bool noreply, given_up;  // nobody waits for the answer: given_up's req is freed when it comes
    bool done;
    int32_t error;
    uint32_t got, cap;       // out's bytes, and its room
    uint8_t *out;            // in the same allocation, behind in
    struct waitq wq;
    uint8_t in[] __attribute__((aligned(8)));
};

struct conn {
    spinlock_t lock;         // everything here, and the nodes' refs, lookups and place in the table
    uint32_t refs;           // the open file, and the mount
    bool mounted, ready, dead;
    bool last;               // unmounted: the program hears what is in the queue, then ENODEV
    char type[32];           // for /proc/mounts
    bool others, modes;      // SYS_FUSE_OTHERS, SYS_FUSE_MODES
    uint32_t owner;          // uid
    uint32_t max_write, dev;
    uint64_t unique;
    struct req *queue, **queue_end, *asked; // not read yet; read and not answered
    struct waitq readers, starting;
    struct node *nodes[BUCKETS];
};

struct node {
    struct vnode vn;
    struct conn *c;
    uint64_t id, lookups;
    struct node *next;       // in the table
    struct mutex lock;       // opening, and the directory's entries read last
    struct mutex writing;    // vfs.c's: not one of those that files share, whose holder could wait for a program that wants it
    uint64_t fh[2];          // reading, writing; a directory's is the first
    bool open[2];
    uint8_t *entries;        // DIR_BYTES
    uint32_t bytes;
    uint64_t from;           // the index they begin with
    bool known;              // the root: asked for its attributes once
};

static const struct vnode_ops ops;
static const struct file_ops dev_ops;

static struct node *of(struct vnode *v) { return (struct node *)v; }

static void conn_put(struct conn *c)
{
    if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) == 0)
        kfree(c);
}

// under the lock. Whoever waits gets -ENOTCONN from now on
static void die(struct conn *c)
{
    c->dead = true;
    for (int i = 0; i < 2; i++)
    {
        struct req *r = i == 0 ? c->queue : c->asked;
        while (r != NULL)
        {
            struct req *next = r->next;
            if (r->noreply || r->given_up)
                kfree(r);
            else
            {
                r->error = -ENOTCONN;
                r->done = true;
                wake_all(&r->wq);
            }
            r = next;
        }
    }
    c->queue = c->asked = NULL;
    c->queue_end = &c->queue;
    wake_all(&c->readers);
    wake_all(&c->starting);
}

struct part { const void *p; size_t n; };

static struct req *make(struct conn *c, uint32_t op, uint64_t node, const struct part *parts, int n, size_t cap)
{
    size_t len = sizeof(struct head);
    for (int i = 0; i < n; i++)
        len += parts[i].n;
    size_t in = (len + 7) & ~(size_t)7;
    struct req *r = kmalloc(sizeof(*r) + in + cap);
    *r = (struct req){ .len = (uint32_t)len, .cap = (uint32_t)cap, .out = r->in + in };
    const struct cred *cred = current_cred();
    struct process *p = thread_current_process();
    *(struct head *)r->in = (struct head){ .len = (uint32_t)len, .op = op, .node = node, .uid = cred->euid, .gid = cred->egid, .pid = p != NULL ? (uint32_t)p->pid : 0 };
    uint8_t *at = r->in + sizeof(struct head);
    for (int i = 0; i < n; i++)
    {
        memcpy(at, parts[i].p, parts[i].n);
        at += parts[i].n;
    }
    (void)c;
    return r;
}

// under the lock
static void enqueue(struct conn *c, struct req *r)
{
    r->unique = ((struct head *)r->in)->unique = c->unique += 2; // odd ones are Linux's interrupts
    r->next = NULL;
    *c->queue_end = r;
    c->queue_end = &r->next;
    wake_all(&c->readers);
}

// asks, and nobody waits for the answer
static void tell(struct conn *c, uint32_t op, uint64_t node, const void *in, size_t len)
{
    struct req *r = make(c, op, node, &(struct part){ in, len }, 1, 0);
    r->noreply = op == FORGET;
    r->given_up = !r->noreply;
    uint64_t flags = spin_lock_irqsave(&c->lock);
    bool dead = c->dead;
    if (!dead)
        enqueue(c, r);
    spin_unlock_irqrestore(&c->lock, flags);
    if (dead)
        kfree(r);
    else
        poll_notify();
}

static bool allowed(struct conn *c)
{
    return c->others || current_cred()->euid == c->owner;
}

// asks and waits: the answer's length, at most cap of it in out, or -errno. Only a deadly signal ends the wait early
static int64_t ask(struct conn *c, uint32_t op, uint64_t node, const struct part *parts, int n, void *out, size_t cap)
{
    if (!allowed(c))
        return -EACCES;
    struct req *r = make(c, op, node, parts, n, cap);
    uint64_t flags = spin_lock_irqsave(&c->lock);
    while (!c->ready && !c->dead && !process_dying())
        wait_on_until(&c->starting, &c->lock, timer_ns() + 1000000000ULL);
    if (c->dead || !c->ready)
    {
        spin_unlock_irqrestore(&c->lock, flags);
        kfree(r);
        return c->dead ? -ENOTCONN : -EINTR;
    }
    enqueue(c, r);
    spin_unlock_irqrestore(&c->lock, flags);
    poll_notify();
    flags = spin_lock_irqsave(&c->lock);
    while (!r->done && !process_dying())
        wait_on_until(&r->wq, &c->lock, timer_ns() + 1000000000ULL);
    if (!r->done)
    {
        // not read yet: it never happened. Else its answer finds nobody
        struct req **at = &c->queue;
        while (*at != NULL && *at != r)
            at = &(*at)->next;
        bool queued = *at == r;
        if (queued)
        {
            *at = r->next;
            if (c->queue_end == &r->next)
                c->queue_end = at;
        }
        else
            r->given_up = true;
        spin_unlock_irqrestore(&c->lock, flags);
        if (queued)
            kfree(r);
        return -EINTR;
    }
    spin_unlock_irqrestore(&c->lock, flags);
    int64_t result = r->error < 0 ? r->error : (int64_t)r->got;
    if (r->error == 0 && out != NULL)
        memcpy(out, r->out, r->got);
    kfree(r);
    return result;
}

static int64_t ask1(struct conn *c, uint32_t op, uint64_t node, const void *in, size_t len, void *out, size_t cap)
{
    return ask(c, op, node, &(struct part){ in, len }, 1, out, cap);
}

// a name as the protocol has it: with a NUL
static const char *named(char buf[VFS_NAME_MAX + 1], const char *name, size_t len)
{
    memcpy(buf, name, len);
    buf[len] = '\0';
    return buf;
}

// ---- /dev/fuse ----

struct file *fuse_open(void)
{
    struct conn *c = kmalloc(sizeof(*c));
    memset(c, 0, sizeof(*c));
    c->lock = (spinlock_t)SPINLOCK_INIT;
    c->refs = 1;
    c->queue_end = &c->queue;
    struct file *f = file_alloc(&dev_ops, SYS_STAT_CHR);
    f->priv = c;
    return f;
}

bool is_fuse(struct file *f) { return f->ops == &dev_ops; }

static int64_t dev_read(struct file *f, void *buf, uint64_t len)
{
    struct conn *c = f->priv;
    if (len < MIN_READ)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&c->lock);
    if (!c->mounted)
    {
        spin_unlock_irqrestore(&c->lock, flags);
        return -EPERM;
    }
    while (c->queue == NULL && !c->dead && !c->last)
    {
        bool interrupted = signal_pending();
        if (interrupted || (f->flags & O_NONBLOCK))
        {
            spin_unlock_irqrestore(&c->lock, flags);
            return interrupted ? -EINTR : -EAGAIN;
        }
        wait_on(&c->readers, &c->lock);
    }
    struct req *r = c->queue;
    if (r == NULL)
    {
        spin_unlock_irqrestore(&c->lock, flags);
        return -ENODEV; // unmounted: time to go
    }
    c->queue = r->next;
    if (c->queue == NULL)
        c->queue_end = &c->queue;
    if (r->len > len)
    {
        r->error = -EIO;
        r->done = true;
        bool drop = r->noreply || r->given_up;
        wake_all(&r->wq);
        spin_unlock_irqrestore(&c->lock, flags);
        if (drop)
            kfree(r);
        return -EIO;
    }
    // copied before it is in the list: from then on its answer, or the program's end, may free it. The user's page may have
    // to be read from the disk, so not under the lock
    spin_unlock_irqrestore(&c->lock, flags);
    int64_t n = r->len;
    memcpy(buf, r->in, r->len);
    flags = spin_lock_irqsave(&c->lock);
    bool drop = r->noreply;
    if (c->dead && !drop)
    {
        r->error = -ENOTCONN;
        r->done = true;
        drop = r->given_up;
        wake_all(&r->wq);
    }
    else if (!drop)
    {
        r->next = c->asked;
        c->asked = r;
    }
    spin_unlock_irqrestore(&c->lock, flags);
    if (drop)
        kfree(r);
    return n;
}

static int64_t dev_write(struct file *f, const void *buf, uint64_t len)
{
    struct conn *c = f->priv;
    struct answer a;
    if (len < sizeof(a) || len > MAX_DATA + 4096)
        return -EINVAL;
    memcpy(&a, buf, sizeof(a));
    size_t body = len - sizeof(a);
    if (a.unique == 0) // the program tells of a change behind our back: nothing is kept here that could be old
        return (int64_t)len;
    if (a.len != len || a.error > 0 || a.error <= -4096 || (a.error != 0 && body != 0))
        return -EINVAL;
    uint8_t *copy = body != 0 ? kmalloc(body) : NULL; // see dev_read: the user's page may be out
    if (body != 0)
        memcpy(copy, (const uint8_t *)buf + sizeof(a), body);
    uint64_t flags = spin_lock_irqsave(&c->lock);
    struct req **at = &c->asked, *r;
    while (*at != NULL && (*at)->unique != a.unique)
        at = &(*at)->next;
    r = *at;
    bool drop = false;
    if (r != NULL)
    {
        *at = r->next;
        if (((struct head *)r->in)->op == INIT)
        {
            struct init_out o = { 0 };
            memcpy(&o, copy, body < sizeof(o) ? body : sizeof(o));
            c->max_write = o.max_write < 4096 ? 4096 : o.max_write > MAX_DATA ? MAX_DATA : o.max_write;
            if (a.error != 0 || o.major != 7 || o.minor < 12)
                die(c);
            c->ready = !c->dead;
            wake_all(&c->starting);
        }
        drop = r->given_up;
        r->error = a.error != 0 ? a.error : body > r->cap && !drop ? -EIO : 0;
        r->got = (uint32_t)(r->error == 0 && !drop ? body : 0);
        if (r->got != 0)
            memcpy(r->out, copy, body);
        r->done = true;
        wake_all(&r->wq);
    }
    spin_unlock_irqrestore(&c->lock, flags);
    if (drop)
        kfree(r);
    kfree(copy);
    return r == NULL ? -ENOENT : (int64_t)len;
}

static int16_t dev_poll(struct file *f, int16_t events)
{
    struct conn *c = f->priv;
    uint64_t flags = spin_lock_irqsave(&c->lock);
    int16_t r = (int16_t)((c->queue != NULL ? events & SYS_POLLIN : 0) | (events & SYS_POLLOUT) | (c->dead || (c->last && c->queue == NULL) ? SYS_POLLERR : 0));
    spin_unlock_irqrestore(&c->lock, flags);
    return r;
}

static void dev_close(struct file *f)
{
    struct conn *c = f->priv;
    uint64_t flags = spin_lock_irqsave(&c->lock);
    die(c);
    spin_unlock_irqrestore(&c->lock, flags);
    conn_put(c);
}

static const struct file_ops dev_ops = { .read = dev_read, .write = dev_write, .poll = dev_poll, .close = dev_close };

// ---- nodes ----

static void set_attr(struct node *n, const struct attr *a)
{
    struct vnode *v = &n->vn;
    if (v->cache != NULL && ((int64_t)a->mtime != v->mtime || a->size != v->size))
        pcache_truncate(v, 0); // it changed elsewhere
    v->size = a->size;
    v->mode = a->mode & (n->c->owner == 0 ? 07777 : 01777); // a user's program can't make files that run as another
    v->uid = a->uid;
    v->gid = a->gid;
    v->nlink = a->nlink;
    v->ino = a->ino;
    v->atime = (int64_t)a->atime;
    v->mtime = (int64_t)a->mtime;
    v->ctime = (int64_t)a->ctime;
}

// the node an answer names, with a reference; the program counts it as one more lookup of it
static struct vnode *node_get(struct conn *c, const struct entry_out *e)
{
    uint32_t kind = e->attr.mode & 0170000;
    if (e->node == 0 || e->node == ROOT_ID)
        return NULL;
    struct node *fresh = kmalloc(sizeof(*fresh)), *n;
    memset(fresh, 0, sizeof(*fresh));
    fresh->lock = fresh->writing = (struct mutex)MUTEX_INIT;
    fresh->c = c;
    fresh->id = e->node;
    fresh->vn = (struct vnode){ .type = kind == 0040000 ? VFS_DIR : kind == 0120000 ? VFS_LINK : VFS_FILE, // shortcut: no devices, sockets and pipes there
                                .refs = 1, .dev = c->dev, .ops = &ops };
    uint64_t flags = spin_lock_irqsave(&c->lock);
    for (n = c->nodes[e->node % BUCKETS]; n != NULL && (n->id != e->node || n->vn.type != fresh->vn.type); n = n->next)
        ;
    if (n != NULL)
        __atomic_fetch_add(&n->vn.refs, 1, __ATOMIC_RELAXED);
    else
    {
        n = fresh;
        fresh = NULL;
        n->next = c->nodes[n->id % BUCKETS];
        c->nodes[n->id % BUCKETS] = n;
    }
    n->lookups++;
    spin_unlock_irqrestore(&c->lock, flags);
    kfree(fresh);
    set_attr(n, &e->attr);
    return &n->vn;
}

static void node_put(struct vnode *v)
{
    struct node *n = of(v);
    struct conn *c = n->c;
    uint64_t flags = spin_lock_irqsave(&c->lock);
    bool gone = __atomic_sub_fetch(&v->refs, 1, __ATOMIC_ACQ_REL) == 0 && n->id != ROOT_ID;
    if (gone)
    {
        struct node **at = &c->nodes[n->id % BUCKETS];
        while (*at != n)
            at = &(*at)->next;
        *at = n->next;
    }
    spin_unlock_irqrestore(&c->lock, flags);
    if (!gone)
        return;
    if (n->open[1])
        ask1(c, FLUSH, n->id, &(struct release_in){ .fh = n->fh[1] }, 24, NULL, 0); // close waits until it is written
    for (int i = 0; i < 2; i++)
        if (n->open[i])
            tell(c, v->type == VFS_DIR ? RELEASEDIR : RELEASE, n->id, &(struct release_in){ .fh = n->fh[i], .flags = i == 1 ? O_RDWR : O_RDONLY }, 24);
    tell(c, FORGET, n->id, &n->lookups, 8);
    pcache_free(v);
    kfree(n->entries);
    kfree(n);
}

// what the program has open for it
static int64_t handle(struct node *n, bool write, uint64_t *fh)
{
    int64_t err = 0;
    mutex_lock(&n->lock);
    if (!n->open[write])
    {
        struct open_out o = { 0 };
        uint32_t in[2] = { n->vn.type == VFS_DIR ? O_RDONLY | O_DIRECTORY : write ? O_RDWR : O_RDONLY, 0 };
        err = ask1(n->c, n->vn.type == VFS_DIR ? OPENDIR : OPEN, n->id, in, sizeof(in), &o, sizeof(o));
        n->open[write] = err >= 0 || err == -ENOSYS; // a program without open needs none
        n->fh[write] = o.fh;
        err = n->open[write] ? 0 : err;
    }
    *fh = n->fh[write];
    mutex_unlock(&n->lock);
    return err;
}

static int64_t fuse_read(struct vnode *v, uint64_t offset, void *buf, uint64_t len)
{
    struct node *n = of(v);
    uint64_t fh, done = 0;
    int64_t r = handle(n, false, &fh);
    while (r >= 0 && done < len)
    {
        uint32_t want = len - done < MAX_DATA ? (uint32_t)(len - done) : MAX_DATA;
        r = ask1(n->c, READ, n->id, &(struct io_in){ .fh = fh, .offset = offset + done, .size = want }, sizeof(struct io_in), (uint8_t *)buf + done, want);
        if (r <= 0)
            break;
        done += (uint64_t)r;
        if ((uint32_t)r < want)
            break;
    }
    return done > 0 ? (int64_t)done : r;
}

static int64_t fuse_write(struct vnode *v, uint64_t offset, const void *buf, uint64_t len)
{
    struct node *n = of(v);
    uint64_t fh, done = 0;
    int64_t r = handle(n, true, &fh);
    while (r >= 0 && done < len)
    {
        uint32_t most = n->c->max_write, size = len - done < most ? (uint32_t)(len - done) : most;
        uint32_t out[2] = { 0 };
        struct io_in in = { .fh = fh, .offset = offset + done, .size = size, .flags = O_RDWR };
        r = ask(n->c, WRITE, n->id, (struct part[]){ { &in, sizeof(in) }, { (const uint8_t *)buf + done, size } }, 2, out, sizeof(out));
        if (r < 0)
            break;
        if (out[0] == 0 || out[0] > size)
        {
            r = -EIO;
            break;
        }
        done += out[0];
    }
    if (done > 0 && offset + done > v->size)
        v->size = offset + done;
    return done > 0 ? (int64_t)done : r;
}

static int change(struct node *n, struct setattr_in *in)
{
    struct attr_out o = { 0 };
    int64_t r = ask1(n->c, SETATTR, n->id, in, sizeof(*in), &o, sizeof(o));
    if (r < 0)
        return (int)r;
    set_attr(n, &o.attr);
    return 0;
}

static int fuse_truncate(struct vnode *v, uint64_t size)
{
    return change(of(v), &(struct setattr_in){ .valid = 8, .size = size });
}

static int fuse_setattr(struct vnode *v, uint32_t mode, uint32_t uid, uint32_t gid)
{
    struct setattr_in in = { .valid = (mode != v->mode ? 1 : 0) | (uid != v->uid ? 2 : 0) | (gid != v->gid ? 4 : 0), .uid = uid, .gid = gid,
                             .mode = mode | (v->type == VFS_DIR ? 0040000 : 0100000) };
    return in.valid != 0 ? change(of(v), &in) : 0;
}

static int fuse_settimes(struct vnode *v, int64_t atime, int64_t mtime)
{
    return change(of(v), &(struct setattr_in){ .valid = 16 | 32, .atime = (uint64_t)atime, .mtime = (uint64_t)mtime });
}

// nobody looks the root up, so its attributes are asked for when something in it is
static void root_attr(struct vnode *v)
{
    struct attr_out o = { 0 };
    if (of(v)->id == ROOT_ID && ask1(of(v)->c, GETATTR, ROOT_ID, (uint64_t[2]){ 0 }, 16, &o, sizeof(o)) == sizeof(o))
        set_attr(of(v), &o.attr);
}

static struct vnode *fuse_lookup(struct vnode *dir, const char *name, size_t len)
{
    char buf[VFS_NAME_MAX + 1];
    struct entry_out e = { 0 };
    if (!of(dir)->known)
        of(dir)->known = true, root_attr(dir);
    int64_t r = ask1(of(dir)->c, LOOKUP, of(dir)->id, named(buf, name, len), len + 1, &e, sizeof(e));
    return r == sizeof(e) ? node_get(of(dir)->c, &e) : NULL;
}

static int made(struct conn *c, int64_t r, const struct entry_out *e, struct vnode **out)
{
    if (r < 0)
        return (int)r;
    *out = node_get(c, e);
    return *out != NULL ? 0 : -EIO;
}

static int fuse_create(struct vnode *dir, const char *name, size_t len, uint32_t type, uint32_t mode, uint32_t uid, uint32_t gid, struct vnode **out)
{
    (void)uid, (void)gid; // the program knows who asks
    struct conn *c = of(dir)->c;
    char buf[VFS_NAME_MAX + 1];
    struct part part = { named(buf, name, len), len + 1 };
    struct { struct entry_out e; struct open_out o; } both = { 0 };
    if (type == VFS_DIR)
        return made(c, ask(c, MKDIR, of(dir)->id, (struct part[]){ { &(uint32_t[]){ mode, 0 }, 8 }, part }, 2, &both.e, sizeof(both.e)), &both.e, out);
    if (type != VFS_FILE)
        return -EPERM;
    struct create_in in = { .flags = O_RDWR | O_CREAT | O_EXCL, .mode = mode | 0100000 };
    int64_t r = ask(c, CREATE, of(dir)->id, (struct part[]){ { &in, sizeof(in) }, part }, 2, &both, sizeof(both));
    if (r == -ENOSYS)
        return made(c, ask(c, MKNOD, of(dir)->id, (struct part[]){ { &(uint32_t[]){ mode | 0100000, 0, 0, 0 }, 16 }, part }, 2, &both.e, sizeof(both.e)), &both.e, out);
    int err = made(c, r, &both.e, out);
    if (err < 0)
        return err;
    struct node *n = of(*out);
    mutex_lock(&n->lock);
    bool spare = n->open[1];
    if (!spare)
    {
        n->open[1] = true;
        n->fh[1] = both.o.fh;
    }
    mutex_unlock(&n->lock);
    if (spare)
        tell(c, RELEASE, n->id, &(struct release_in){ .fh = both.o.fh, .flags = O_RDWR }, 24);
    return 0;
}

static int fuse_unlink(struct vnode *dir, const char *name, size_t len, bool is_dir)
{
    char buf[VFS_NAME_MAX + 1];
    int64_t r = ask1(of(dir)->c, is_dir ? RMDIR : UNLINK, of(dir)->id, named(buf, name, len), len + 1, NULL, 0);
    return r < 0 ? (int)r : 0;
}

static int fuse_rename(struct vnode *dir, const char *name, size_t len, struct vnode *new_dir, const char *new_name, size_t new_len)
{
    char a[VFS_NAME_MAX + 1], b[VFS_NAME_MAX + 1];
    int64_t r = ask(of(dir)->c, RENAME, of(dir)->id, (struct part[]){ { &of(new_dir)->id, 8 }, { named(a, name, len), len + 1 }, { named(b, new_name, new_len), new_len + 1 } }, 3, NULL, 0);
    return r < 0 ? (int)r : 0;
}

static int fuse_link(struct vnode *dir, const char *name, size_t len, struct vnode *node)
{
    char buf[VFS_NAME_MAX + 1];
    struct entry_out e = { 0 };
    struct vnode *v;
    int err = made(of(dir)->c, ask(of(dir)->c, LINK, of(dir)->id, (struct part[]){ { &of(node)->id, 8 }, { named(buf, name, len), len + 1 } }, 2, &e, sizeof(e)), &e, &v);
    if (err == 0)
        node_put(v);
    return err;
}

static int fuse_symlink(struct vnode *dir, const char *name, size_t len, const char *target, size_t target_len, uint32_t uid, uint32_t gid)
{
    (void)uid, (void)gid;
    char buf[VFS_NAME_MAX + 1];
    struct entry_out e = { 0 };
    struct vnode *v;
    int err = made(of(dir)->c, ask(of(dir)->c, SYMLINK, of(dir)->id, (struct part[]){ { named(buf, name, len), len + 1 }, { target, target_len }, { "", 1 } }, 3, &e, sizeof(e)), &e, &v);
    if (err == 0)
        node_put(v);
    return err;
}

static int64_t fuse_readlink(struct vnode *v, char *buf, uint64_t size)
{
    char target[1024];
    int64_t r = ask1(of(v)->c, READLINK, of(v)->id, NULL, 0, target, sizeof(target));
    if (r < 0)
        return r;
    r = (uint64_t)r < size ? r : (int64_t)size;
    memcpy(buf, target, (size_t)r);
    return r;
}

static int fuse_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out)
{
    struct node *n = of(dir);
    uint64_t fh;
    int64_t err = handle(n, false, &fh);
    if (err < 0)
        return (int)err;
    if (index == 0)
        root_attr(dir);
    int result = -1;
    mutex_lock(&n->lock);
    if (index == 0)
        n->bytes = 0; // from the start: what is there now
    if (n->entries == NULL)
        n->entries = kmalloc(DIR_BYTES);
    for (bool asked = false;; asked = true)
    {
        // the entry at index, which is where the one before it said to go on
        uint64_t at = n->from;
        for (uint32_t p = 0; p + sizeof(struct dirent_out) <= n->bytes;)
        {
            const struct dirent_out *d = (const void *)(n->entries + p);
            uint32_t size = (sizeof(*d) + d->namelen + 7) & ~7u;
            if (d->namelen == 0 || d->namelen > VFS_NAME_MAX || p + sizeof(*d) + d->namelen > n->bytes)
                break;
            bool dots = d->name[0] == '.' && (d->namelen == 1 || (d->namelen == 2 && d->name[1] == '.'));
            if (at == index && dots)
                index = d->off;
            else if (at == index)
            {
                memcpy(out->name, d->name, d->namelen);
                out->name[d->namelen] = '\0';
                out->type = d->type == 4 ? VFS_DIR : d->type == 10 ? VFS_LINK : VFS_FILE;
                out->next = d->off;
                result = 0;
                break;
            }
            at = d->off;
            p += size;
        }
        if (result == 0 || (asked && n->bytes == 0))
            break;
        if (asked && n->from == index)
            break; // nothing we understand
        struct io_in in = { .fh = fh, .offset = index, .size = DIR_BYTES };
        int64_t r = ask1(n->c, READDIR, n->id, &in, sizeof(in), n->entries, DIR_BYTES);
        result = r < 0 ? (int)r : -1;
        n->bytes = r > 0 ? (uint32_t)r : 0;
        n->from = index;
        if (r <= 0)
            break;
    }
    if (result < 0)
        n->bytes = 0; // the next look is a new one
    mutex_unlock(&n->lock);
    return result;
}

static void fuse_space(struct vnode *v, struct vfs_space *out)
{
    struct statfs_out o = { 0 };
    ask1(of(v)->c, STATFS, of(v)->id, NULL, 0, &o, sizeof(o));
    *out = (struct vfs_space){ .block = o.frsize != 0 ? o.frsize : o.bsize != 0 ? o.bsize : 4096, .blocks = o.blocks, .free = o.bavail, .files = o.files, .files_free = o.ffree };
}

static int64_t fuse_getxattr(struct vnode *v, const char *name, void *buf, uint64_t size)
{
    struct conn *c = of(v)->c;
    uint32_t in[2] = { size < 65536 ? (uint32_t)size : 65536, 0 }, need[2] = { 0 };
    void *out = size != 0 ? buf : need;
    struct part parts[2] = { { in, 8 }, { name, name != NULL ? strlen(name) + 1 : 0 } };
    int64_t r = ask(c, name != NULL ? GETXATTR : LISTXATTR, of(v)->id, parts, name != NULL ? 2 : 1, out, size != 0 ? in[0] : sizeof(need));
    return r == -ENOSYS ? -EOPNOTSUPP : r < 0 || size != 0 ? r : need[0];
}

static int64_t fuse_setxattr(struct vnode *v, const char *name, const void *buf, uint64_t size, uint32_t flags)
{
    uint32_t in[2] = { (uint32_t)size, flags };
    int64_t r = buf == NULL ? ask1(of(v)->c, REMOVEXATTR, of(v)->id, name, strlen(name) + 1, NULL, 0)
                            : ask(of(v)->c, SETXATTR, of(v)->id, (struct part[]){ { in, 8 }, { name, strlen(name) + 1 }, { buf, size } }, 3, NULL, 0);
    return r == -ENOSYS ? -EOPNOTSUPP : r;
}

static bool fuse_release(struct vnode *root)
{
    struct conn *c = of(root)->c;
    uint64_t flags = spin_lock_irqsave(&c->lock);
    bool busy = __atomic_load_n(&root->refs, __ATOMIC_ACQUIRE) > 1;
    for (int i = 0; i < BUCKETS; i++)
        busy |= c->nodes[i] != NULL;
    spin_unlock_irqrestore(&c->lock, flags); // it is out of the table of mounts: nobody finds it any more
    if (busy)
        return false;
    if (of(root)->open[0])
        tell(c, RELEASEDIR, ROOT_ID, &(struct release_in){ .fh = of(root)->fh[0] }, 24);
    flags = spin_lock_irqsave(&c->lock);
    c->last = true;
    wake_all(&c->readers);
    spin_unlock_irqrestore(&c->lock, flags);
    poll_notify();
    kfree(of(root)->entries);
    kfree(root);
    conn_put(c);
    return true;
}

static const struct vnode_ops ops = {
    .read = fuse_read, .write = fuse_write, .truncate = fuse_truncate, .lookup = fuse_lookup, .readdir = fuse_readdir, .create = fuse_create,
    .unlink = fuse_unlink, .put = node_put, .release = fuse_release, .setattr = fuse_setattr, .settimes = fuse_settimes, .rename = fuse_rename,
    .link = fuse_link, .symlink = fuse_symlink, .readlink = fuse_readlink, .space = fuse_space, .getxattr = fuse_getxattr, .setxattr = fuse_setxattr,
};

bool fuse_mine(const struct vnode *root) { return root->ops == &ops && of((struct vnode *)root)->c->owner == current_cred()->euid; }
bool fuse_trusts(const struct vnode *v) { return v->ops == &ops && !of((struct vnode *)v)->c->modes; }
struct mutex *fuse_write_lock(struct vnode *v) { return v->ops == &ops ? &of(v)->writing : NULL; }

int fuse_mount(struct file *f, const char *path, const char *type, uint32_t flags)
{
    if (!is_fuse(f) || (flags & ~(uint32_t)(SYS_FUSE_OTHERS | SYS_FUSE_MODES)))
        return -EINVAL;
    struct conn *c = f->priv;
    uint32_t uid = current_cred()->euid;
    if (uid != 0)
    {
        struct vnode *on = vfs_lookup(path);
        bool mine = on != NULL && on->type == VFS_DIR && on->uid == uid;
        if (on != NULL)
            vfs_put(on);
        if (on == NULL || !mine || (flags & SYS_FUSE_OTHERS))
            return on == NULL ? -ENOENT : -EPERM;
    }
    struct node *root = kmalloc(sizeof(*root));
    memset(root, 0, sizeof(*root));
    root->lock = root->writing = (struct mutex)MUTEX_INIT;
    root->c = c;
    root->id = ROOT_ID;
    root->vn = (struct vnode){ .type = VFS_DIR, .refs = 1, .mode = flags & SYS_FUSE_OTHERS ? 0755 : 0700, .uid = uid, .gid = current_cred()->egid, .nlink = 2, .ino = ROOT_ID, .ops = &ops };
    struct req *r = make(c, INIT, 0, &(struct part){ &(struct init_in){ 7, 31, MAX_DATA, 1 | 1 << 5 }, sizeof(struct init_in) }, 1, 0); // ASYNC_READ, BIG_WRITES
    r->given_up = true;
    uint64_t irq = spin_lock_irqsave(&c->lock);
    bool taken = c->mounted || c->dead;
    if (!taken)
    {
        c->mounted = true;
        c->owner = uid;
        c->others = flags & SYS_FUSE_OTHERS;
        ksnprintf(c->type, sizeof(c->type), "%s", type);
        c->modes = flags & SYS_FUSE_MODES;
        root->vn.dev = c->dev = vfs_new_dev();
        __atomic_add_fetch(&c->refs, 1, __ATOMIC_RELAXED);
        enqueue(c, r);
    }
    spin_unlock_irqrestore(&c->lock, irq);
    int err = taken ? -EBUSY : vfs_mount_fuse(&root->vn, path, c->type);
    if (taken)
        kfree(r);
    if (err < 0)
    {
        kfree(root);
        if (!taken)
        {
            irq = spin_lock_irqsave(&c->lock);
            die(c);
            spin_unlock_irqrestore(&c->lock, irq);
            conn_put(c);
        }
    }
    else
        poll_notify();
    return err;
}
