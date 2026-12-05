#include <stdint.h>
#include <stdbool.h>
#include "fs/pipe.h"
#include "fs/file.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/syscall.h"
#include "mm/heap.h"

#define PIPE_SIZE 4096

struct pipe {
    spinlock_t lock;        // guards everything below
    uint64_t head, tail;    // bytes written and read so far; head - tail are buffered
    uint32_t readers, writers; // open ends
    struct waitq readable, writable;
    char buf[PIPE_SIZE];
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
        dst[n++] = p->buf[p->tail++ % PIPE_SIZE];

    wake_all(&p->writable);
    spin_unlock_irqrestore(&p->lock, flags);
    poll_notify();
    return n;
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
        // like Linux's PIPE_BUF: a short non-blocking write goes in whole or not at all
        bool whole = n == 0 && len <= PIPE_SIZE && PIPE_SIZE - (p->head - p->tail) < len;
        if (p->head - p->tail == PIPE_SIZE || ((f->flags & O_NONBLOCK) && whole))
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

        while (n < len && p->head - p->tail < PIPE_SIZE)
            p->buf[p->head++ % PIPE_SIZE] = src[n++];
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
        kfree(p);
}

static int16_t pipe_poll(struct file *f, int16_t events)
{
    struct pipe *p = f->priv;
    int16_t r = 0;
    uint64_t flags = spin_lock_irqsave(&p->lock);
    if (f->type == SYS_STAT_PIPE_READ)
        r = (p->head != p->tail || p->writers == 0 ? events & SYS_POLLIN : 0) | (p->writers == 0 ? SYS_POLLHUP : 0);
    else
        r = (p->head - p->tail < PIPE_SIZE || p->readers == 0 ? events & SYS_POLLOUT : 0) | (p->readers == 0 ? SYS_POLLERR : 0);
    spin_unlock_irqrestore(&p->lock, flags);
    return r;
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

static const struct file_ops read_end_ops = { .read = pipe_read, .write = wrong_end, .close = pipe_close, .poll = pipe_poll };
static const struct file_ops write_end_ops = { .read = wrong_end_read, .write = pipe_write, .close = pipe_close, .poll = pipe_poll };

void pipe_create(struct file **read_end, struct file **write_end)
{
    struct pipe *p = kmalloc(sizeof(*p));
    *p = (struct pipe){ .lock = SPINLOCK_INIT, .readers = 1, .writers = 1,
                        .readable = WAITQ_INIT, .writable = WAITQ_INIT };

    *read_end = file_alloc(&read_end_ops, SYS_STAT_PIPE_READ);
    *write_end = file_alloc(&write_end_ops, SYS_STAT_PIPE_WRITE);
    (*read_end)->priv = p;
    (*write_end)->priv = p;
}
