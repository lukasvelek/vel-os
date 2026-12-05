#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "drivers/pty.h"
#include "drivers/tty.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/uspace.h"

#define PTY_MAX  64
#define OUT_SIZE 4096 // the slave's output the master hasn't read

struct pty {
    struct tty tty;             // first: a struct tty * of a pty is its struct pty *
    struct vnode vn;            // /dev/pts/N
    uint32_t index;
    // guarded by tty.lock:
    char out[OUT_SIZE];
    uint64_t out_head, out_tail;
    struct waitq master_readers, writers;
    bool master_open;           // also read under ptys_lock: a slave can't be looked up without it
    bool locked;                // until unlockpt
    bool slave_opened;
    uint32_t slaves_open;
};

static spinlock_t ptys_lock = SPINLOCK_INIT; // the table and the slave vnodes' refs
static struct pty *ptys[PTY_MAX];
static uint32_t dev_no;

// output (the slave's writes, echo) to the master, with tty.lock held, through OPOST/ONLCR;
// returns the input bytes taken (all of them unless the buffer filled)
static uint64_t out_put(struct pty *p, const char *s, uint64_t len)
{
    const struct sys_termios *tm = &p->tty.termios;
    bool crlf = (tm->oflag & SYS_OPOST) && (tm->oflag & SYS_ONLCR);
    uint64_t i = 0;
    for (; i < len; i++)
    {
        uint64_t room = OUT_SIZE - (p->out_head - p->out_tail);
        if (s[i] == '\n' && crlf)
        {
            if (room < 2)
                break;
            p->out[p->out_head++ % OUT_SIZE] = '\r';
        }
        else if (room < 1)
            break;
        p->out[p->out_head++ % OUT_SIZE] = s[i];
    }
    if (i > 0)
        wake_all(&p->master_readers);
    return i;
}

static void pty_echo(struct tty *t, const char *s, uint64_t len)
{
    out_put((struct pty *)t, s, len); // shortcut: echo that doesn't fit is dropped
}

static void pty_release(struct tty *t)
{
    struct pty *p = (struct pty *)t;
    uint64_t flags = spin_lock_irqsave(&ptys_lock);
    ptys[p->index] = NULL;
    spin_unlock_irqrestore(&ptys_lock, flags);
    kfree(p);
}

// ---- the master ----

static int64_t master_read(struct file *f, void *buf, uint64_t len)
{
    struct pty *p = f->priv;
    char chunk[512];
    if (len > sizeof(chunk))
        len = sizeof(chunk);
    uint64_t flags = spin_lock_irqsave(&p->tty.lock);
    while (p->out_head == p->out_tail)
    {
        if (p->slave_opened && p->slaves_open == 0)
        {
            spin_unlock_irqrestore(&p->tty.lock, flags);
            return -EIO; // as on Linux: every slave fd is closed
        }
        if (f->flags & O_NONBLOCK)
        {
            spin_unlock_irqrestore(&p->tty.lock, flags);
            return -EAGAIN;
        }
        if (signal_pending())
        {
            spin_unlock_irqrestore(&p->tty.lock, flags);
            return -EINTR;
        }
        wait_on(&p->master_readers, &p->tty.lock);
    }
    uint64_t n = 0;
    while (n < len && p->out_tail != p->out_head)
        chunk[n++] = p->out[p->out_tail++ % OUT_SIZE];
    wake_all(&p->writers);
    spin_unlock_irqrestore(&p->tty.lock, flags);
    poll_notify();
    memcpy(buf, chunk, n);
    return (int64_t)n;
}

// what the master writes is typed on the slave
static int64_t master_write(struct file *f, const void *buf, uint64_t len)
{
    struct pty *p = f->priv;
    char chunk[256];
    for (uint64_t done = 0; done < len; )
    {
        uint64_t n = len - done < sizeof(chunk) ? len - done : sizeof(chunk);
        memcpy(chunk, (const char *)buf + done, n);
        tty_input(&p->tty, chunk, n); // shortcut: input that doesn't fit the slave's ring is dropped
        done += n;
    }
    return (int64_t)len;
}

static int16_t master_poll(struct file *f, int16_t events)
{
    struct pty *p = f->priv;
    uint64_t flags = spin_lock_irqsave(&p->tty.lock);
    bool in = p->out_head != p->out_tail;
    bool hup = p->slave_opened && p->slaves_open == 0;
    spin_unlock_irqrestore(&p->tty.lock, flags);
    return (int16_t)((in ? events & SYS_POLLIN : 0) | (events & SYS_POLLOUT) | (hup ? SYS_POLLHUP : 0));
}

static int64_t master_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    struct pty *p = f->priv;
    if (request == SYS_TIOCGPTN)
    {
        if (!user_writable(arg, sizeof(uint32_t)))
            return -EFAULT;
        memcpy((void *)arg, &p->index, sizeof(uint32_t));
        return 0;
    }
    if (request == SYS_TIOCSPTLCK)
    {
        if (!user_readable(arg, sizeof(int32_t)))
            return -EFAULT;
        int32_t lock;
        memcpy(&lock, (const void *)arg, sizeof(lock));
        uint64_t flags = spin_lock_irqsave(&p->tty.lock);
        p->locked = lock != 0;
        spin_unlock_irqrestore(&p->tty.lock, flags);
        return 0;
    }
    if (request == SYS_TIOCSCTTY || request == SYS_TIOCNOTTY || request == SYS_TIOCSPGRP)
        return -ENOTTY; // the slave's business
    return tty_ioctl(&p->tty, request, arg);
}

static void master_close(struct file *f)
{
    struct pty *p = f->priv;
    uint64_t flags = spin_lock_irqsave(&ptys_lock);
    p->master_open = false; // no new lookups of /dev/pts/N
    spin_unlock_irqrestore(&ptys_lock, flags);
    flags = spin_lock_irqsave(&p->tty.lock);
    wake_all(&p->writers);
    spin_unlock_irqrestore(&p->tty.lock, flags);
    tty_hangup(&p->tty);
    tty_put(&p->tty);
}

static const struct file_ops master_ops = { .read = master_read, .write = master_write, .close = master_close,
                                            .poll = master_poll, .ioctl = master_ioctl };

// ---- the slave ----

static int64_t slave_read(struct file *f, void *buf, uint64_t len)
{
    struct pty *p = f->priv;
    return tty_read(&p->tty, buf, len, f->flags & O_NONBLOCK);
}

static int64_t slave_write(struct file *f, const void *buf, uint64_t len)
{
    struct pty *p = f->priv;
    char chunk[256];
    uint64_t done = 0;
    while (done < len)
    {
        uint64_t n = len - done < sizeof(chunk) ? len - done : sizeof(chunk);
        memcpy(chunk, (const char *)buf + done, n);
        uint64_t flags = spin_lock_irqsave(&p->tty.lock);
        uint64_t taken = 0;
        while (taken < n)
        {
            if (!p->master_open)
            {
                spin_unlock_irqrestore(&p->tty.lock, flags);
                return done + taken > 0 ? (int64_t)(done + taken) : -EIO;
            }
            taken += out_put(p, chunk + taken, n - taken);
            if (taken == n)
                break;
            if (f->flags & O_NONBLOCK || signal_pending())
            {
                spin_unlock_irqrestore(&p->tty.lock, flags);
                done += taken;
                return done > 0 ? (int64_t)done : (f->flags & O_NONBLOCK) ? -EAGAIN : -EINTR;
            }
            wait_on(&p->writers, &p->tty.lock);
        }
        spin_unlock_irqrestore(&p->tty.lock, flags);
        poll_notify();
        done += n;
    }
    return (int64_t)len;
}

static int16_t slave_poll(struct file *f, int16_t events)
{
    struct pty *p = f->priv;
    uint64_t flags = spin_lock_irqsave(&p->tty.lock);
    bool room = OUT_SIZE - (p->out_head - p->out_tail) >= 2;
    spin_unlock_irqrestore(&p->tty.lock, flags);
    return (int16_t)(tty_poll(&p->tty, events) | (room ? events & SYS_POLLOUT : 0));
}

static int64_t slave_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    struct pty *p = f->priv;
    if (request == SYS_TIOCGPTN) // Linux refuses it on the slave; VEL OS's ttyname() asks
        return master_ioctl(f, request, arg);
    return tty_ioctl(&p->tty, request, arg);
}

static void slave_close(struct file *f)
{
    struct pty *p = f->priv;
    uint64_t flags = spin_lock_irqsave(&p->tty.lock);
    p->slaves_open--;
    wake_all(&p->master_readers); // the last one: the master reads -EIO
    spin_unlock_irqrestore(&p->tty.lock, flags);
    poll_notify();
    tty_put(&p->tty);
}

static const struct file_ops slave_ops = { .read = slave_read, .write = slave_write, .close = slave_close,
                                           .poll = slave_poll, .ioctl = slave_ioctl };

// ---- /dev/ptmx, /dev/pts ----

struct file *pty_open_master(int64_t *err)
{
    struct pty *p = kmalloc(sizeof(*p));
    tty_init(&p->tty, pty_echo);
    p->tty.release = pty_release;
    p->master_readers = (struct waitq)WAITQ_INIT;
    p->writers = (struct waitq)WAITQ_INIT;
    p->out_head = p->out_tail = 0;
    p->locked = true;
    p->slave_opened = false;
    p->slaves_open = 0;
    p->master_open = true;

    const struct cred *c = current_cred();
    uint64_t flags = spin_lock_irqsave(&ptys_lock);
    uint32_t i = 0;
    while (i < PTY_MAX && ptys[i] != NULL)
        i++;
    if (i == PTY_MAX)
    {
        spin_unlock_irqrestore(&ptys_lock, flags);
        kfree(p);
        *err = -ENOSPC;
        return NULL;
    }
    p->index = i;
    // the opener owns the slave, as grantpt would make it on Linux
    p->vn = (struct vnode){ .type = VFS_DEV, .mode = 0620, .uid = c->euid, .gid = c->egid, .dev = dev_no,
                            .ino = 1000 + i, .nlink = 1 };
    ptys[i] = p;
    spin_unlock_irqrestore(&ptys_lock, flags);

    struct file *f = file_alloc(&master_ops, SYS_STAT_CHR);
    f->priv = p; // the tty's first reference
    return f;
}

static int pts_setattr(struct vnode *node, uint32_t mode, uint32_t uid, uint32_t gid)
{
    node->mode = mode;
    node->uid = uid;
    node->gid = gid;
    return 0;
}

// the last reference to a /dev/pts/N vnode lets go of the pty
static void pts_put(struct vnode *v)
{
    struct pty *p = (struct pty *)((char *)v - offsetof(struct pty, vn));
    uint64_t flags = spin_lock_irqsave(&ptys_lock);
    bool last = --v->refs == 0;
    spin_unlock_irqrestore(&ptys_lock, flags);
    if (last)
        tty_put(&p->tty);
}

static const struct vnode_ops pts_ops = { .setattr = pts_setattr, .put = pts_put };

bool pty_is_slave(struct vnode *v)
{
    return v->ops == &pts_ops;
}

static struct file *open_slave(struct pty *p, uint64_t flags, int64_t *err)
{
    uint64_t irq = spin_lock_irqsave(&p->tty.lock);
    if (p->locked || !p->master_open)
    {
        spin_unlock_irqrestore(&p->tty.lock, irq);
        *err = -EIO;
        return NULL;
    }
    p->slaves_open++;
    p->slave_opened = true;
    spin_unlock_irqrestore(&p->tty.lock, irq);

    tty_ref(&p->tty);
    struct file *f = file_alloc(&slave_ops, SYS_STAT_TTY);
    f->priv = p;
    f->flags = flags & O_NONBLOCK;
    return f;
}

struct file *pty_open_slave(struct vnode *v, uint64_t flags, int64_t *err)
{
    struct pty *p = (struct pty *)((char *)v - offsetof(struct pty, vn));
    struct file *f = open_slave(p, flags, err);
    if (f == NULL)
        return NULL;
    f->vnode = v; // the lookup's reference, dropped at close
    if (!(flags & O_NOCTTY))
        tty_open_ctty(&p->tty);
    return f;
}

struct file *pty_open_tty(struct tty *t, uint64_t flags, int64_t *err)
{
    return open_slave((struct pty *)t, flags, err);
}

static struct vnode *pts_lookup(struct vnode *dir, const char *name, size_t len)
{
    (void)dir;
    uint32_t i = 0;
    if (len == 0 || len > 3)
        return NULL;
    for (size_t k = 0; k < len; k++)
    {
        if (name[k] < '0' || name[k] > '9')
            return NULL;
        i = i * 10 + (uint32_t)(name[k] - '0');
    }
    struct vnode *v = NULL;
    bool first = false;
    uint64_t flags = spin_lock_irqsave(&ptys_lock);
    if (i < PTY_MAX && ptys[i] != NULL && ptys[i]->master_open)
    {
        v = &ptys[i]->vn;
        v->ops = &pts_ops;
        first = v->refs++ == 0;
        if (first)
            tty_ref(&ptys[i]->tty); // the master holds one, so the pty can't go meanwhile
    }
    spin_unlock_irqrestore(&ptys_lock, flags);
    return v;
}

static int pts_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out)
{
    (void)dir;
    uint64_t flags = spin_lock_irqsave(&ptys_lock);
    uint64_t seen = 0;
    int r = -1;
    for (uint32_t i = 0; i < PTY_MAX; i++)
    {
        if (ptys[i] == NULL || !ptys[i]->master_open)
            continue;
        if (seen++ == index)
        {
            char digits[4];
            int n = 0;
            uint32_t v = i;
            do
                digits[n++] = (char)('0' + v % 10);
            while ((v /= 10) != 0);
            for (int k = 0; k < n; k++)
                out->name[k] = digits[n - 1 - k];
            out->name[n] = '\0';
            out->type = VFS_DEV;
            r = 0;
            break;
        }
    }
    spin_unlock_irqrestore(&ptys_lock, flags);
    return r;
}

static const struct vnode_ops dir_ops = { .lookup = pts_lookup, .readdir = pts_readdir };
static struct vnode dir = { .type = VFS_DIR, .ops = &dir_ops, .mode = 0755, .ino = 999, .nlink = 2 };

void pty_init(uint32_t devno)
{
    dev_no = devno;
    dir.dev = devno;
}

struct vnode *pty_dir(void)
{
    return &dir;
}
