#include <stdint.h>
#include <stdbool.h>
#include "fs/pipe.h"
#include "fs/file.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/syscall.h"
#include "core/syscall_impl.h"
#include "mm/heap.h"

// Linux's sizes, which its programs count on: two that write to each other before they read hang with less (GStreamer's
// plugin scanner). Most pipes never hold much, so the buffer starts small.
#define PIPE_ATOMIC 4096 // PIPE_BUF: a write of up to this isn't mixed with others
#define PIPE_MAX 65536

struct pipe {
    spinlock_t lock;        // guards everything below
    uint64_t head, tail;    // bytes written and read so far; head - tail are buffered
    uint32_t readers, writers; // open ends
    struct waitq readable, writable;
    uint32_t size;          // of buf: PIPE_ATOMIC, or PIPE_MAX once more was written than that holds
    char *buf;
};

static int64_t pipe_read(struct file *f, void *buf, uint64_t len)
{
    struct pipe *p = f->priv;
    char *dst = buf;

    if (len == 0)
        return 0;

    uint64_t flags = spin_lock_irqsave(&p->lock);

    while (p->head == p->tail)
    {
        if (p->writers == 0)
        {
            spin_unlock_irqrestore(&p->lock, flags);
            return 0; // end of file: nobody can write any more
        }
        if (f->flags & O_NONBLOCK)
        {
            spin_unlock_irqrestore(&p->lock, flags);
            return -EAGAIN;
        }
        if (signal_pending())
        {
            spin_unlock_irqrestore(&p->lock, flags);
            return -EINTR;
        }
        wait_on(&p->readable, &p->lock);
    }

    uint64_t n = 0;
    while (n < len && p->tail != p->head)
        dst[n++] = p->buf[p->tail++ % p->size];

    wake_all(&p->writable);
    spin_unlock_irqrestore(&p->lock, flags);
    poll_notify();
    return n;
}

// p's lock held
static void grow(struct pipe *p)
{
    char *buf = kmalloc(PIPE_MAX);
    if (buf == NULL)
        return; // the small one does
    for (uint64_t i = p->tail; i != p->head; i++)
        buf[i % PIPE_MAX] = p->buf[i % p->size];
    kfree(p->buf);
    p->buf = buf;
    p->size = PIPE_MAX;
}

// Writes everything, waiting for room as needed. Returns early only on a signal, when the
// last reader is gone (then the writer also gets SIGPIPE), or with O_NONBLOCK when it is full
// (what fitted, or -EAGAIN). Reads with O_NONBLOCK give -EAGAIN instead of waiting.
static int64_t pipe_write(struct file *f, const void *buf, uint64_t len)
{
    struct pipe *p = f->priv;
    const char *src = buf;
    uint64_t n = 0;
    int64_t err = 0;

    uint64_t flags = spin_lock_irqsave(&p->lock);

    while (n < len)
    {
        if (p->readers == 0)
        {
            err = -EPIPE;
            break;
        }
        if (p->size < PIPE_MAX && p->size - (p->head - p->tail) < len - n)
            grow(p);
        // a short write goes in whole, or waits
        bool whole = n == 0 && len <= PIPE_ATOMIC && p->size - (p->head - p->tail) < len;
        if (p->head - p->tail == p->size || whole)
        {
            if (f->flags & O_NONBLOCK)
            {
                err = -EAGAIN;
                break;
            }
            if (signal_pending())
            {
                err = -EINTR;
                break;
            }
            wait_on(&p->writable, &p->lock);
            continue;
        }

        while (n < len && p->head - p->tail < p->size)
            p->buf[p->head++ % p->size] = src[n++];
        wake_all(&p->readable);
    }

    spin_unlock_irqrestore(&p->lock, flags);
    if (n > 0)
        poll_notify();

    if (err == -EPIPE)
        process_kill(thread_current_process()->pid, SIGPIPE);
    return n > 0 ? (int64_t)n : err;
}

static void pipe_close(struct file *f)
{
    struct pipe *p = f->priv;
    bool is_reader = f->type == SYS_STAT_PIPE_READ;

    uint64_t flags = spin_lock_irqsave(&p->lock);
    if (is_reader)
        p->readers--;
    else
        p->writers--;
    bool last = p->readers == 0 && p->writers == 0;

    // the other side may be waiting for exactly this: end of file, or no readers left
    wake_all(&p->readable);
    wake_all(&p->writable);
    spin_unlock_irqrestore(&p->lock, flags);
    poll_notify();

    if (last)
    {
        kfree(p->buf);
        kfree(p);
    }
}

static int16_t pipe_poll(struct file *f, int16_t events)
{
    struct pipe *p = f->priv;
    int16_t r = 0;
    uint64_t flags = spin_lock_irqsave(&p->lock);
    if (f->type == SYS_STAT_PIPE_READ)
        r = (p->head != p->tail || p->writers == 0 ? events & SYS_POLLIN : 0) | (p->writers == 0 ? SYS_POLLHUP : 0);
    else
        r = (PIPE_MAX - (p->head - p->tail) >= PIPE_ATOMIC || p->readers == 0 ? events & SYS_POLLOUT : 0) | (p->readers == 0 ? SYS_POLLERR : 0);
    spin_unlock_irqrestore(&p->lock, flags);
    return r;
}

static int64_t pipe_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    struct pipe *p = f->priv;
    if (request != SYS_FIONREAD)
        return -ENOTTY;
    uint64_t flags = spin_lock_irqsave(&p->lock);
    int32_t n = (int32_t)(p->head - p->tail);
    spin_unlock_irqrestore(&p->lock, flags);
    return copy_to_user(arg, &n, sizeof(n)) < 0 ? -EFAULT : 0;
}

static int64_t wrong_end(struct file *f, const void *buf, uint64_t len)
{
    (void)f, (void)buf, (void)len;
    return -EBADF;
}

static int64_t wrong_end_read(struct file *f, void *buf, uint64_t len)
{
    (void)f, (void)buf, (void)len;
    return -EBADF;
}

static const struct file_ops read_end_ops = { .read = pipe_read, .write = wrong_end, .close = pipe_close, .poll = pipe_poll, .ioctl = pipe_ioctl };
static const struct file_ops write_end_ops = { .read = wrong_end_read, .write = pipe_write, .close = pipe_close, .poll = pipe_poll, .ioctl = pipe_ioctl };

void pipe_create(struct file **read_end, struct file **write_end)
{
    struct pipe *p = kmalloc(sizeof(*p));
    *p = (struct pipe){ .lock = SPINLOCK_INIT, .readers = 1, .writers = 1, .size = PIPE_ATOMIC, .buf = kmalloc(PIPE_ATOMIC),
                        .readable = WAITQ_INIT, .writable = WAITQ_INIT };

    *read_end = file_alloc(&read_end_ops, SYS_STAT_PIPE_READ);
    *write_end = file_alloc(&write_end_ops, SYS_STAT_PIPE_WRITE);
    (*read_end)->priv = p;
    (*write_end)->priv = p;
}
