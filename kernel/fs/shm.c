#include "fs/shm.h"
#include "core/syscall.h"
#include "mm/heap.h"
#include "mm/pmm.h"

// Shared memory: a fixed set of pages, allocated up front. mmap maps them all at once, each
// mapping holding its own page references, so the pages outlive the file while they are mapped.
struct shm {
    uint64_t npages;
    uint64_t pages[]; // physical
};

static int64_t no_read(struct file *f, void *buf, uint64_t len)
{
    (void)f, (void)buf, (void)len;
    return -EINVAL;
}

static int64_t no_write(struct file *f, const void *buf, uint64_t len)
{
    (void)f, (void)buf, (void)len;
    return -EINVAL;
}

static void shm_close(struct file *f)
{
    struct shm *s = f->priv;
    for (uint64_t i = 0; i < s->npages; i++)
        pmm_free(s->pages[i]);
    kfree(s);
}

static const struct file_ops shm_ops = { .read = no_read, .write = no_write, .close = shm_close };

struct file *shm_create(uint64_t size, int64_t *err)
{
    if (size == 0 || size > SHM_MAX)
    {
        *err = -EINVAL;
        return NULL;
    }
    uint64_t n = ALIGN_UP(size, PAGE_SIZE) / PAGE_SIZE;
    struct shm *s = kmalloc(sizeof(*s) + n * sizeof(s->pages[0]));
    for (s->npages = 0; s->npages < n; s->npages++)
    {
        s->pages[s->npages] = pmm_alloc_user();
        if (s->pages[s->npages] == 0)
        {
            while (s->npages > 0)
                pmm_free(s->pages[--s->npages]);
            kfree(s);
            *err = -ENOMEM;
            return NULL;
        }
    }

    struct file *f = file_alloc(&shm_ops, SYS_STAT_SHM);
    f->priv = s;
    return f;
}

const uint64_t *shm_pages(struct file *f, uint64_t *npages)
{
    struct shm *s = f->priv;
    *npages = s->npages;
    return s->pages;
}
