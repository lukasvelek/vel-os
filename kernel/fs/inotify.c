#include <stdint.h>
#include <stdbool.h>
#include "fs/inotify.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "core/spinlock.h"
#include "core/process.h"
#include "core/syscall.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "mm/heap.h"

// inotify (M50a's, pulled forward for search and app bundles): a file whose reads return Linux's struct
// inotify_event records for the files and directories it watches. A watch names a file by its canonical path; the VFS
// reports changes by path (inotify_path), which tells both the parent directory (with the name) and the file itself,
// so a write nobody watches costs a string compare per watch, never a lookup.
// shortcut: no IN_DELETE_SELF, IN_MOVE_SELF or IN_UNMOUNT, a changed mmap'd page or a truncate is not reported, and
// a watch follows its path, not the file (a watched directory renamed away is not followed); by inode if that matters

#define QUEUE_BYTES 16384

struct inotify {
    spinlock_t lock;
    uint8_t buf[QUEUE_BYTES];
    uint32_t used;
    int next_wd;
    bool overflowed; // IN_Q_OVERFLOW is queued once until the reader catches up
};

struct watch {
    struct inotify *in;
    int wd;
    char *path; // canonical, kmalloc'd
    uint32_t mask;
    struct watch *next;
};

static spinlock_t watches_lock = SPINLOCK_INIT;
static struct watch *watches;
static uint32_t nwatches; // the VFS's hooks return at once while this is 0

struct event_head { int32_t wd; uint32_t mask, cookie, len; };

// in->lock held
static void queue(struct inotify *in, int wd, uint32_t mask, uint32_t cookie, const char *name, size_t len)
{
    uint32_t padded = len ? (uint32_t)((len + 1 + 15) & ~(size_t)15) : 0; // NUL-terminated, to 16 bytes as Linux
    if (in->used + sizeof(struct event_head) + padded > QUEUE_BYTES)
    {
        if (!in->overflowed && in->used + sizeof(struct event_head) <= QUEUE_BYTES)
        {
            struct event_head h = { -1, IN_Q_OVERFLOW, 0, 0 };
            memcpy(in->buf + in->used, &h, sizeof(h));
            in->used += sizeof(h);
        }
        in->overflowed = true;
        return;
    }
    struct event_head h = { wd, mask, cookie, padded };
    memcpy(in->buf + in->used, &h, sizeof(h));
    memset(in->buf + in->used + sizeof(h), 0, padded);
    if (len)
        memcpy(in->buf + in->used + sizeof(h), name, len);
    in->used += sizeof(h) + padded;
}

// whether a watch wants mask on path
static bool watched(const char *path, uint32_t mask)
{
    bool any = false;
    uint64_t flags = spin_lock_irqsave(&watches_lock);
    for (struct watch *w = watches; w != NULL && !any; w = w->next)
        any = (w->mask & mask & IN_ALL_EVENTS) && strcmp(w->path, path) == 0;
    spin_unlock_irqrestore(&watches_lock, flags);
    return any;
}

static void notify(const char *path, uint32_t mask, uint32_t cookie, const char *name, size_t len)
{
    bool any = false;
    uint64_t flags = spin_lock_irqsave(&watches_lock);
    for (struct watch *w = watches; w != NULL; w = w->next)
        if ((w->mask & mask & IN_ALL_EVENTS) && strcmp(w->path, path) == 0)
        {
            spin_lock(&w->in->lock);
            queue(w->in, w->wd, mask & (IN_ALL_EVENTS | IN_ISDIR), cookie, name, len);
            spin_unlock(&w->in->lock);
            any = true;
        }
    spin_unlock_irqrestore(&watches_lock, flags);
    if (any)
        poll_notify();
}

void inotify_path(const char *path, uint32_t mask, uint32_t cookie)
{
    if (__atomic_load_n(&nwatches, __ATOMIC_RELAXED) == 0)
        return;
    const char *slash = strrchr(path, '/');
    if (slash == NULL || slash[1] == '\0')
        return;
    char parent[VFS_PATH_MAX];
    size_t plen = slash == path ? 1 : (size_t)(slash - path);
    memcpy(parent, path, plen);
    parent[plen] = '\0';
    bool dir_wants = watched(parent, mask), self_wants = watched(path, mask);
    if (!dir_wants && !self_wants)
        return;
    struct vnode *node = vfs_lookup_link(path); // not there after a delete or a move away
    if (node != NULL)
    {
        if (node->type == VFS_DIR)
            mask |= IN_ISDIR;
        vfs_put(node);
    }
    if (dir_wants)
        notify(parent, mask, cookie, slash + 1, strlen(slash + 1));
    if (self_wants)
        notify(path, mask, cookie, NULL, 0);
}

uint32_t inotify_cookie(void)
{
    static uint32_t next = 1;
    return __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED);
}

// ---- the file ----

static int64_t inotify_read(struct file *f, void *buf, uint64_t len)
{
    struct inotify *in = f->priv;
    uint8_t *chunk = kmalloc(len < QUEUE_BYTES ? len + 1 : QUEUE_BYTES); // the user's buffer may fault: not under the lock
    int64_t r = chunk == NULL ? -ENOMEM : 0;
    while (r == 0)
    {
        uint64_t generation = poll_generation();
        uint64_t flags = spin_lock_irqsave(&in->lock);
        uint32_t take = 0;
        while (take < in->used)
        {
            struct event_head h;
            memcpy(&h, in->buf + take, sizeof(h));
            if (take + sizeof(h) + h.len > len)
                break;
            take += sizeof(h) + h.len;
        }
        if (in->used > 0 && take == 0)
            r = -EINVAL; // as Linux: the buffer cannot hold the next event
        else if (take > 0)
        {
            memcpy(chunk, in->buf, take);
            memmove(in->buf, in->buf + take, in->used - take);
            in->used -= take;
            if (in->used == 0)
                in->overflowed = false;
            r = take;
        }
        spin_unlock_irqrestore(&in->lock, flags);
        if (r == 0 && (f->flags & SYS_SOCK_NONBLOCK))
            r = -EAGAIN;
        else if (r == 0 && signal_pending())
            r = -EINTR;
        else if (r == 0)
            poll_wait(generation, timer_ns() + 100000000ULL);
    }
    if (r > 0)
        memcpy(buf, chunk, (size_t)r);
    kfree(chunk);
    return r;
}

static int16_t inotify_poll(struct file *f, int16_t events)
{
    struct inotify *in = f->priv;
    uint64_t flags = spin_lock_irqsave(&in->lock);
    bool ready = in->used > 0;
    spin_unlock_irqrestore(&in->lock, flags);
    return ready ? events & SYS_POLLIN : 0;
}

static void inotify_close(struct file *f)
{
    struct inotify *in = f->priv;
    uint64_t flags = spin_lock_irqsave(&watches_lock);
    for (struct watch **link = &watches; *link != NULL;)
    {
        struct watch *w = *link;
        if (w->in == in)
        {
            *link = w->next;
            kfree(w->path);
            kfree(w);
            nwatches--;
        }
        else
            link = &w->next;
    }
    spin_unlock_irqrestore(&watches_lock, flags);
    kfree(in);
}

static const struct file_ops inotify_ops = { .read = inotify_read, .close = inotify_close, .poll = inotify_poll };

struct file *inotify_new(bool nonblock)
{
    struct inotify *in = kmalloc(sizeof(*in));
    memset(in, 0, sizeof(*in));
    in->lock = (spinlock_t)SPINLOCK_INIT;
    in->next_wd = 1;
    struct file *f = file_alloc(&inotify_ops, SYS_STAT_INOTIFY);
    f->priv = in;
    f->flags |= nonblock ? SYS_SOCK_NONBLOCK : 0;
    return f;
}

// the watch descriptor for path (the same one again if the file is watched already: the mask is replaced, or added
// to with IN_MASK_ADD); -EINVAL if f is not an inotify file, -EACCES without read permission
int64_t inotify_add(struct file *f, const char *path, uint32_t mask)
{
    if (f->ops != &inotify_ops)
        return -EINVAL;
    if ((mask & IN_ALL_EVENTS) == 0)
        return -EINVAL;
    struct vnode *v = mask & IN_DONT_FOLLOW ? vfs_lookup_link(path) : vfs_lookup(path);
    if (v == NULL)
        return -ENOENT;
    if ((mask & IN_ONLYDIR) && v->type != VFS_DIR)
    {
        vfs_put(v);
        return -ENOTDIR;
    }
    if (!vfs_permitted(v, VFS_R))
    {
        vfs_put(v);
        return -EACCES;
    }
    vfs_put(v);
    struct inotify *in = f->priv;
    struct watch *fresh = kmalloc(sizeof(*fresh));
    char *copy = kmalloc(strlen(path) + 1);
    memcpy(copy, path, strlen(path) + 1);
    int64_t wd = -1;
    uint64_t flags = spin_lock_irqsave(&watches_lock);
    for (struct watch *w = watches; w != NULL; w = w->next)
        if (w->in == in && strcmp(w->path, path) == 0)
        {
            w->mask = (mask & IN_MASK_ADD ? w->mask : 0) | (mask & IN_ALL_EVENTS);
            wd = w->wd;
        }
    if (wd < 0)
    {
        *fresh = (struct watch){ .in = in, .wd = in->next_wd++, .path = copy, .mask = mask & IN_ALL_EVENTS, .next = watches };
        watches = fresh;
        nwatches++;
        wd = fresh->wd;
        fresh = NULL;
        copy = NULL;
    }
    spin_unlock_irqrestore(&watches_lock, flags);
    kfree(fresh);
    kfree(copy);
    return wd;
}

int64_t inotify_rm(struct file *f, int wd)
{
    if (f->ops != &inotify_ops)
        return -EINVAL;
    struct inotify *in = f->priv;
    int64_t err = -EINVAL;
    uint64_t flags = spin_lock_irqsave(&watches_lock);
    for (struct watch **link = &watches; *link != NULL; link = &(*link)->next)
        if ((*link)->in == in && (*link)->wd == wd)
        {
            struct watch *w = *link;
            *link = w->next;
            kfree(w->path);
            kfree(w);
            nwatches--;
            spin_lock(&in->lock);
            queue(in, wd, IN_IGNORED, 0, NULL, 0);
            spin_unlock(&in->lock);
            err = 0;
            break;
        }
    spin_unlock_irqrestore(&watches_lock, flags);
    if (err == 0)
        poll_notify();
    return err;
}
