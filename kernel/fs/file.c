#include <stdint.h>
#include "core/syscall_impl.h"
#include "fs/file.h"
#include "fs/epoll.h"
#include "fs/inotify.h"
#include "fs/rlock.h"
#include "core/spinlock.h"
#include "fs/devfs.h"
#include "core/kprintf.h"
#include "core/syscall.h"
#include "drivers/timer.h"
#include "core/process.h"
#include "drivers/tty.h"
#include "lib/string.h"
#include "mm/heap.h"

static spinlock_t poll_lock = SPINLOCK_INIT;
static struct waitq poll_wq = WAITQ_INIT;
static uint64_t poll_gen; // poll_notify calls so far

uint64_t poll_generation(void)
{
    return __atomic_load_n(&poll_gen, __ATOMIC_ACQUIRE);
}

struct timerfd {
    struct timerfd *next_timer; // every open one, under poll_lock like all of this
    uint64_t at, interval;      // at 0: off
    bool told;                  // that `at` has come, to who is sleeping in poll_wait
};
static struct timerfd *timers;

static struct poller *pollers; // under poll_lock

static void notify_locked(uint64_t mask)
{
    if (mask & 1)
    {
        __atomic_add_fetch(&poll_gen, 1, __ATOMIC_RELEASE);
        wake_all(&poll_wq);
    }
    for (struct poller *p = pollers; p != NULL; p = p->next)
        if ((p->mask & mask) && !p->told)
        {
            p->told = true;
            wake_all(&p->wq);
        }
}

void poll_notify_key(const void *key)
{
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    for (struct poller *p = pollers; p != NULL; p = p->next)
        if (p->key == key && !p->told)
        {
            p->told = true;
            wake_all(&p->wq);
        }
    spin_unlock_irqrestore(&poll_lock, flags);
}

void poll_begin(struct poller *p, uint64_t mask, const void *key)
{
    *p = (struct poller){ .mask = mask, .key = key, .wq = WAITQ_INIT };
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    p->next = pollers;
    p->at = &pollers;
    if (pollers != NULL)
        pollers->at = &p->next;
    pollers = p;
    spin_unlock_irqrestore(&poll_lock, flags);
}

void poll_end(struct poller *p)
{
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    *p->at = p->next;
    if (p->next != NULL)
        p->next->at = p->at;
    spin_unlock_irqrestore(&poll_lock, flags);
}

// when the next timer runs out; those that have are told to all sleepers, once
static uint64_t next_timer(void)
{
    uint64_t now = timers != NULL ? timer_ns() : 0, next = UINT64_MAX;
    for (struct timerfd *t = timers; t != NULL; t = t->next_timer)
        if (t->at > now && t->at < next)
            next = t->at;
        else if (t->at != 0 && t->at <= now && !t->told)
        {
            t->told = true;
            notify_locked(1);
        }
    return next;
}

void poll_wait(uint64_t generation, uint64_t deadline_ns)
{
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    uint64_t next = next_timer();
    if (poll_gen == generation)
        wait_on_until(&poll_wq, &poll_lock, next < deadline_ns ? next : deadline_ns);
    spin_unlock_irqrestore(&poll_lock, flags);
}

void poll_sleep(struct poller *p, uint64_t deadline_ns)
{
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    uint64_t next = next_timer();
    if (!p->told)
        wait_on_until(&p->wq, &poll_lock, next < deadline_ns ? next : deadline_ns);
    p->told = false;
    spin_unlock_irqrestore(&poll_lock, flags);
}

void poll_notify_mask(uint64_t mask)
{
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    notify_locked(mask);
    spin_unlock_irqrestore(&poll_lock, flags);
}

void poll_notify(void)
{
    poll_notify_mask(1);
}

static int64_t timerfd_read(struct file *f, void *buf, uint64_t len)
{
    struct timerfd *t = f->priv;
    if (len < 8)
        return -EINVAL;
    for (;;)
    {
        uint64_t generation = poll_generation(), flags = spin_lock_irqsave(&poll_lock), now = timer_ns(), n = 0;
        if (t->at != 0 && t->at <= now)
        {
            n = t->interval != 0 ? 1 + (now - t->at) / t->interval : 1;
            t->at = t->interval != 0 ? t->at + n * t->interval : 0;
            t->told = false;
        }
        spin_unlock_irqrestore(&poll_lock, flags);
        if (n > 0)
        {
            memcpy(buf, &n, 8);
            return 8;
        }
        if (f->flags & O_NONBLOCK)
            return -EAGAIN;
        if (signal_pending())
            return -EINTR;
        poll_wait(generation, timer_ns() + 100000000ULL);
    }
}

static int64_t timerfd_write(struct file *f, const void *buf, uint64_t len)
{
    (void)f, (void)buf, (void)len;
    return -EINVAL;
}

static int16_t timerfd_poll(struct file *f, int16_t events)
{
    struct timerfd *t = f->priv;
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    bool due = t->at != 0 && t->at <= timer_ns();
    spin_unlock_irqrestore(&poll_lock, flags);
    return due ? events & SYS_POLLIN : 0;
}

static void timerfd_close(struct file *f)
{
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    struct timerfd **p = &timers;
    while (*p != f->priv)
        p = &(*p)->next_timer;
    *p = (*p)->next_timer;
    spin_unlock_irqrestore(&poll_lock, flags);
    kfree(f->priv);
}

static const struct file_ops timerfd_ops = { .read = timerfd_read, .write = timerfd_write, .close = timerfd_close, .poll = timerfd_poll };

struct file *timerfd_new(void)
{
    struct timerfd *t = kmalloc(sizeof(*t));
    struct file *f = file_alloc(&timerfd_ops, SYS_STAT_EVENTFD);
    f->priv = t;
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    *t = (struct timerfd){ .next_timer = timers };
    timers = t;
    spin_unlock_irqrestore(&poll_lock, flags);
    return f;
}

bool is_timerfd(struct file *f)
{
    return f->ops == &timerfd_ops;
}

void timerfd_set(struct file *f, uint64_t next, uint64_t interval)
{
    struct timerfd *t = f->priv;
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    t->at = next;
    t->interval = interval;
    t->told = false;
    notify_locked(1); // sleepers look at the timers again
    spin_unlock_irqrestore(&poll_lock, flags);
}

void timerfd_get(struct file *f, uint64_t *left, uint64_t *interval)
{
    struct timerfd *t = f->priv;
    uint64_t flags = spin_lock_irqsave(&poll_lock), now = timer_ns();
    *interval = t->interval;
    *left = t->at == 0 ? 0 : t->at > now ? t->at - now : t->interval != 0 ? t->interval - (now - t->at) % t->interval : 0;
    spin_unlock_irqrestore(&poll_lock, flags);
}

struct file *file_alloc(const struct file_ops *ops, uint32_t type)
{
    struct file *f = kmalloc(sizeof(*f));
    *f = (struct file){ .refs = 1, .type = type, .ops = ops, .lock = MUTEX_INIT,
                        .flags = type == SYS_STAT_PIPE_READ ? O_RDONLY : type == SYS_STAT_PIPE_WRITE ? O_WRONLY : O_RDWR };
    return f;
}

void file_ref(struct file *f)
{
    __atomic_fetch_add(&f->refs, 1, __ATOMIC_RELAXED);
}

bool file_tryref(struct file *f)
{
    uint32_t n = __atomic_load_n(&f->refs, __ATOMIC_RELAXED);
    while (n != 0 && !__atomic_compare_exchange_n(&f->refs, &n, n + 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        ;
    return n != 0;
}

void file_unref(struct file *f)
{
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;

    if (__atomic_load_n(&f->watchers, __ATOMIC_ACQUIRE) != NULL)
        epoll_forget(f);
    if (f->flocked)
        rlock_release(0, 0, (int64_t)f, true);
    if (f->ops->close != NULL)
        f->ops->close(f);
    if (f->written && f->path != NULL) // inotify: a file written through this open is done
        inotify_path(f->path, IN_CLOSE_WRITE, 0);
    if (f->vnode != NULL)
        vfs_put(f->vnode);
    if (f->path != NULL)
        kfree(f->path);
    kfree(f);
}

// ---- files and directories in the vfs ----

static int64_t vnode_read(struct file *f, void *buf, uint64_t len)
{
    if ((f->flags & O_ACCMODE) == O_WRONLY)
        return -EBADF;

    mutex_lock(&f->lock);
    int64_t n = vfs_read(f->vnode, f->offset, buf, len);
    if (n > 0)
        f->offset += n;
    mutex_unlock(&f->lock);
    return n;
}

static int64_t vnode_write(struct file *f, const void *buf, uint64_t len)
{
    if ((f->flags & O_ACCMODE) == O_RDONLY)
        return -EBADF;

    mutex_lock(&f->lock);
    uint64_t at = f->offset;
    int64_t n = f->flags & O_APPEND ? vfs_append(f->vnode, buf, len, &at) : vfs_write(f->vnode, at, buf, len);
    if (n > 0)
        f->offset = at + n;
    mutex_unlock(&f->lock);
    if (n > 0 && f->path != NULL)
    {
        f->written = true;
        inotify_path(f->path, IN_MODIFY, 0);
    }
    return n;
}

// Linux's FS_IOC_FIEMAP (M59b): where the file is on the disk
static int64_t fiemap(struct vnode *v, uint64_t arg)
{
    struct { uint64_t start, length; uint32_t flags, mapped, room, reserved; } q;
    struct { uint64_t logical, physical, length, reserved[2]; uint32_t flags, more[3]; } e = { 0 };
    if (v->ops->extent == NULL)
        return -EOPNOTSUPP;
    if (copy_from_user(&q, arg, sizeof(q)) < 0)
        return -EFAULT;
    if (q.flags & ~1u) // FIEMAP_FLAG_SYNC: nothing waits for a place here
        return -EINVAL;
    uint64_t at = q.start, end = q.length > UINT64_MAX - at ? UINT64_MAX : at + q.length;
    struct vfs_extent x, next;
    int more = v->ops->extent(v, at, &x);
    q.mapped = 0;
    while (more > 0 && x.logical < end && (q.room == 0 || q.mapped < q.room))
    {
        while ((more = v->ops->extent(v, x.logical + x.length, &next)) > 0 && next.logical == x.logical + x.length && next.physical == x.physical + x.length)
            x.length += next.length;
        if (more < 0)
            break;
        e.logical = x.logical, e.physical = x.physical, e.length = x.length, e.flags = more == 0; // FIEMAP_EXTENT_LAST
        if (q.room != 0 && copy_to_user(arg + sizeof(q) + q.mapped * sizeof(e), &e, sizeof(e)) < 0)
            return -EFAULT;
        q.mapped++;
        x = next;
    }
    return more < 0 ? more : copy_to_user(arg, &q, sizeof(q));
}

static int64_t vnode_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    if (request == SYS_FIEMAP)
        return fiemap(f->vnode, arg);
    if (request != SYS_FITRIM)
        return -ENOTTY;
    uint64_t range[3]; // start, length, the shortest run worth it
    if (current_cred()->euid != 0 || thread_current_process()->own_root)
        return -EPERM;
    if (f->vnode->ops->trim == NULL)
        return -EOPNOTSUPP;
    if (copy_from_user(range, arg, sizeof(range)) < 0)
        return -EFAULT;
    int64_t n = f->vnode->ops->trim(f->vnode, range[0], range[1], range[2]);
    range[1] = n > 0 ? (uint64_t)n : 0;
    return n < 0 ? n : copy_to_user(arg, range, sizeof(range));
}

static const struct file_ops vnode_ops = { .read = vnode_read, .write = vnode_write, .ioctl = vnode_ioctl };

struct file *file_open(const char *path, uint64_t flags, uint32_t perm, int64_t *err)
{
    uint64_t mode = flags & O_ACCMODE;
    struct vnode *v = flags & O_NOFOLLOW ? vfs_lookup_link(path) : vfs_lookup(path);
    bool created = false;

    if (v != NULL && (flags & O_CREAT) && (flags & O_EXCL))
        *err = -EEXIST;
    else if (v == NULL && (flags & O_CREAT))
    {
        *err = vfs_create(path, VFS_FILE, perm, &v);
        created = *err == 0;
        if (*err == -EEXIST && !(flags & O_EXCL))
            v = vfs_lookup(path); // made by someone else in the meantime
        *err = v == NULL ? *err : 0;
    }
    else
        *err = v == NULL ? -ENOENT : 0;

    uint32_t want = mode == O_RDONLY ? VFS_R : mode == O_WRONLY ? VFS_W : VFS_R | VFS_W;
    if (*err == 0 && mode == O_ACCMODE)
        *err = -EINVAL;
    else if (*err == 0 && v->type == VFS_LINK) // only with O_NOFOLLOW
        *err = -ELOOP;
    else if (*err == 0 && !created && ((want & VFS_W) || (flags & O_TRUNC)) && !vfs_changeable(path))
        *err = -EROFS;
    else if (*err == 0 && !created && !vfs_permitted(v, want))
        *err = -EACCES; // a file this call made opens as asked, whatever its mode (POSIX)
    else if (*err == 0 && v->type == VFS_DIR && mode != O_RDONLY)
        *err = -EISDIR;
    else if (*err == 0 && v->type != VFS_DIR && (flags & O_DIRECTORY))
        *err = -ENOTDIR;
    else if (*err == 0 && v->type == VFS_SOCK)
        *err = -ENXIO; // as on Linux: a socket is reached with connect, not open
    else if (*err == 0 && v->type == VFS_FILE && (flags & O_TRUNC) && mode != O_RDONLY)
        *err = vfs_truncate(v, 0);

    if (*err < 0)
    {
        if (v != NULL)
            vfs_put(v);
        return NULL;
    }

    // shortcut: devices ignore the access mode (a read-only /dev/null can be written)
    if (v->type == VFS_DEV)
    {
        struct file *f = devfs_open(v, flags, err);
        if (f == NULL)
            vfs_put(v);
        return f;
    }

    return file_vnode(v, flags, path);
}

struct file *file_vnode(struct vnode *v, uint64_t flags, const char *path)
{
    struct file *f = file_alloc(&vnode_ops, v->type == VFS_DIR ? SYS_STAT_DIR : SYS_STAT_FILE);
    f->vnode = v;
    f->flags = flags & (O_ACCMODE | O_APPEND);
    // the path it was opened by: a directory's for the *at calls, a file's (M37f) for fchmod, fchown and futimens
    // shortcut: a file renamed while open keeps its old path here; an inode-based setattr when that matters
    f->path = kmalloc(strlen(path) + 1);
    memcpy(f->path, path, strlen(path) + 1);
    return f;
}

// ---- the console ----

static int64_t console_read(struct file *f, void *buf, uint64_t len)
{
    return tty_read(&console_tty, buf, len, f->flags & O_NONBLOCK);
}

static int64_t console_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    (void)f;
    return tty_ioctl(&console_tty, request, arg);
}

static int16_t console_poll(struct file *f, int16_t events)
{
    (void)f;
    return (int16_t)(tty_poll(&console_tty, events) | (events & SYS_POLLOUT));
}

static int64_t console_write(struct file *f, const void *buf, uint64_t len)
{
    (void)f;
    const char *src = buf;
    char chunk[129];

    for (uint64_t done = 0; done < len; )
    {
        uint64_t n = len - done < 128 ? len - done : 128;

        memcpy(chunk, src + done, n);
        chunk[n] = '\0';
        kprintf("%s", chunk); // shortcut: stops at a NUL byte in the data; fine for text

        done += n;
    }

    return len;
}

static const struct file_ops console_ops = { .read = console_read, .write = console_write, .poll = console_poll,
                                             .ioctl = console_ioctl };

struct file *console_open(void)
{
    return file_alloc(&console_ops, SYS_STAT_TTY);
}
