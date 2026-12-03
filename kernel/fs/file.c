#include <stdint.h>
#include "fs/file.h"
#include "fs/devfs.h"
#include "core/kprintf.h"
#include "core/syscall.h"
#include "drivers/tty.h"
#include "lib/string.h"
#include "mm/heap.h"

struct file *file_alloc(const struct file_ops *ops, uint32_t type)
{
    struct file *f = kmalloc(sizeof(*f));
    *f = (struct file){ .refs = 1, .type = type, .ops = ops };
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
    kfree(f);
}

// ---- files and directories in the vfs ----

static int64_t vnode_read(struct file *f, void *buf, uint64_t len)
{
    if (f->vnode->type == VFS_DIR)
        return -EISDIR;

    int64_t n = vfs_read(f->vnode, f->offset, buf, len);
    if (n > 0)
        f->offset += n;
    return n < 0 ? -EIO : n;
}

static int64_t vnode_write(struct file *f, const void *buf, uint64_t len)
{
    (void)f, (void)buf, (void)len;
    return -EBADF; // opened read-only: the vfs can't write yet
}

static const struct file_ops vnode_ops = { .read = vnode_read, .write = vnode_write };

struct file *file_open(const char *path, uint64_t flags, int64_t *err)
{
    struct vnode *v = vfs_lookup(path);
    if (v == NULL)
    {
        *err = -ENOENT;
        return NULL;
    }
    // shortcut: devices ignore the access mode (a read-only /dev/null can be written)
    if (v->type == VFS_DEV)
        return devfs_open(v);
    if ((flags & 3) != O_RDONLY)
    {
        *err = -EROFS; // the initrd is read-only; other flags (O_CLOEXEC...) are ignored
        return NULL;
    }

    struct file *f = file_alloc(&vnode_ops, v->type == VFS_DIR ? SYS_STAT_DIR : SYS_STAT_FILE);
    f->vnode = v;
    return f;
}

// ---- the console ----

static int64_t console_read(struct file *f, void *buf, uint64_t len)
{
    (void)f;
    return tty_read(buf, len);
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

static const struct file_ops console_ops = { .read = console_read, .write = console_write };

struct file *console_open(void)
{
    return file_alloc(&console_ops, SYS_STAT_TTY);
}
