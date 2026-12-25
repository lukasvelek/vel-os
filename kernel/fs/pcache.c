#include <stdint.h>
#include <stdbool.h>
#include "fs/pcache.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

#define BUCKETS 64

struct cpage {
    uint64_t index, phys;
    struct cpage *next;
};

struct pcache {
    struct cpage *buckets[BUCKETS];
    uint64_t changes; // writes and truncates: a page read meanwhile may have missed one
    struct pcache *next, **prev; // every file with a cache, for pcache_evict
    char *path; // pcache_set_path: set once
};

// One lock for every file's cache (not held while a page is read in: see pcache_get).
static struct mutex lock = MUTEX_INIT;
// Held as well while a page joins or leaves a bucket, so that finding one that is there (most page faults) takes only this.
// shortcut: one for every file; give each vnode its own if it shows in a measurement
static spinlock_t links = SPINLOCK_INIT;
static struct pcache *caches;
static uint64_t cached; // pages in every cache (lock held to change it)

// whose bytes v's are (overlay.c)
static struct vnode *real(struct vnode *v)
{
    while (v->ops->real != NULL)
        v = v->ops->real(v);
    return v;
}

static struct cpage **slot(struct vnode *v, uint64_t index)
{
    struct cpage **p = &v->cache->buckets[index % BUCKETS];
    while (*p != NULL && (*p)->index != index)
        p = &(*p)->next;
    return p;
}

// v's cache, made if it has none yet (lock held)
static struct pcache *cache_of(struct vnode *v)
{
    if (v->cache == NULL)
    {
        struct pcache *c = kmalloc(sizeof(*c));
        memset(c, 0, sizeof(*c));
        c->next = caches;
        c->prev = &caches;
        if (caches != NULL)
            caches->prev = &c->next;
        caches = c;
        __atomic_store_n(&v->cache, c, __ATOMIC_RELEASE);
    }
    return v->cache;
}

void pcache_set_path(struct vnode *v, const char *path)
{
    v = real(v);
    mutex_lock(&lock);
    struct pcache *c = cache_of(v);
    if (c->path == NULL)
    {
        size_t size = strlen(path) + 1;
        char *copy = kmalloc(size);
        memcpy(copy, path, size);
        __atomic_store_n(&c->path, copy, __ATOMIC_RELEASE);
    }
    mutex_unlock(&lock);
}

const char *pcache_path(struct vnode *v)
{
    v = real(v);
    struct pcache *c = __atomic_load_n(&v->cache, __ATOMIC_ACQUIRE);
    return c != NULL ? __atomic_load_n(&c->path, __ATOMIC_ACQUIRE) : NULL;
}

// The page's bytes are read without the lock: filesystems take theirs, then this one (pcache_free
// from their put), never the other way round. The caller's vnode reference keeps v alive.
int64_t pcache_get(struct vnode *v, uint64_t index)
{
    v = real(v);
again:
    if (__atomic_load_n(&v->cache, __ATOMIC_ACQUIRE) != NULL)
    {
        uint64_t irq = spin_lock_irqsave(&links);
        struct cpage *c = *slot(v, index);
        int64_t found = c != NULL ? (int64_t)c->phys : -1;
        if (c != NULL)
            pmm_ref(c->phys); // the caller's
        spin_unlock_irqrestore(&links, irq);
        if (found >= 0)
            return found;
    }
    mutex_lock(&lock); // one that came meanwhile is found below, after a read for nothing
    cache_of(v);
    uint64_t changes = v->cache->changes;
    mutex_unlock(&lock);

    uint64_t phys = pmm_alloc_user();
    if (phys == 0)
        return -ENOMEM;
    uint8_t *page = PHYS_TO_VIRT(phys);
    memset(page, 0, PAGE_SIZE);
    uint64_t off = index * PAGE_SIZE;
    if (off < v->size && v->ops->read(v, off, page, v->size - off < PAGE_SIZE ? v->size - off : PAGE_SIZE) < 0)
    {
        pmm_free(phys);
        return -EIO;
    }

    mutex_lock(&lock);
    struct cpage **p = slot(v, index);
    if (*p == NULL && v->cache->changes != changes)
    {
        // written or truncated while we read: what we read may be stale
        mutex_unlock(&lock);
        pmm_free(phys);
        goto again;
    }
    if (*p != NULL) // another fault read it meanwhile: theirs stays
        pmm_free(phys);
    else
    {
        struct cpage *c = kmalloc(sizeof(*c));
        *c = (struct cpage){ .index = index, .phys = phys };
        uint64_t irq = spin_lock_irqsave(&links);
        *p = c;
        spin_unlock_irqrestore(&links, irq);
        cached++;
    }
    phys = (*p)->phys;
    pmm_ref(phys);
    mutex_unlock(&lock);
    return (int64_t)phys;
}

// calls fn for each cached page overlapping [off, off + len): its bytes there and buf's
static void each(struct vnode *v, uint64_t off, uint64_t len, uint8_t *buf,
                 void (*fn)(uint8_t *page, uint8_t *buf, uint64_t n))
{
    if (v->cache == NULL)
        return;
    for (uint64_t at = off; at < off + len; )
    {
        uint64_t in = at % PAGE_SIZE, n = PAGE_SIZE - in < off + len - at ? PAGE_SIZE - in : off + len - at;
        struct cpage *c = *slot(v, at / PAGE_SIZE);
        if (c != NULL)
            fn((uint8_t *)PHYS_TO_VIRT(c->phys) + in, buf + (at - off), n);
        at += n;
    }
}

static void to_buf(uint8_t *page, uint8_t *buf, uint64_t n) { memcpy(buf, page, n); }
static void to_page(uint8_t *page, uint8_t *buf, uint64_t n) { memcpy(page, buf, n); }

void pcache_overlay(struct vnode *v, uint64_t off, void *buf, uint64_t len)
{
    v = real(v);
    if (__atomic_load_n(&v->cache, __ATOMIC_ACQUIRE) == NULL)
        return; // most files: never mapped
    mutex_lock(&lock);
    each(v, off, len, buf, to_buf);
    mutex_unlock(&lock);
}

void pcache_update(struct vnode *v, uint64_t off, const void *buf, uint64_t len)
{
    v = real(v);
    if (__atomic_load_n(&v->cache, __ATOMIC_ACQUIRE) == NULL)
        return;
    mutex_lock(&lock);
    v->cache->changes++;
    each(v, off, len, (uint8_t *)buf, to_page);
    mutex_unlock(&lock);
}

void pcache_truncate(struct vnode *v, uint64_t size)
{
    v = real(v);
    if (__atomic_load_n(&v->cache, __ATOMIC_ACQUIRE) == NULL)
        return;
    mutex_lock(&lock);
    v->cache->changes++;
    for (int b = 0; b < BUCKETS; b++)
    {
        for (struct cpage **p = &v->cache->buckets[b]; *p != NULL; )
        {
            struct cpage *c = *p;
            uint64_t start = c->index * PAGE_SIZE;
            if (start >= size)
            {
                // shortcut: a mapping of it keeps the page, no longer the file's; Linux would SIGBUS on access
                uint64_t irq = spin_lock_irqsave(&links);
                *p = c->next;
                spin_unlock_irqrestore(&links, irq);
                pmm_free(c->phys);
                kfree(c);
                cached--;
                continue;
            }
            if (size - start < PAGE_SIZE)
                memset((uint8_t *)PHYS_TO_VIRT(c->phys) + (size - start), 0, PAGE_SIZE - (size - start));
            p = &c->next;
        }
    }
    mutex_unlock(&lock);
}

void pcache_free(struct vnode *v)
{
    if (v->cache == NULL)
        return;
    mutex_lock(&lock);
    for (int b = 0; b < BUCKETS; b++)
    {
        while (v->cache->buckets[b] != NULL)
        {
            struct cpage *c = v->cache->buckets[b];
            v->cache->buckets[b] = c->next;
            pmm_free(c->phys);
            kfree(c);
            cached--;
        }
    }
    *v->cache->prev = v->cache->next;
    if (v->cache->next != NULL)
        v->cache->next->prev = v->cache->prev;
    if (v->cache->path != NULL)
        kfree(v->cache->path);
    kfree(v->cache);
    v->cache = NULL;
    mutex_unlock(&lock);
}

// Under memory pressure (M45b): drops every cached page that nothing maps, which the file still
// has (a MAP_SHARED mapping's changes went back to it at unmap). -> pages freed.
uint64_t pcache_evict(void)
{
    uint64_t freed = 0;
    mutex_lock(&lock);
    for (struct pcache *c = caches; c != NULL; c = c->next)
        for (int b = 0; b < BUCKETS; b++)
        {
            uint64_t irq = spin_lock_irqsave(&links); // nobody finds a page between the count and its end
            for (struct cpage **p = &c->buckets[b]; *p != NULL;)
            {
                struct cpage *page = *p;
                if (pmm_refcount(page->phys) != 1) // mapped, or being handed to a fault
                {
                    p = &page->next;
                    continue;
                }
                *p = page->next;
                pmm_free(page->phys);
                kfree(page);
                cached--;
                freed++;
            }
            spin_unlock_irqrestore(&links, irq);
        }
    mutex_unlock(&lock);
    return freed;
}

uint64_t pcache_pages(void)
{
    return __atomic_load_n(&cached, __ATOMIC_RELAXED);
}
