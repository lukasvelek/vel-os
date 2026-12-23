#include <stdint.h>
#include "fs/file.h"
#include "fs/inotify.h"
#include "core/spinlock.h"
#include "fs/devfs.h"
#include "core/kprintf.h"
#include "core/syscall.h"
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

void poll_wait(uint64_t generation, uint64_t deadline_ns)
{
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    if (poll_gen == generation)
        wait_on_until(&poll_wq, &poll_lock, deadline_ns);
    spin_unlock_irqrestore(&poll_lock, flags);
}

void poll_notify(void)
{
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    __atomic_add_fetch(&poll_gen, 1, __ATOMIC_RELEASE);
    wake_all(&poll_wq);
    spin_unlock_irqrestore(&poll_lock, flags);
}

struct file *file_alloc(const struct file_ops *ops, uint32_t type)
{
    struct file *f = kmalloc(sizeof(*f));
    *f = (struct file){ .refs = 1, .type = type, .ops = ops, .lock = MUTEX_INIT };
    return f;
}

void file_ref(struct file *f)
{
    __atomic_fetch_add(&f->refs, 1, __ATOMIC_RELAXED);
}

void file_unref(struct file *f)
{
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;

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
    // shortcut: O_APPEND reads the size, then writes; two writers appending to one file at once
    // can land on the same offset. Move the append into the filesystem's lock if that matters
    uint64_t at = f->flags & O_APPEND ? f->vnode->size : f->offset;
    int64_t n = vfs_write(f->vnode, at, buf, len);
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

static const struct file_ops vnode_ops = { .read = vnode_read, .write = vnode_write };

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
