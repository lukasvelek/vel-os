// AF_UNIX sockets (M26e): streams, and since M45a datagrams (SOCK_DGRAM) and SOCK_SEQPACKET, whose
// messages keep their boundaries (each a 4-byte length and its bytes in the ring). One lock for all of them: connecting touches two sockets, and
// the data paths are short (copies to and from kernel buffers happen outside it).
#include <stdint.h>
#include <stdbool.h>
#include "net/unix.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/syscall.h"
#include "core/syscall_impl.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/heap.h"

#define RING_SIZE   65536 // bytes sent and not read yet, per receiving socket (a power of two)
#define CHUNK       4096  // bytes copied per pass, outside the lock
#define BACKLOG_MAX 128

enum { NEW, LISTENING, CONNECTED, DISCONNECTED };

// files in flight, and who sent them: they came with the byte at offset in the receiver's stream
struct rights {
    struct rights *next;
    uint64_t offset;
    struct unix_cred from;
    uint32_t n;
    struct file *files[UNIX_RIGHTS_MAX];
};

struct usock {
    bool passcred;               // SO_PASSCRED: what arrives says who sent it, files or not
    int type;                    // SYS_SOCK_STREAM, SYS_SOCK_DGRAM or SYS_SOCK_SEQPACKET
    struct usock *dest;          // DGRAM: where connect sends to (a reference), or NULL
    int state;
    uint32_t refs;               // its file, a peer's pointer, a listener's backlog
    struct usock *peer;          // CONNECTED: the other end
    char path[UNIX_PATH_MAX];    // bind's name, or an accepted end's listener's; "" if none
    struct unix_cred own, peer_cred; // who listened; who is at the other end, as they were then
    struct vnode *node;          // the socket node bind made (a reference), or NULL
    struct usock *next_bound;    // in bound, while it has a name
    // LISTENING: connections not accepted yet, oldest first, through next_pending
    struct usock *pending, *next_pending;
    uint32_t npending, backlog;
    // what the peer sent us
    char *ring;                  // RING_SIZE bytes, from connect or accept
    uint64_t head, tail;         // stream offsets: written up to head, read up to tail
    struct rights *rights, **rights_tail;
    uint32_t holds;              // AF_UNIX sockets among the files in rights
    uint32_t in_flight;          // how often this socket itself is among some socket's
    bool eof;                    // the peer shut down writing or closed: reads end at head
    bool shut_wr;                // we shut down writing
    struct waitq readers;        // our data or connections arrive
    struct waitq writers;        // room in our ring (the peer's senders wait here)
};

static spinlock_t unix_lock = SPINLOCK_INIT;
static struct usock *bound;      // sockets with a name, through next_bound

static const struct file_ops unix_ops;

bool unix_is(struct file *f)
{
    return f->ops == &unix_ops;
}

static struct usock *usock_new(void)
{
    struct usock *s = kmalloc(sizeof(*s));
    *s = (struct usock){ .state = NEW, .refs = 1, .readers = WAITQ_INIT, .writers = WAITQ_INIT };
    s->rights_tail = &s->rights;
    return s;
}

static struct file *wrap(struct usock *s)
{
    struct file *f = file_alloc(&unix_ops, SYS_STAT_SOCKET);
    f->priv = s;
    return f;
}

// with unix_lock held: r's files wait in p's ring from now on. A socket that is itself on the way can't hold others, nor
// one that holds others (or listens: the connections in its backlog may) go on its way: so no socket ever keeps itself alive (Linux has a collector for that), and closing
// them never nests deeper than two. false: r would break that
static bool rights_queue(struct usock *p, struct rights *r)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < r->n; i++)
        if (unix_is(r->files[i]))
        {
            struct usock *x = r->files[i]->priv;
            if (x == p || x->holds > 0 || x->state == LISTENING || p->in_flight > 0)
                return false;
            n++;
        }
    for (uint32_t i = 0; i < r->n && n > 0; i++)
        if (unix_is(r->files[i]))
            ((struct usock *)r->files[i]->priv)->in_flight++;
    p->holds += n;
    r->offset = p->head;
    *p->rights_tail = r;
    p->rights_tail = &r->next;
    return true;
}

// with unix_lock held: they left s's ring
static void rights_leave(struct usock *s, struct rights *r)
{
    for (uint32_t i = 0; i < r->n; i++)
        if (unix_is(r->files[i]))
        {
            ((struct usock *)r->files[i]->priv)->in_flight--;
            s->holds--;
        }
}

// with unix_lock held: the reference goes; returns what the caller frees after unlocking
// (the socket, its ring, the files in flight, its node), through *dead
static void put_locked(struct usock *s, struct usock **dead)
{
    if (--s->refs == 0)
    {
        s->next_pending = *dead; // free to reuse: a dead socket is in no backlog
        *dead = s;
    }
}

// frees what put_locked collected, without the lock (closing a file in flight may come back here)
static void free_dead(struct usock *dead)
{
    while (dead != NULL)
    {
        struct usock *s = dead;
        dead = s->next_pending;
        uint64_t flags = spin_lock_irqsave(&unix_lock);
        for (struct rights *r = s->rights; r != NULL; r = r->next)
            rights_leave(s, r);
        spin_unlock_irqrestore(&unix_lock, flags);
        for (struct rights *r = s->rights; r != NULL; )
        {
            struct rights *next = r->next;
            for (uint32_t i = 0; i < r->n; i++)
                file_unref(r->files[i]);
            kfree(r);
            r = next;
        }
        if (s->node != NULL)
            vfs_put(s->node);
        kfree(s->ring);
        kfree(s);
    }
}

// with unix_lock held: s's connection ends; the peer reads the end and its writes fail
static void disconnect_locked(struct usock *s, struct usock **dead)
{
    struct usock *p = s->peer;
    if (p == NULL)
        return;
    p->eof = true;
    p->peer = NULL;
    if (p->state == CONNECTED)
        p->state = DISCONNECTED;
    wake_all(&p->readers);
    wake_all(&p->writers);
    wake_all(&s->writers);
    s->peer = NULL;
    put_locked(p, dead);
    put_locked(s, dead); // the peer's pointer to s
}

static void unix_close(struct file *f)
{
    struct usock *s = f->priv, *dead = NULL;
    uint64_t flags = spin_lock_irqsave(&unix_lock);
    if (s->node != NULL) // bound: in the list
    {
        struct usock **link = &bound;
        while (*link != s)
            link = &(*link)->next_bound;
        *link = s->next_bound;
    }
    while (s->pending != NULL) // connections never accepted: their clients read the end
    {
        struct usock *c = s->pending;
        s->pending = c->next_pending;
        disconnect_locked(c, &dead);
        put_locked(c, &dead); // the backlog's reference
    }
    disconnect_locked(s, &dead);
    if (s->dest != NULL)
    {
        put_locked(s->dest, &dead);
        s->dest = NULL;
    }
    s->state = DISCONNECTED;
    put_locked(s, &dead); // the file's
    spin_unlock_irqrestore(&unix_lock, flags);
    poll_notify();
    free_dead(dead);
}

static struct unix_cred caller(void)
{
    struct process *p = thread_current_process();
    return (struct unix_cred){ (int32_t)p->pid, p->cred.euid, p->cred.egid };
}

static bool creds_wanted; // some socket has had SO_PASSCRED: until then messages without files need no struct rights

bool unix_passcred(struct file *f, int set)
{
    struct usock *s = f->priv;
    if (set > 0)
        __atomic_store_n(&creds_wanted, true, __ATOMIC_RELEASE);
    if (set >= 0)
        __atomic_store_n(&s->passcred, set != 0, __ATOMIC_RELEASE);
    return __atomic_load_n(&s->passcred, __ATOMIC_ACQUIRE);
}

// with unix_lock held: whether r goes to p with what s sends now: one without files only if p asked who sends
static bool rights_go(const struct usock *p, const struct rights *r)
{
    return r != NULL && (r->n > 0 || p->passcred);
}

struct unix_cred unix_peer(struct file *f)
{
    struct usock *s = f->priv;
    uint64_t flags = spin_lock_irqsave(&unix_lock);
    struct unix_cred c = s->state == NEW || s->state == LISTENING ? (struct unix_cred){ 0, UINT32_MAX, UINT32_MAX } : s->peer_cred;
    spin_unlock_irqrestore(&unix_lock, flags);
    return c;
}

// a connected pair (rings allocated before taking the lock); the caller links them up
static void pair_up(struct usock *a, struct usock *b)
{
    a->peer = b;
    b->peer = a;
    a->refs++;
    b->refs++;
    a->state = b->state = CONNECTED;
}

struct file *unix_open(int64_t type, int64_t *err)
{
    int kind = (int)(type & 0xF);
    if (kind != SYS_SOCK_STREAM && kind != SYS_SOCK_DGRAM && kind != SYS_SOCK_SEQPACKET)
    {
        *err = -EPROTONOSUPPORT;
        return NULL;
    }
    struct usock *s = usock_new();
    s->type = kind;
    struct file *f = wrap(s);
    f->flags |= type & SYS_SOCK_NONBLOCK;
    return f;
}

int64_t unix_socketpair(int64_t type, struct file *out[2])
{
    int64_t err;
    out[0] = unix_open(type, &err);
    if (out[0] == NULL)
        return err;
    out[1] = unix_open(type, &err);
    struct usock *a = out[0]->priv, *b = out[1]->priv;
    a->ring = kmalloc(RING_SIZE);
    b->ring = kmalloc(RING_SIZE);
    uint64_t flags = spin_lock_irqsave(&unix_lock);
    pair_up(a, b);
    a->peer_cred = b->peer_cred = caller();
    spin_unlock_irqrestore(&unix_lock, flags);
    return 0;
}

int64_t unix_bind(struct file *f, const char *path)
{
    struct usock *s = f->priv;
    size_t len = strlen(path);
    if (len == 0 || len >= UNIX_PATH_MAX)
        return len == 0 ? -ENOENT : -ENAMETOOLONG;
    if (s->path[0] != '\0' || s->state != NEW)
        return -EINVAL;

    struct vnode *node;
    int err = vfs_create(path, VFS_SOCK, 0777 & ~thread_current_process()->umask, &node);
    if (err < 0)
        return err == -EEXIST ? -EADDRINUSE : err;
    char *ring = s->type == SYS_SOCK_DGRAM ? kmalloc(RING_SIZE) : NULL; // a bound datagram socket receives

    uint64_t flags = spin_lock_irqsave(&unix_lock);
    if (s->path[0] != '\0') // another thread bound it meanwhile
    {
        spin_unlock_irqrestore(&unix_lock, flags);
        kfree(ring);
        vfs_put(node);
        vfs_unlink(path, false);
        return -EINVAL;
    }
    if (ring != NULL && s->ring == NULL)
    {
        s->ring = ring;
        ring = NULL;
    }
    kfree(ring);
    memcpy(s->path, path, len + 1);
    s->node = node;
    s->next_bound = bound;
    bound = s;
    spin_unlock_irqrestore(&unix_lock, flags);
    return 0;
}

int64_t unix_listen(struct file *f, int64_t backlog)
{
    struct usock *s = f->priv;
    uint64_t flags = spin_lock_irqsave(&unix_lock);
    int64_t err = 0;
    if (s->path[0] == '\0') // shortcut: no autobind (an abstract name); bind first
        err = -EINVAL;
    else if (s->type == SYS_SOCK_DGRAM)
        err = -EOPNOTSUPP;
    else if ((s->state != NEW && s->state != LISTENING) || s->in_flight > 0)
        err = -EINVAL;
    else
    {
        s->state = LISTENING;
        s->own = caller();
        s->backlog = backlog <= 0 ? 1 : backlog > BACKLOG_MAX ? BACKLOG_MAX : (uint32_t)backlog;
    }
    spin_unlock_irqrestore(&unix_lock, flags);
    return err;
}

// the bound socket named by (dev, ino), or NULL. unix_lock held
static struct usock *find_bound(uint32_t dev, uint64_t ino)
{
    struct usock *l = bound;
    while (l != NULL && !(l->node->dev == dev && l->node->ino == ino))
        l = l->next_bound;
    return l;
}

// connect on a datagram socket: sends go to that bound datagram socket from now on
static int64_t connect_dgram(struct usock *s, uint32_t dev, uint64_t ino)
{
    struct usock *dead = NULL;
    uint64_t flags = spin_lock_irqsave(&unix_lock);
    struct usock *t = find_bound(dev, ino);
    int64_t err = t == NULL || t->type != SYS_SOCK_DGRAM ? -ECONNREFUSED : 0;
    if (err == 0)
    {
        t->refs++;
        if (s->dest != NULL)
            put_locked(s->dest, &dead);
        s->dest = t;
    }
    spin_unlock_irqrestore(&unix_lock, flags);
    free_dead(dead);
    return err;
}

int64_t unix_connect(struct file *f, const char *path)
{
    struct usock *s = f->priv;
    struct vnode *node = vfs_lookup(path);
    if (node == NULL)
        return -ENOENT;
    bool sock = node->type == VFS_SOCK, writable = vfs_permitted(node, VFS_W);
    uint32_t dev = node->dev;
    uint64_t ino = node->ino;
    vfs_put(node);
    if (!sock)
        return -ECONNREFUSED;
    if (!writable)
        return -EACCES;
    if (s->type == SYS_SOCK_DGRAM)
        return connect_dgram(s, dev, ino);

    struct usock *server = usock_new(); // the end accept will return
    server->type = s->type;
    server->ring = kmalloc(RING_SIZE);
    char *ring = kmalloc(RING_SIZE);

    int64_t err = 0;
    struct usock *dead = NULL;
    uint64_t flags = spin_lock_irqsave(&unix_lock);
    struct usock *l = bound;
    while (l != NULL && !(l->node->dev == dev && l->node->ino == ino))
        l = l->next_bound;
    if (s->state == CONNECTED)
        err = -EISCONN;
    else if (s->state != NEW)
        err = -EINVAL;
    else if (l == NULL || l->state != LISTENING || l->type != s->type)
        err = -ECONNREFUSED;
    else if (l->npending >= l->backlog)
        err = -EAGAIN; // shortcut: a full backlog refuses at once instead of waiting for room
    if (err == 0)
    {
        s->ring = ring;
        ring = NULL;
        pair_up(s, server);
        s->peer_cred = l->own;
        server->peer_cred = caller();
        memcpy(server->path, l->path, UNIX_PATH_MAX); // the client's getpeername shows it, as on Linux
        // the backlog holds server's first reference
        struct usock **tail = &l->pending;
        while (*tail != NULL)
            tail = &(*tail)->next_pending;
        *tail = server;
        server->next_pending = NULL;
        l->npending++;
        wake_all(&l->readers);
    }
    else
        put_locked(server, &dead);
    spin_unlock_irqrestore(&unix_lock, flags);
    poll_notify();
    free_dead(dead);
    kfree(ring);
    return err;
}

struct file *unix_accept(struct file *f, bool nonblock, int64_t *err)
{
    struct usock *s = f->priv;
    uint64_t flags = spin_lock_irqsave(&unix_lock);
    while (s->state == LISTENING && s->pending == NULL)
    {
        if (nonblock || signal_pending())
        {
            spin_unlock_irqrestore(&unix_lock, flags);
            *err = nonblock ? -EAGAIN : -EINTR;
            return NULL;
        }
        wait_on(&s->readers, &unix_lock);
    }
    if (s->state != LISTENING)
    {
        spin_unlock_irqrestore(&unix_lock, flags);
        *err = -EINVAL;
        return NULL;
    }
    struct usock *c = s->pending;
    s->pending = c->next_pending;
    s->npending--;
    spin_unlock_irqrestore(&unix_lock, flags);
    return wrap(c); // the backlog's reference becomes the file's
}

// sends one message of a datagram or seqpacket socket: whole, or not at all. to: a path for
// sendto on a datagram socket, or NULL. r: files that go with it (taken, even on failure)
static int64_t send_message(struct usock *s, const char *to, const void *buf, uint64_t len, struct rights *r, bool nonblock)
{
    uint32_t dev = 0;
    uint64_t ino = 0;
    int64_t err = 0;
    if (len > RING_SIZE - 4)
        err = -EMSGSIZE;
    else if (to != NULL && s->type == SYS_SOCK_DGRAM)
    {
        struct vnode *node = vfs_lookup(to);
        if (node == NULL)
            err = -ENOENT;
        else
        {
            dev = node->dev;
            ino = node->ino;
            err = node->type != VFS_SOCK ? -ECONNREFUSED : !vfs_permitted(node, VFS_W) ? -EACCES : 0;
            vfs_put(node);
        }
    }
    char *msg = err == 0 ? kmalloc(len + 4) : NULL;
    if (msg != NULL)
    {
        uint32_t n32 = (uint32_t)len;
        memcpy(msg, &n32, 4);
        memcpy(msg + 4, buf, len); // the user's buffer, outside the lock (it may fault)
    }
    else if (err == 0)
        err = -ENOMEM;

    uint64_t flags = spin_lock_irqsave(&unix_lock);
    while (err == 0)
    {
        struct usock *p = to != NULL && s->type == SYS_SOCK_DGRAM ? find_bound(dev, ino) : s->dest != NULL ? s->dest : s->peer;
        if (p == NULL || p->ring == NULL || (p->type != s->type) || p->state == DISCONNECTED || s->shut_wr)
        {
            err = s->type == SYS_SOCK_DGRAM ? (p == NULL && to == NULL && s->dest == NULL && s->peer == NULL ? -ENOTCONN : -ECONNREFUSED)
                : s->state == NEW || s->state == LISTENING ? -ENOTCONN : -EPIPE;
            break;
        }
        if (RING_SIZE - (p->head - p->tail) >= len + 4)
        {
            if (rights_go(p, r))
            {
                if (!rights_queue(p, r)) // the files come out with the message
                {
                    err = -ETOOMANYREFS;
                    break;
                }
                r = NULL;
            }
            for (uint64_t i = 0; i < len + 4; i++)
                p->ring[(p->head + i) % RING_SIZE] = msg[i];
            p->head += len + 4;
            wake_all(&p->readers);
            break;
        }
        if (nonblock || signal_pending())
        {
            err = nonblock ? -EAGAIN : -EINTR;
            break;
        }
        wait_on(&p->writers, &unix_lock);
    }
    spin_unlock_irqrestore(&unix_lock, flags);
    poll_notify();
    kfree(msg);
    if (r != NULL)
    {
        for (uint32_t i = 0; i < r->n; i++)
            file_unref(r->files[i]);
        kfree(r);
    }
    return err < 0 ? err : (int64_t)len;
}

int64_t unix_send(struct file *f, const char *to, const void *buf, uint64_t len, struct file **files, uint32_t nfiles, uint64_t flags)
{
    struct usock *s = f->priv;
    bool nonblock = (flags & SYS_MSG_DONTWAIT) || (f->flags & SYS_SOCK_NONBLOCK);
    struct rights *r = NULL;
    if (nfiles > 0 || __atomic_load_n(&creds_wanted, __ATOMIC_ACQUIRE))
    {
        r = kmalloc(sizeof(*r));
        r->next = NULL;
        r->from = caller();
        r->n = nfiles;
        memcpy(r->files, files, nfiles * sizeof(files[0]));
    }
    if (s->type != SYS_SOCK_STREAM)
    {
        int64_t n = send_message(s, to, buf, len, r, nonblock);
        if (n == -EPIPE && !(flags & SYS_MSG_NOSIGNAL))
            process_kill(thread_current_process()->pid, SIGPIPE);
        return n;
    }
    char *chunk = kmalloc(CHUNK);
    int64_t done = 0, err = 0;
    struct usock *dead = NULL;

    while ((uint64_t)done < len) // files with no bytes go back, as on Linux: nothing carries them
    {
        uint64_t n = len - done < CHUNK ? len - done : CHUNK;
        memcpy(chunk, (const char *)buf + done, n); // the user's buffer, outside the lock (it may fault)
        uint64_t flags = spin_lock_irqsave(&unix_lock);
        uint64_t sent = 0;
        for (;;)
        {
            struct usock *p = s->peer;
            if (s->state != CONNECTED || p == NULL || s->shut_wr)
            {
                err = s->state == NEW || s->state == LISTENING ? -ENOTCONN : -EPIPE;
                break;
            }
            uint64_t room = RING_SIZE - (p->head - p->tail);
            if (room > 0)
            {
                if (rights_go(p, r))
                {
                    if (!rights_queue(p, r)) // the files come out with the first byte
                    {
                        err = -ETOOMANYREFS;
                        break;
                    }
                    r = NULL;
                }
                sent = n < room ? n : room;
                for (uint64_t i = 0; i < sent; i++)
                    p->ring[(p->head + i) % RING_SIZE] = chunk[i];
                p->head += sent;
                wake_all(&p->readers);
                break;
            }
            if (nonblock || signal_pending())
            {
                err = nonblock ? -EAGAIN : -EINTR;
                break;
            }
            wait_on(&p->writers, &unix_lock);
        }
        spin_unlock_irqrestore(&unix_lock, flags);
        poll_notify();
        done += sent;
        if (err < 0)
            break;
    }
    kfree(chunk);
    free_dead(dead);
    if (r != NULL) // never sent: the files go back
    {
        for (uint32_t i = 0; i < r->n; i++)
            file_unref(r->files[i]);
        kfree(r);
    }
    if (done == 0 && err == -EPIPE && !(flags & SYS_MSG_NOSIGNAL))
        process_kill(thread_current_process()->pid, SIGPIPE);
    return done > 0 ? done : err;
}

int64_t unix_recv(struct file *f, void *buf, uint64_t len, struct file **files, uint32_t *nfiles, int32_t *msg_flags,
                  uint64_t rflags, struct unix_cred *from_out)
{
    struct usock *s = f->priv;
    bool nonblock = (rflags & SYS_MSG_DONTWAIT) || (f->flags & SYS_SOCK_NONBLOCK);
    bool peek = rflags & SYS_MSG_PEEK, stream = s->type == SYS_SOCK_STREAM;
    uint32_t max = *nfiles;
    *nfiles = 0;
    *msg_flags = 0;
    struct unix_cred sender = { 0, 65534, 65534 }; // nobody, as on Linux
    uint64_t cap = stream ? CHUNK : RING_SIZE;
    if (len > cap)
        len = cap;
    char *chunk = kmalloc(len > 0 ? len : 1);
    struct rights *got = NULL, **got_tail = &got;

    uint64_t flags = spin_lock_irqsave(&unix_lock);
    int64_t n = 0;
    bool receives = s->state == CONNECTED || s->state == DISCONNECTED || (s->type == SYS_SOCK_DGRAM && s->ring != NULL);
    for (;;)
    {
        if (s->head != s->tail)
            break;
        if (s->eof || !receives)
        {
            n = receives ? 0 : -ENOTCONN;
            break;
        }
        if (nonblock || signal_pending())
        {
            n = nonblock ? -EAGAIN : -EINTR;
            break;
        }
        wait_on(&s->readers, &unix_lock);
    }
    if (s->head != s->tail)
    {
        uint64_t from = s->tail, take, used;
        if (stream)
        {
            uint64_t avail = s->head - s->tail;
            // don't read into a later message's files: they come out with their own first byte
            for (struct rights *r = s->rights; r != NULL; r = r->next)
                if (r->offset > s->tail)
                {
                    if (r->offset - s->tail < avail)
                        avail = r->offset - s->tail;
                    break;
                }
            take = used = len < avail ? len : avail;
        }
        else // a message: its length, then its bytes; what doesn't fit in buf is dropped (MSG_TRUNC)
        {
            uint32_t mlen;
            for (int i = 0; i < 4; i++)
                ((char *)&mlen)[i] = s->ring[(s->tail + i) % RING_SIZE];
            from += 4;
            take = len < mlen ? len : mlen;
            used = 4 + (uint64_t)mlen;
            if (take < mlen)
                *msg_flags |= SYS_MSG_TRUNC;
        }
        for (uint64_t i = 0; i < take; i++)
            chunk[i] = s->ring[(from + i) % RING_SIZE];
        n = (int64_t)take;
        if (s->rights != NULL && s->rights->offset < s->tail + used)
            sender = s->rights->from;
        if (!peek) // a peek leaves the bytes and their files for the next read
        {
            s->tail += used;
            while (s->rights != NULL && s->rights->offset < s->tail)
            {
                struct rights *r = s->rights;
                s->rights = r->next;
                if (s->rights == NULL)
                    s->rights_tail = &s->rights;
                r->next = NULL;
                rights_leave(s, r);
                *got_tail = r;
                got_tail = &r->next;
            }
            wake_all(&s->writers);
        }
    }
    spin_unlock_irqrestore(&unix_lock, flags);
    poll_notify();

    if (from_out != NULL)
        *from_out = sender;
    if (n > 0)
        memcpy(buf, chunk, (uint64_t)n);
    kfree(chunk);
    for (struct rights *r = got; r != NULL; )
    {
        struct rights *next = r->next;
        for (uint32_t i = 0; i < r->n; i++)
        {
            if (*nfiles < max)
                files[(*nfiles)++] = r->files[i];
            else
            {
                file_unref(r->files[i]); // no room in the caller's control buffer (MSG_CTRUNC)
                *msg_flags |= SYS_MSG_CTRUNC;
            }
        }
        kfree(r);
        r = next;
    }
    return n;
}

int64_t unix_shutdown(struct file *f, int64_t how)
{
    struct usock *s = f->priv;
    if (how < 0 || how > 2)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&unix_lock);
    int64_t err = 0;
    if (s->state != CONNECTED)
        err = s->state == DISCONNECTED ? 0 : -ENOTCONN; // the peer closed first: nothing is left to end, as on Linux
    else
    {
        if (how != 0) // writing: the peer reads the end
        {
            s->shut_wr = true;
            s->peer->eof = true;
            wake_all(&s->peer->readers);
        }
        if (how != 1) // reading: our reads end
        {
            s->eof = true;
            wake_all(&s->readers);
        }
    }
    spin_unlock_irqrestore(&unix_lock, flags);
    poll_notify();
    return err;
}

int64_t unix_name(struct file *f, bool peer, char path[UNIX_PATH_MAX])
{
    struct usock *s = f->priv;
    uint64_t flags = spin_lock_irqsave(&unix_lock);
    int64_t err = 0;
    struct usock *of = peer ? (s->dest != NULL ? s->dest : s->peer) : s;
    if (peer && of == NULL)
        err = -ENOTCONN;
    else
        memcpy(path, of->path, UNIX_PATH_MAX);
    spin_unlock_irqrestore(&unix_lock, flags);
    return err;
}

static int64_t unix_read(struct file *f, void *buf, uint64_t len)
{
    uint32_t n = 0;
    int32_t mf;
    return unix_recv(f, buf, len, NULL, &n, &mf, 0, NULL);
}

static int64_t unix_write(struct file *f, const void *buf, uint64_t len)
{
    return unix_send(f, NULL, buf, len, NULL, 0, 0);
}

static int16_t unix_poll(struct file *f, int16_t events)
{
    struct usock *s = f->priv;
    uint64_t flags = spin_lock_irqsave(&unix_lock);
    bool in = s->state == LISTENING ? s->pending != NULL : s->head != s->tail || s->eof;
    struct usock *p = s->dest != NULL ? s->dest : s->peer;
    bool out = (s->state == CONNECTED || s->dest != NULL) && p != NULL && !s->shut_wr
            && RING_SIZE - (p->head - p->tail) > (s->type == SYS_SOCK_STREAM ? 0 : 4);
    bool hup = s->state == DISCONNECTED;
    spin_unlock_irqrestore(&unix_lock, flags);
    return (int16_t)((in ? events & SYS_POLLIN : 0) | (out ? events & SYS_POLLOUT : 0) | (hup ? SYS_POLLHUP : 0));
}

static int64_t unix_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    struct usock *s = f->priv;
    if (request != SYS_FIONREAD)
        return -ENOTTY;
    uint64_t flags = spin_lock_irqsave(&unix_lock);
    uint32_t n = (uint32_t)(s->head - s->tail);
    if (n != 0 && s->type != SYS_SOCK_STREAM) // the next message's length, which it starts with
        for (int i = 0; i < 4; i++)
            ((char *)&n)[i] = s->ring[(s->tail + i) % RING_SIZE];
    bool listening = s->state == LISTENING;
    spin_unlock_irqrestore(&unix_lock, flags);
    return listening ? -EINVAL : copy_to_user(arg, &n, sizeof(n)) < 0 ? -EFAULT : 0;
}

static const struct file_ops unix_ops = { .read = unix_read, .write = unix_write, .close = unix_close,
                                          .poll = unix_poll, .ioctl = unix_ioctl };

int unix_type(struct file *f)
{
    return ((struct usock *)f->priv)->type;
}
