#include <stdint.h>
#include <stdbool.h>
#include "fs/epoll.h"
#include "core/spinlock.h"
#include "core/process.h"
#include "core/syscall.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "net/socket.h"

// epoll and eventfd (M30b). An epoll file keeps a reference to each file it watches and asks the same
// poll machinery poll(2) uses (socket_poll) what is ready, so lwIP sockets, pipes, ptys and AF_UNIX
// sockets all work. EPOLLONESHOT works; EPOLLET is accepted and ignored (level-triggered), which a
// program that drains each fd it is told about does not notice.
#define ONESHOT (1u << 30) // an entry with no more than this has had its event, until EPOLL_CTL_MOD

struct entry { int fd; struct file *file; uint32_t events; uint64_t data; };

struct epoll {
    spinlock_t lock;
    struct entry *e;
    uint32_t n, cap;
    uint32_t changes, waiters; // ADDs and MODs so far; threads in epoll_poll, which must hear of the next
};

// what epoll_poll polls along with the entries: another thread changed them
struct changed { struct epoll *ep; uint32_t seen; };

static int16_t changed_poll(struct file *f, int16_t events)
{
    struct changed *c = f->priv;
    return __atomic_load_n(&c->ep->changes, __ATOMIC_ACQUIRE) != c->seen ? events : 0;
}

static const struct file_ops changed_ops = { .poll = changed_poll };

// the entries with a reference to each file, so a concurrent control call cannot free it, and room for one more
struct snapshot { uint32_t n, changes; struct entry *e; struct sys_pollfd *fds; struct file **files; };

static struct snapshot snapshot_take(struct epoll *ep)
{
    struct snapshot s;
    uint64_t flags = spin_lock_irqsave(&ep->lock);
    s.n = ep->n;
    s.changes = __atomic_load_n(&ep->changes, __ATOMIC_ACQUIRE);
    s.e = kmalloc((s.n + 1) * sizeof(*s.e));
    for (uint32_t i = 0; i < s.n; i++)
    {
        s.e[i] = ep->e[i];
        file_ref(s.e[i].file);
    }
    spin_unlock_irqrestore(&ep->lock, flags);
    s.fds = kmalloc((s.n + 1) * sizeof(*s.fds));
    s.files = kmalloc((s.n + 1) * sizeof(*s.files));
    for (uint32_t i = 0; i < s.n; i++)
    {
        s.fds[i] = (struct sys_pollfd){ .fd = s.e[i].events == ONESHOT ? -1 : s.e[i].fd, .events = (int16_t)(s.e[i].events & (SYS_POLLIN | SYS_POLLOUT)) };
        s.files[i] = s.e[i].file;
    }
    return s;
}

static void snapshot_drop(struct snapshot *s)
{
    for (uint32_t i = 0; i < s->n; i++)
        file_unref(s->e[i].file);
    kfree(s->e);
    kfree(s->fds);
    kfree(s->files);
}

// poll(2) on the epoll itself: something in it is ready
static int16_t epoll_file_poll(struct file *f, int16_t events)
{
    struct snapshot s = snapshot_take(f->priv);
    int64_t ready = s.n == 0 ? 0 : socket_poll(s.files, s.fds, s.n, 0);
    snapshot_drop(&s);
    return ready > 0 ? events & SYS_POLLIN : 0;
}

static void epoll_close(struct file *f)
{
    struct epoll *ep = f->priv;
    for (uint32_t i = 0; i < ep->n; i++)
        file_unref(ep->e[i].file);
    kfree(ep->e);
    kfree(ep);
}

static const struct file_ops epoll_ops = { .close = epoll_close, .poll = epoll_file_poll };

struct file *epoll_new(void)
{
    struct epoll *ep = kmalloc(sizeof(*ep));
    *ep = (struct epoll){ .lock = SPINLOCK_INIT };
    struct file *f = file_alloc(&epoll_ops, SYS_STAT_EPOLL);
    f->priv = ep;
    return f;
}

static bool is_epoll(struct file *f)
{
    return f->ops == &epoll_ops;
}

// the entry for fd, or -1; ep->lock held
static int find(struct epoll *ep, int fd)
{
    for (uint32_t i = 0; i < ep->n; i++)
        if (ep->e[i].fd == fd)
            return (int)i;
    return -1;
}

static void remove_at(struct epoll *ep, uint32_t i)
{
    ep->e[i] = ep->e[--ep->n];
}

int64_t epoll_control(struct file *epf, int op, int fd, struct file *target, uint32_t events, uint64_t data)
{
    if (!is_epoll(epf) || target == epf || is_epoll(target))
        return -EINVAL; // shortcut: no epoll inside epoll
    struct epoll *ep = epf->priv;
    int64_t result = 0;
    struct file *drop = NULL;
    uint64_t flags = spin_lock_irqsave(&ep->lock);
    int i = find(ep, fd);
    if (op == SYS_EPOLL_ADD)
    {
        if (i >= 0 && ep->e[i].file == target)
            result = -EEXIST;
        else if (i >= 0) // the fd number was reused for another file: the old one is gone
        {
            drop = ep->e[i].file;
            file_ref(target);
            ep->e[i] = (struct entry){ fd, target, events, data };
        }
        else
        {
            if (ep->n == ep->cap)
            {
                uint32_t cap = ep->cap ? ep->cap * 2 : 8;
                struct entry *grown = kmalloc(cap * sizeof(*grown));
                if (ep->n)
                    memcpy(grown, ep->e, ep->n * sizeof(*grown));
                kfree(ep->e);
                ep->e = grown;
                ep->cap = cap;
            }
            file_ref(target);
            ep->e[ep->n++] = (struct entry){ fd, target, events, data };
        }
    }
    else if (i < 0)
        result = -ENOENT;
    else if (op == SYS_EPOLL_MOD)
        ep->e[i].events = events, ep->e[i].data = data;
    else // SYS_EPOLL_DEL
    {
        drop = ep->e[i].file;
        remove_at(ep, i);
    }
    bool tell = result == 0 && op != SYS_EPOLL_DEL;
    if (tell)
        __atomic_add_fetch(&ep->changes, 1, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&ep->lock, flags);
    if (tell && __atomic_load_n(&ep->waiters, __ATOMIC_ACQUIRE) > 0)
        poll_notify();
    if (drop != NULL)
        file_unref(drop);
    return result;
}

// Waits for up to max ready entries; out[i] is the events and data of the i-th. lookup(fd) is the caller's
// fd table (a reference to the file at fd, or NULL): an entry whose fd was closed or reused is dropped here.
int64_t epoll_poll(struct file *epf, struct sys_epoll_event *out, uint32_t max, int64_t timeout_ms,
                   struct file *(*lookup)(int64_t fd))
{
    if (!is_epoll(epf) || max == 0)
        return -EINVAL;
    struct epoll *ep = epf->priv;
    uint64_t deadline = timeout_ms < 0 ? UINT64_MAX : timer_ns() + (uint64_t)timeout_ms * 1000000;
    int64_t result = 0;

    __atomic_add_fetch(&ep->waiters, 1, __ATOMIC_ACQ_REL);
    for (;;)
    {
        struct snapshot s = snapshot_take(ep);
        // dropped: the fd is closed (or now another file), which Linux does by itself
        for (uint32_t i = 0; i < s.n; i++)
        {
            struct file *now = lookup(s.e[i].fd);
            if (now != s.e[i].file)
            {
                epoll_control(epf, SYS_EPOLL_DEL, s.e[i].fd, s.e[i].file, 0, 0);
                s.fds[i].fd = -1; // not polled below
            }
            if (now != NULL)
                file_unref(now);
        }

        struct changed c = { ep, s.changes };
        struct file watch = { .refs = 1, .ops = &changed_ops, .priv = &c };
        s.files[s.n] = &watch;
        s.fds[s.n] = (struct sys_pollfd){ .fd = 0, .events = SYS_POLLIN };
        uint64_t now_ns = timer_ns();
        int64_t left = deadline == UINT64_MAX ? -1 : now_ns >= deadline ? 0 : (int64_t)((deadline - now_ns + 999999) / 1000000);
        result = socket_poll(s.files, s.fds, s.n + 1, left); // sleeps here
        int64_t count = 0;
        for (uint32_t i = 0; result > 0 && i < s.n && count < (int64_t)max; i++)
        {
            if (s.fds[i].revents == 0)
                continue;
            if (s.e[i].events & ONESHOT) // one thread gets it, once
            {
                uint64_t flags = spin_lock_irqsave(&ep->lock);
                int k = find(ep, s.e[i].fd);
                bool ours = k >= 0 && ep->e[k].file == s.e[i].file && ep->e[k].events == s.e[i].events && ep->e[k].data == s.e[i].data;
                if (ours)
                    ep->e[k].events = ONESHOT;
                spin_unlock_irqrestore(&ep->lock, flags);
                if (!ours)
                    continue;
            }
            out[count++] = (struct sys_epoll_event){ .events = (uint32_t)s.fds[i].revents, .data = s.e[i].data };
        }
        snapshot_drop(&s);
        if (result > 0)
            result = count;
        if (result != 0 || (deadline != UINT64_MAX && timer_ns() >= deadline))
            break;
    }
    __atomic_sub_fetch(&ep->waiters, 1, __ATOMIC_ACQ_REL);
    return result;
}

// ---- eventfd ----

struct eventfd {
    spinlock_t lock;
    uint64_t count;
};

static int64_t eventfd_read(struct file *f, void *buf, uint64_t len)
{
    struct eventfd *e = f->priv;
    if (len < 8)
        return -EINVAL;
    for (;;)
    {
        uint64_t generation = poll_generation();
        uint64_t flags = spin_lock_irqsave(&e->lock);
        uint64_t value = e->count;
        e->count = 0;
        spin_unlock_irqrestore(&e->lock, flags);
        if (value != 0)
        {
            memcpy(buf, &value, 8);
            poll_notify(); // writers may have been waiting for room
            return 8;
        }
        if (f->flags & SYS_SOCK_NONBLOCK)
            return -EAGAIN;
        if (signal_pending())
            return -EINTR;
        poll_wait(generation, timer_ns() + 100000000ULL);
    }
}

static int64_t eventfd_write(struct file *f, const void *buf, uint64_t len)
{
    struct eventfd *e = f->priv;
    if (len < 8)
        return -EINVAL;
    uint64_t add;
    memcpy(&add, buf, 8);
    if (add == UINT64_MAX)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&e->lock);
    bool fits = e->count <= UINT64_MAX - 1 - add;
    if (fits)
        e->count += add;
    spin_unlock_irqrestore(&e->lock, flags);
    if (!fits)
        return -EAGAIN; // shortcut: a full counter never blocks the writer
    poll_notify();
    return 8;
}

static int16_t eventfd_poll(struct file *f, int16_t events)
{
    struct eventfd *e = f->priv;
    uint64_t flags = spin_lock_irqsave(&e->lock);
    uint64_t count = e->count;
    spin_unlock_irqrestore(&e->lock, flags);
    return (count > 0 ? events & SYS_POLLIN : 0) | (count < UINT64_MAX - 1 ? events & SYS_POLLOUT : 0);
}

static void eventfd_close(struct file *f)
{
    kfree(f->priv);
}

static const struct file_ops eventfd_ops = { .read = eventfd_read, .write = eventfd_write, .close = eventfd_close,
                                             .poll = eventfd_poll };

struct file *eventfd_new(uint64_t initial, bool nonblock)
{
    struct eventfd *e = kmalloc(sizeof(*e));
    *e = (struct eventfd){ .lock = SPINLOCK_INIT, .count = initial };
    struct file *f = file_alloc(&eventfd_ops, SYS_STAT_EVENTFD);
    f->priv = e;
    f->flags |= nonblock ? SYS_SOCK_NONBLOCK : 0;
    return f;
}
