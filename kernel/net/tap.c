// /dev/tap (M56, for M52's virtual machines): each open is a network cable with this machine on one end, as 10.77.N.1/24, and
// the program on the other. A read gives one Ethernet frame, a write sends one. What the other end sends elsewhere goes out
// through NAT (net/nat.h), as the program that opened it: the firewall's outbound rules for it hold.
#include "net/net.h"
#include "core/sched.h"
#include "core/process.h"
#include "core/syscall.h"
#include "fs/file.h"
#include "lib/string.h"
#include "mm/heap.h"

#define FRAMES 64 // each way; a full queue drops

struct queue { uint32_t head, tail; uint16_t len[FRAMES]; uint8_t data[FRAMES][NIC_FRAME_MAX]; };
struct tap {
    struct nic nic;         // first: the stack knows only this
    spinlock_t lock;
    struct waitq wq;
    bool closed;
    struct queue in, out;   // to the stack, to the program
};
static uint32_t used; // a bit per N - 1

static bool push(struct queue *q, const void *frame, size_t len) // lock held
{
    if (q->head - q->tail == FRAMES || len > NIC_FRAME_MAX)
        return false;
    memcpy(q->data[q->head % FRAMES], frame, len);
    q->len[q->head++ % FRAMES] = (uint16_t)len;
    return true;
}

static int tap_send(struct nic *n, const void *frame, size_t len)
{
    struct tap *t = (struct tap *)n;
    uint64_t flags = spin_lock_irqsave(&t->lock);
    bool ok = !t->closed && push(&t->out, frame, len);
    wake_all(&t->wq);
    spin_unlock_irqrestore(&t->lock, flags);
    poll_notify();
    return ok ? 0 : -ENOSPC;
}

static size_t tap_recv(struct nic *n, void *frame)
{
    struct tap *t = (struct tap *)n;
    uint64_t flags = spin_lock_irqsave(&t->lock);
    while (t->in.head == t->in.tail && !t->closed)
        wait_on(&t->wq, &t->lock);
    size_t len = NIC_GONE;
    if (!t->closed)
    {
        len = t->in.len[t->in.tail % FRAMES];
        memcpy(frame, t->in.data[t->in.tail++ % FRAMES], len);
        wake_all(&t->wq);
    }
    spin_unlock_irqrestore(&t->lock, flags);
    if (len != NIC_GONE)
        poll_notify();
    return len;
}

static void tap_release(struct nic *n)
{
    __atomic_fetch_and(&used, ~(1u << (n->tap - 1)), __ATOMIC_SEQ_CST);
    kfree(n);
}

static int64_t tap_read(struct file *f, void *buf, uint64_t len)
{
    struct tap *t = f->priv;
    uint8_t *frame = kmalloc(NIC_FRAME_MAX);
    int64_t r = 0;
    uint64_t flags = spin_lock_irqsave(&t->lock);
    while (r == 0)
    {
        if (t->out.head != t->out.tail)
        {
            r = t->out.len[t->out.tail % FRAMES];
            memcpy(frame, t->out.data[t->out.tail++ % FRAMES], (size_t)r);
        }
        else if (f->flags & O_NONBLOCK)
            r = -EAGAIN;
        else if (signal_pending())
            r = -EINTR;
        else
            wait_on(&t->wq, &t->lock);
    }
    spin_unlock_irqrestore(&t->lock, flags);
    if (r > 0)
    {
        r = (uint64_t)r < len ? r : (int64_t)len; // the rest of the frame is lost, as with a datagram
        memcpy(buf, frame, (size_t)r);
    }
    kfree(frame);
    return r;
}

static int64_t tap_write(struct file *f, const void *buf, uint64_t len)
{
    struct tap *t = f->priv;
    if (len < 14 || len > NIC_FRAME_MAX)
        return -EINVAL;
    uint8_t *frame = kmalloc(len);
    memcpy(frame, buf, len);
    int64_t r = 0;
    uint64_t flags = spin_lock_irqsave(&t->lock);
    while (r == 0)
    {
        if (push(&t->in, frame, len))
            r = (int64_t)len;
        else if (f->flags & O_NONBLOCK)
            r = -EAGAIN;
        else if (signal_pending())
            r = -EINTR;
        else
            wait_on(&t->wq, &t->lock);
    }
    wake_all(&t->wq);
    spin_unlock_irqrestore(&t->lock, flags);
    kfree(frame);
    return r;
}

static int16_t tap_poll(struct file *f, int16_t events)
{
    struct tap *t = f->priv;
    uint64_t flags = spin_lock_irqsave(&t->lock);
    int16_t r = (int16_t)((t->out.head != t->out.tail ? events & SYS_POLLIN : 0) | (t->in.head - t->in.tail < FRAMES ? events & SYS_POLLOUT : 0));
    spin_unlock_irqrestore(&t->lock, flags);
    return r;
}

static int64_t tap_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    (void)arg;
    return request == SYS_TAP_NET ? ((struct tap *)f->priv)->nic.tap : -ENOTTY;
}

static void tap_close(struct file *f)
{
    struct tap *t = f->priv;
    uint64_t flags = spin_lock_irqsave(&t->lock);
    t->closed = true; // its receive thread ends, and frees it
    wake_all(&t->wq);
    spin_unlock_irqrestore(&t->lock, flags);
}

static const struct file_ops tap_ops = { .read = tap_read, .write = tap_write, .close = tap_close, .poll = tap_poll, .ioctl = tap_ioctl };

struct file *tap_open(int64_t *err)
{
    if (thread_current_process()->no_net) // M38b: a sandbox without a network gets none here either
    {
        *err = -EPERM;
        return NULL;
    }
    int i = 0;
    for (; i < TAPS_MAX; i++)
        if (!(__atomic_fetch_or(&used, 1u << i, __ATOMIC_SEQ_CST) & 1u << i))
            break;
    if (i == TAPS_MAX)
    {
        *err = -ENOSPC;
        return NULL;
    }
    struct tap *t = kmalloc(sizeof(*t));
    memset(t, 0, sizeof(*t));
    t->lock = (spinlock_t)SPINLOCK_INIT;
    t->wq = (struct waitq)WAITQ_INIT;
    t->nic = (struct nic){ .driver = "tap", .mac = { 0x52, 0x56, 0x4C, 0, 0, (uint8_t)(i + 1) }, .send = tap_send, .recv = tap_recv,
                           .release = tap_release, .tap = i + 1, .uid = current_cred()->euid };
    strncpy(t->nic.exe, thread_current_process()->name, sizeof(t->nic.exe) - 1);
    net_register(&t->nic);
    struct file *f = file_alloc(&tap_ops, SYS_STAT_CHR);
    f->priv = t;
    return f;
}
