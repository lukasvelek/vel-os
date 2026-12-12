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
// sockets all work. Level-triggered only: EPOLLET and EPOLLONESHOT are accepted and ignored, which a
// program that drains each fd it is told about does not notice.

struct entry { int fd; struct file *file; uint32_t events; uint64_t data; };

struct epoll {
    spinlock_t lock;
    struct entry *e;
    uint32_t n, cap;
};

static void epoll_close(struct file *f)
{
    struct epoll *ep = f->priv;
    for (uint32_t i = 0; i < ep->n; i++)
        file_unref(ep->e[i].file);
    kfree(ep->e);
    kfree(ep);
}

static const struct file_ops epoll_ops = { .close = epoll_close };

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
    spin_unlock_irqrestore(&ep->lock, flags);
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

    for (;;)
    {
        // a snapshot: each file with a reference of ours, so a concurrent control call cannot free it
        uint64_t flags = spin_lock_irqsave(&ep->lock);
        uint32_t n = ep->n;
        struct entry *snap = kmalloc((n ? n : 1) * sizeof(*snap));
        for (uint32_t i = 0; i < n; i++)
        {
            snap[i] = ep->e[i];
            file_ref(snap[i].file);
        }
        spin_unlock_irqrestore(&ep->lock, flags);

        // dropped: the fd is closed (or now another file), which Linux does by itself
        for (uint32_t i = 0; i < n; i++)
        {
            struct file *now = lookup(snap[i].fd);
            if (now != snap[i].file)
            {
                epoll_control(epf, SYS_EPOLL_DEL, snap[i].fd, snap[i].file, 0, 0);
                snap[i].fd = -1; // not polled below
            }
            if (now != NULL)
                file_unref(now);
        }

        struct sys_pollfd *fds = kmalloc((n ? n : 1) * sizeof(*fds));
        struct file **files = kmalloc((n ? n : 1) * sizeof(*files));
        for (uint32_t i = 0; i < n; i++)
        {
            fds[i] = (struct sys_pollfd){ .fd = snap[i].fd, .events = (int16_t)(snap[i].events & (SYS_POLLIN | SYS_POLLOUT)) };
            files[i] = snap[i].file;
        }
        uint64_t now_ns = timer_ns();
        int64_t left = deadline == UINT64_MAX ? -1 : now_ns >= deadline ? 0 : (int64_t)((deadline - now_ns + 999999) / 1000000);
        // sleeps in socket_poll; n = 0 only waits out the timeout (a signal cuts it short)
        int64_t ready = n == 0 ? 0 : socket_poll(files, fds, n, left);
        if (n == 0 && left != 0)
        {
            // shortcut: an epoll with nothing in it sleeps in 50 ms slices
            timer_sleep_ms(left < 0 || left > 50 ? 50 : (uint32_t)left);
            ready = 0;
        }
        int64_t count = 0;
        for (uint32_t i = 0; ready > 0 && i < n && count < (int64_t)max; i++)
            if (fds[i].revents != 0)
                out[count++] = (struct sys_epoll_event){ .events = (uint32_t)fds[i].revents, .data = snap[i].data };
        for (uint32_t i = 0; i < n; i++)
            file_unref(snap[i].file);
        kfree(snap);
        kfree(fds);
        kfree(files);
        if (ready < 0)
            return ready;
        if (count > 0 || (deadline != UINT64_MAX && timer_ns() >= deadline))
            return count;
        if (n == 0 && signal_pending())
            return -EINTR;
    }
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
    f->flags = nonblock ? SYS_SOCK_NONBLOCK : 0;
    return f;
}
