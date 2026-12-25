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

// epoll and eventfd (M30b). lwIP's sockets tell which of them has an event (epoll_socket_event), so an epoll_wait looks
// only at those, however many idle connections it has (M51b); everything else it holds (pipes, ptys, AF_UNIX) it asks each
// time, as poll(2) does. As on Linux an entry goes when the last descriptor of its file is closed: it holds no reference.
//
// EPOLLET (Go, tokio and libuv need it: they never look away from a socket that can be written to). lwIP's events are edges
// already. The other files are asked, so an entry remembers what it has `told` and says nothing of it again until the program
// has used the file that way (epoll_used) or it was not ready in between.
// shortcut: more data for a pipe that was never read since the last event is no new event, as it is on Linux
#define ONESHOT (1u << 30) // an entry with no more than this has had its event, until EPOLL_CTL_MOD
#define EDGE    (1u << 31) // EPOLLET
#define SOCKET_LISTS 4096

struct entry {
    struct epoll *ep;
    int fd, sock;           // sock: lwIP's number, -1 for another file
    struct file *file;
    uint32_t events;
    uint64_t data;
    int16_t told;           // EDGE, and no socket of lwIP's
    bool queued;            // in ep's queue
    struct entry *next, **at;             // in ep->others or the socket's list
    struct entry *file_next, **file_at;   // the file's entries
    struct entry *q_next, *q_prev;        // ep's queue
};

struct epoll {
    struct entry **by_fd;   // cap of them
    int cap;
    struct entry *others;   // the entries that are no sockets
    uint32_t nothers;
    struct entry *head, *tail; // the sockets that may be ready
    uint32_t nqueued, waiters; // threads in epoll_poll
};

// shortcut: one lock for every epoll and entry; a lock per epoll when many CPUs serve connections and wait for it
static spinlock_t lock = SPINLOCK_INIT;
static struct entry *by_socket[SOCKET_LISTS];
static uint32_t edges; // entries with `told`: without any, epoll_used has nothing to do

static void enqueue(struct entry *e)
{
    struct epoll *ep = e->ep;
    e->queued = true;
    e->q_next = NULL;
    e->q_prev = ep->tail;
    *(ep->tail != NULL ? &ep->tail->q_next : &ep->head) = e;
    ep->tail = e;
    ep->nqueued++;
}

static void dequeue(struct entry *e)
{
    struct epoll *ep = e->ep;
    *(e->q_prev != NULL ? &e->q_prev->q_next : &ep->head) = e->q_next;
    *(e->q_next != NULL ? &e->q_next->q_prev : &ep->tail) = e->q_prev;
    e->queued = false;
    ep->nqueued--;
}

static void insert(struct entry *e, struct entry **list)
{
    e->next = *list;
    e->at = list;
    if (e->next != NULL)
        e->next->at = &e->next;
    *list = e;
    e->file_next = e->file->watchers;
    e->file_at = &e->file->watchers;
    if (e->file_next != NULL)
        e->file_next->file_at = &e->file_next;
    e->file->watchers = e;
}

static void unlink_entry(struct entry *e) // the caller frees it, without the lock
{
    if (e->queued)
        dequeue(e);
    *e->at = e->next;
    if (e->next != NULL)
        e->next->at = e->at;
    *e->file_at = e->file_next;
    if (e->file_next != NULL)
        e->file_next->file_at = e->file_at;
    e->ep->nothers -= e->sock < 0;
    edges -= e->sock < 0 && (e->events & EDGE);
    e->ep->by_fd[e->fd] = NULL;
}

void epoll_forget(struct file *f)
{
    for (;;)
    {
        uint64_t flags = spin_lock_irqsave(&lock);
        struct entry *e = f->watchers;
        if (e != NULL)
            unlink_entry(e);
        spin_unlock_irqrestore(&lock, flags);
        if (e == NULL)
            return;
        kfree(e);
    }
}

void epoll_socket_event(int sock)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    for (struct entry *e = by_socket[sock % SOCKET_LISTS]; e != NULL; e = e->next)
        if (e->sock == sock && !e->queued)
        {
            enqueue(e);
            if (e->ep->waiters > 0)
                poll_notify_key(e->ep);
        }
    spin_unlock_irqrestore(&lock, flags);
}

// Takes the queue's entries once through: up to max that are ready into out, and back into the queue as long as they are.
// out NULL: only whether there is one
static uint32_t take_sockets(struct epoll *ep, struct sys_epoll_event *out, uint32_t max)
{
    uint32_t count = 0;
    uint64_t flags = spin_lock_irqsave(&lock);
    for (uint32_t left = ep->nqueued; left > 0 && count < max; left--)
    {
        struct entry *e = ep->head;
        dequeue(e); // before looking: an event from here on queues it again
        int16_t got = e->events == ONESHOT ? 0 : e->file->ops->poll(e->file, (int16_t)(e->events & (SYS_POLLIN | SYS_POLLOUT)));
        if (got == 0)
            continue;
        if (out != NULL)
        {
            out[count] = (struct sys_epoll_event){ .events = (uint32_t)got, .data = e->data };
            if (e->events & ONESHOT)
                e->events = ONESHOT;
        }
        count++;
        if (out == NULL || (e->events != ONESHOT && !(e->events & EDGE)))
            enqueue(e);
    }
    spin_unlock_irqrestore(&lock, flags);
    return count;
}

// the other entries, with a reference to each file, so they can be asked without the lock
struct snapshot { uint32_t n; struct entry *e; };

static struct snapshot snapshot_take(struct epoll *ep)
{
    struct snapshot s = { 0 };
    for (uint32_t room = __atomic_load_n(&ep->nothers, __ATOMIC_ACQUIRE) + 4;; room *= 2)
    {
        s.e = kmalloc(room * sizeof(*s.e));
        uint64_t flags = spin_lock_irqsave(&lock);
        bool fits = ep->nothers <= room;
        for (struct entry *e = fits ? ep->others : NULL; e != NULL; e = e->next)
            if (e->events != ONESHOT && file_tryref(e->file)) // else it is being closed
                s.e[s.n++] = *e;
        spin_unlock_irqrestore(&lock, flags);
        if (fits)
            return s;
        kfree(s.e);
    }
}

static void snapshot_drop(struct snapshot *s)
{
    for (uint32_t i = 0; i < s->n; i++)
        file_unref(s->e[i].file);
    kfree(s->e);
}

static int16_t ask(const struct entry *e)
{
    int16_t events = (int16_t)(e->events & (SYS_POLLIN | SYS_POLLOUT));
    return e->file->ops->poll != NULL ? e->file->ops->poll(e->file, events) : events; // regular files never block
}

static uint32_t take_others(struct epoll *ep, struct sys_epoll_event *out, uint32_t max)
{
    if (__atomic_load_n(&ep->nothers, __ATOMIC_ACQUIRE) == 0 || max == 0)
        return 0;
    struct snapshot s = snapshot_take(ep);
    uint32_t count = 0;
    for (uint32_t i = 0; i < s.n && count < max; i++)
    {
        int16_t got = ask(&s.e[i]);
        if (s.e[i].events & EDGE)
        {
            uint64_t flags = spin_lock_irqsave(&lock);
            struct entry *e = ep->by_fd[s.e[i].fd];
            bool ours = e != NULL && e->file == s.e[i].file, fresh = ours && (got & ~e->told);
            if (ours && (out != NULL || !fresh))
                e->told = got;
            spin_unlock_irqrestore(&lock, flags);
            if (!fresh)
                continue;
        }
        if (got == 0)
            continue;
        if ((s.e[i].events & ONESHOT) && out != NULL) // one thread gets it, once
        {
            uint64_t flags = spin_lock_irqsave(&lock);
            struct entry *e = ep->by_fd[s.e[i].fd];
            bool ours = e != NULL && e->file == s.e[i].file && e->events == s.e[i].events && e->data == s.e[i].data;
            if (ours)
            {
                edges -= !!(e->events & EDGE);
                e->events = ONESHOT;
            }
            spin_unlock_irqrestore(&lock, flags);
            if (!ours)
                continue;
        }
        if (out != NULL)
            out[count] = (struct sys_epoll_event){ .events = (uint32_t)got, .data = s.e[i].data };
        count++;
    }
    snapshot_drop(&s);
    return count;
}

// poll(2) on the epoll itself: something in it is ready
static int16_t epoll_file_poll(struct file *f, int16_t events)
{
    return take_sockets(f->priv, NULL, 1) > 0 || take_others(f->priv, NULL, 1) > 0 ? events & SYS_POLLIN : 0;
}

static void epoll_close(struct file *f)
{
    struct epoll *ep = f->priv;
    for (int fd = 0; fd < ep->cap; fd++)
    {
        uint64_t flags = spin_lock_irqsave(&lock); // a file in it may be closing right now
        struct entry *e = ep->by_fd[fd];
        if (e != NULL)
            unlink_entry(e);
        spin_unlock_irqrestore(&lock, flags);
        kfree(e);
    }
    kfree(ep->by_fd);
    kfree(ep);
}

static const struct file_ops epoll_ops = { .close = epoll_close, .poll = epoll_file_poll };

struct file *epoll_new(void)
{
    struct epoll *ep = kmalloc(sizeof(*ep));
    *ep = (struct epoll){ 0 };
    struct file *f = file_alloc(&epoll_ops, SYS_STAT_EPOLL);
    f->priv = ep;
    return f;
}

static const struct file_ops eventfd_ops;

bool epoll_edges(void) { return __atomic_load_n(&edges, __ATOMIC_ACQUIRE) != 0; }

void epoll_used(struct file *f, int16_t how)
{
    if (f->ops == &eventfd_ops)
        how = SYS_POLLIN | SYS_POLLOUT; // one file for both sides: a write is news to who reads
    uint64_t flags = spin_lock_irqsave(&lock);
    for (struct entry *e = f->watchers; e != NULL; e = e->file_next)
        if (e->told & how)
        {
            e->told &= ~how;
            if (e->ep->waiters > 0)
                poll_notify_key(e->ep);
        }
    spin_unlock_irqrestore(&lock, flags);
}

static bool is_epoll(struct file *f)
{
    return f->ops == &epoll_ops;
}

int64_t epoll_control(struct file *epf, int op, int fd, struct file *target, uint32_t events, uint64_t data)
{
    if (!is_epoll(epf) || target == epf || is_epoll(target))
        return -EINVAL; // shortcut: no epoll inside epoll
    if (op == SYS_EPOLL_ADD && target->ops->poll == NULL)
        return -EPERM; // as on Linux: a file of a disk is always ready, and Go asks this way whether it is one
    struct epoll *ep = epf->priv;
    int64_t result = 0;
    struct entry *spare = NULL, *drop = NULL, **grown = NULL;
    int cap = 64;
    while (cap <= fd)
        cap *= 2;
    if (op == SYS_EPOLL_ADD)
    {
        spare = kmalloc(sizeof(*spare));
        *spare = (struct entry){ .ep = ep, .fd = fd, .sock = socket_number(target), .file = target, .events = events, .data = data };
        if (cap > __atomic_load_n(&ep->cap, __ATOMIC_ACQUIRE))
        {
            grown = kmalloc(cap * sizeof(*grown));
            memset(grown, 0, cap * sizeof(*grown));
        }
    }
    uint64_t flags = spin_lock_irqsave(&lock);
    if (grown != NULL && cap > ep->cap)
    {
        if (ep->cap > 0)
            memcpy(grown, ep->by_fd, ep->cap * sizeof(*grown));
        struct entry **old = ep->by_fd;
        ep->by_fd = grown;
        ep->cap = cap;
        grown = old;
    }
    struct entry *e = fd < ep->cap ? ep->by_fd[fd] : NULL;
    if (op == SYS_EPOLL_ADD)
    {
        if (e != NULL && e->file == target)
            result = -EEXIST;
        else
        {
            if (e != NULL) // the number was closed and given to another file, while the old one is still open elsewhere
                unlink_entry(e);
            drop = e;
            e = spare;
            spare = NULL;
            ep->by_fd[fd] = e;
            ep->nothers += e->sock < 0;
            edges += e->sock < 0 && (events & EDGE);
            insert(e, e->sock < 0 ? &ep->others : &by_socket[e->sock % SOCKET_LISTS]);
        }
    }
    else if (e == NULL || e->file != target)
        result = -ENOENT;
    else if (op == SYS_EPOLL_MOD)
    {
        edges += e->sock < 0 ? (int)!!(events & EDGE) - (int)!!(e->events & EDGE) : 0;
        e->events = events, e->data = data;
        e->told = 0;
    }
    else // SYS_EPOLL_DEL
        unlink_entry(e), drop = e;
    bool tell = result == 0 && op != SYS_EPOLL_DEL;
    if (tell && e->sock >= 0 && !e->queued)
        enqueue(e); // it may be ready already
    if (tell && ep->waiters > 0)
        poll_notify_key(ep);
    spin_unlock_irqrestore(&lock, flags);
    kfree(spare);
    kfree(drop);
    kfree(grown);
    return result;
}

int64_t epoll_poll(struct file *epf, struct sys_epoll_event *out, uint32_t max, int64_t timeout_ms)
{
    if (!is_epoll(epf) || max == 0)
        return -EINVAL;
    struct epoll *ep = epf->priv;
    uint64_t deadline = timeout_ms < 0 ? UINT64_MAX : timer_ns() + (uint64_t)timeout_ms * 1000000;
    int64_t result = 0;
    struct poller me;
    poll_begin(&me, 1, ep);
    __atomic_add_fetch(&ep->waiters, 1, __ATOMIC_ACQ_REL);
    for (;;)
    {
        result = take_others(ep, out, max); // first, so busy connections do not keep a pipe waiting
        result += take_sockets(ep, out + result, max - (uint32_t)result);
        uint64_t now = timer_ns();
        if (result > 0 || now >= deadline)
            break;
        if (signal_pending())
        {
            result = -EINTR;
            break;
        }
        poll_sleep(&me, deadline - now >= 100000000ULL ? now + 100000000ULL : deadline);
    }
    __atomic_sub_fetch(&ep->waiters, 1, __ATOMIC_ACQ_REL);
    poll_end(&me);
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
