#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "drivers/block.h"
#include "drivers/timer.h"
#include "core/group.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "lib/aes.h"

static spinlock_t list_lock = SPINLOCK_INIT;
static struct block_dev *devices;

// --- the cache: one sector per entry, keyed by (disk, lba); partitions map onto their disk ---
//
// Writeback (M26c): a write only fills entries and marks them dirty; the block-flush thread
// writes them out a second later (sooner when half the cache is dirty), runs of neighbours in
// one command, and block_sync() writes everything at once (unmount, fsync). A dirty entry is
// never evicted: writers wait for the flusher instead.

#define CACHE_SIZE 2048 // 8 MiB: a page per sector. shortcut: pages are mostly empty with 512-byte sectors
#define BUCKETS    512  // hash chains for finding (disk, lba)
#define FLUSH_MS   1000 // how long a write may stay in memory only

struct centry {
    struct block_dev *dev;  // NULL: empty
    uint64_t lba;
    bool used;              // touched since the clock hand last passed: it gets another round
    bool busy;              // someone is reading, filling or writing it out; others wait
    bool dirty;             // newer than the disk
    uint8_t *data;          // a page, allocated at the first block_register
    struct centry *chain;   // in buckets[hash(dev, lba)]
};

static spinlock_t cache_lock = SPINLOCK_INIT;
static struct waitq cache_wq = WAITQ_INIT;
static struct waitq flush_wq = WAITQ_INIT; // the flusher sleeps here
static struct centry cache[CACHE_SIZE];
static struct centry *buckets[BUCKETS];
static uint32_t hand;     // the clock: replacement looks for a victim from here on
static uint32_t dirty_count;

// a clean entry nobody holds, not used since the hand last passed it (the clock algorithm,
// roughly least recently used); NULL if every entry is busy or dirty. cache_lock held
static struct centry *victim(void)
{
    for (int i = 0; i < 2 * CACHE_SIZE; i++)
    {
        struct centry *c = &cache[hand];
        hand = (hand + 1) % CACHE_SIZE;
        if (c->busy || c->dirty)
            continue;
        if (!c->used)
            return c;
        c->used = false;
    }
    return NULL;
}

static struct centry **chain_of(struct block_dev *dev, uint64_t lba)
{
    return &buckets[(((uintptr_t)dev >> 4) ^ lba) % BUCKETS];
}

static void unchain(struct centry *e)
{
    struct centry **p = chain_of(e->dev, e->lba);
    while (*p != e)
        p = &(*p)->chain;
    *p = e->chain;
}

// The entry for (dev, lba), marked busy; *hit says whether it already holds the data. With
// wait false it returns NULL instead of sleeping, so a caller already holding entries (a run,
// taken in increasing lba order) never waits for another one and can't deadlock.
static struct centry *cache_get(struct block_dev *dev, uint64_t lba, bool *hit, bool wait)
{
    uint64_t flags = spin_lock_irqsave(&cache_lock);
    for (;;)
    {
        struct centry *e = *chain_of(dev, lba), *v = NULL;
        while (e != NULL && !(e->dev == dev && e->lba == lba))
            e = e->chain;
        if (e == NULL)
            v = victim();
        if ((e != NULL && e->busy) || (e == NULL && v == NULL))
        {
            if (e == NULL)
                wake_all(&flush_wq); // every entry dirty: the flusher makes some clean
            if (!wait)
            {
                spin_unlock_irqrestore(&cache_lock, flags);
                return NULL;
            }
            wait_on(&cache_wq, &cache_lock); // in use, or every entry busy or dirty
            continue;
        }

        *hit = e != NULL;
        if (e == NULL)
        {
            e = v;
            if (e->dev != NULL)
                unchain(e);
            e->dev = dev;
            e->lba = lba;
            e->chain = *chain_of(dev, lba);
            *chain_of(dev, lba) = e;
        }
        e->busy = true;
        e->used = true;
        spin_unlock_irqrestore(&cache_lock, flags);

        return e;
    }
}

// valid = false drops the entry (its data could not be read); dirty marks it for the flusher
static void cache_put(struct centry *e, bool valid, bool dirty)
{
    uint64_t flags = spin_lock_irqsave(&cache_lock);
    if (!valid)
    {
        unchain(e);
        e->dev = NULL;
    }
    if (dirty && !e->dirty)
    {
        e->dirty = true;
        dirty_count++;
        if (dirty_count == 1 || dirty_count == CACHE_SIZE / 2)
            wake_all(&flush_wq); // the flusher's timer starts; half full: flush now
    }
    e->busy = false;
    wake_all(&cache_wq);
    spin_unlock_irqrestore(&cache_lock, flags);
}

// checks the range and turns a partition and lba into its disk and lba
static int resolve(struct block_dev **d, uint64_t *lba, uint32_t count)
{
    if (count > (*d)->sectors || *lba > (*d)->sectors - count)
        return -EINVAL;
    if ((*d)->parent != NULL)
    {
        *lba += (*d)->start;
        *d = (*d)->parent;
    }
    return 0;
}

// Entries for the sectors after run[0] (lba + 1 ...), at most max in all, as long as they can
// be had without waiting and (with stop_at_hit) are not cached yet. Returns the run's length.
static uint32_t take_run(struct block_dev *d, uint64_t lba, uint32_t max, bool stop_at_hit, struct centry **run)
{
    uint32_t n = 1;
    while (n < max)
    {
        bool hit;
        struct centry *e = cache_get(d, lba + n, &hit, false);
        if (e == NULL)
            break;
        if (hit && stop_at_hit)
        {
            cache_put(e, true, false);
            break;
        }
        run[n++] = e;
    }
    return n;
}

// --- M36g: an encrypted range of one disk. The cache holds its sectors in plain text; they are decrypted as they come
// in from the driver and encrypted on their way out.
#define CRYPT_RANGES 8
static struct crypt_range { struct block_dev *disk; uint64_t first, count; struct xts xts; } crypt_ranges[CRYPT_RANGES]; // disk NULL: free
static struct mutex crypt_lock = MUTEX_INIT;

// drops the sectors from the cache, once what is unwritten of them is on the disk
static void uncache(struct block_dev *disk, uint64_t first, uint64_t count)
{
    for (int i = 0; i < CACHE_SIZE; i++)
    {
        struct centry *e = &cache[i];
        uint64_t flags = spin_lock_irqsave(&cache_lock);
        while (e->dev == disk && e->lba >= first && e->lba - first < count)
        {
            if (!e->busy && !e->dirty)
            {
                unchain(e);
                e->dev = NULL;
                break;
            }
            wait_on(&cache_wq, &cache_lock); // the flusher is a second away at most
        }
        spin_unlock_irqrestore(&cache_lock, flags);
    }
}

static void forget(struct block_dev *disk, uint64_t first, uint64_t count)
{
    block_sync();
    uncache(disk, first, count);
}

int block_trim(struct block_dev *d, uint64_t lba, uint64_t count)
{
    struct block_dev *disk = d->parent != NULL ? d->parent : d;
    if (count > d->sectors || lba > d->sectors - count)
        return -EINVAL;
    if (disk->trim == NULL)
        return -EOPNOTSUPP;
    lba += d->start;
    uncache(disk, lba, count); // what the disk reads there from now on is its own affair
    for (uint32_t n; count > 0; count -= n, lba += n)
    {
        n = count < disk->max_trim ? count : disk->max_trim;
        int err = disk->trim(disk, lba, n);
        if (err < 0)
            return err;
    }
    return 0;
}

void block_forget(struct block_dev *d)
{
    forget(d->parent != NULL ? d->parent : d, d->start, d->sectors);
}

bool block_crypt_range(struct block_dev *disk, uint64_t first, uint64_t count, const uint8_t key[64])
{
    struct crypt_range *r = NULL;
    mutex_lock(&crypt_lock);
    for (int i = 0; i < CRYPT_RANGES; i++)
        if (key == NULL ? crypt_ranges[i].disk == disk && crypt_ranges[i].first == first : crypt_ranges[i].disk == NULL)
        {
            r = &crypt_ranges[i];
            break;
        }
    if (r != NULL && key != NULL)
    {
        xts_set_key(&r->xts, key, 32);
        r->first = first;
        r->count = count;
        block_sync(); // what was written to it before stays as it is
        __atomic_store_n(&r->disk, disk, __ATOMIC_RELEASE);
        forget(disk, first, count);
    }
    else if (r != NULL)
    {
        forget(disk, first, count);
        __atomic_store_n(&r->disk, NULL, __ATOMIC_RELEASE);
        memset(&r->xts, 0, sizeof(r->xts));
    }
    mutex_unlock(&crypt_lock);
    return r != NULL;
}

// en- or decrypts the n sectors at lba in data (in place)
static void crypt_sectors(struct block_dev *d, uint64_t lba, uint32_t n, uint8_t *data, bool decrypt)
{
    for (struct crypt_range *r = crypt_ranges; r < crypt_ranges + CRYPT_RANGES; r++)
        if (__atomic_load_n(&r->disk, __ATOMIC_ACQUIRE) == d)
            for (uint32_t k = 0; k < n; k++)
                if (lba + k >= r->first && lba + k - r->first < r->count)
                    xts_crypt(&r->xts, lba + k - r->first, data + (uint64_t)k * d->sector_size, d->sector_size, decrypt);
}

#define RUN_MAX (PAGE_SIZE / 512) // sectors in one driver command (the drivers take a page)

static void charge(uint64_t bytes) // to the caller's resource group (M60a), which waits for it once out of the kernel
{
    struct process *p = thread_current_process();
    if (p != NULL)
        group_disk(p->group, bytes);
}

int block_read(struct block_dev *d, uint64_t lba, uint32_t count, void *buf)
{
    int err = resolve(&d, &lba, count);
    if (err < 0)
        return err;

    uint32_t ss = d->sector_size, max = PAGE_SIZE / ss;
    uint8_t *out = buf;
    for (uint32_t i = 0; i < count; )
    {
        struct centry *run[RUN_MAX];
        bool hit;
        run[0] = cache_get(d, lba + i, &hit, true);
        if (hit)
        {
            memcpy(out + (uint64_t)i * ss, run[0]->data, ss);
            cache_put(run[0], true, false);
            i++;
            continue;
        }

        // a miss: the missing sectors after it come in the same command, into run[0]'s page
        uint32_t n = take_run(d, lba + i, count - i < max ? count - i : max, true, run);
        charge((uint64_t)n * ss);
        bool ok = d->read(d, lba + i, n, run[0]->data) == 0;
        if (ok)
            crypt_sectors(d, lba + i, n, run[0]->data, true);
        for (uint32_t k = 0; k < n; k++)
        {
            if (ok && k > 0)
                memcpy(run[k]->data, run[0]->data + (uint64_t)k * ss, ss);
            if (ok)
                memcpy(out + (uint64_t)(i + k) * ss, run[k]->data, ss);
            cache_put(run[k], ok, false);
        }
        if (!ok)
            return -EIO;
        i += n;
    }
    return 0;
}

int block_direct(struct block_dev *d, uint64_t lba, uint32_t count, void *buf, bool write)
{
    int err = resolve(&d, &lba, count);
    return err < 0 ? err : write ? d->write(d, lba, count, buf) : d->read(d, lba, count, buf);
}

int block_write(struct block_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    int err = resolve(&d, &lba, count);
    if (err < 0)
        return err;

    uint32_t ss = d->sector_size;
    const uint8_t *in = buf;
    charge((uint64_t)count * ss); // now: the flusher that writes it is nobody's
    for (uint32_t i = 0; i < count; i++)
    {
        bool hit;
        struct centry *e = cache_get(d, lba + i, &hit, true);
        memcpy(e->data, in + (uint64_t)i * ss, ss); // a whole sector: nothing to read first
        cache_put(e, true, true);
    }
    return 0;
}

// Writes out the dirty entry e (busy, taken by the caller) and the dirty ones after it on its
// disk, in one command; puts them all back. Each entry is clean again unless the write failed.
// Only one flush runs at a time (sync_lock), so one buffer does.
// shortcut: a failed write keeps the entries dirty and is retried at the next flush forever;
// report it to the filesystem if a disk ever fails that way
static void write_out(struct centry *e)
{
    static struct centry *run[BLOCK_WRITE_MAX / 512];
    static uint8_t *staging;
    if (staging == NULL)
        staging = kmalloc(BLOCK_WRITE_MAX);
    struct block_dev *d = e->dev;
    uint32_t ss = d->sector_size, max = (d->max_write != 0 ? d->max_write : PAGE_SIZE) / ss, n = 1;
    run[0] = e;
    uint64_t flags = spin_lock_irqsave(&cache_lock);
    e->dirty = false; // a write while ours is in flight marks it again
    dirty_count--;
    while (n < max)
    {
        struct centry *c = *chain_of(d, e->lba + n);
        while (c != NULL && !(c->dev == d && c->lba == e->lba + n))
            c = c->chain;
        if (c == NULL || c->busy || !c->dirty)
            break;
        c->busy = true;
        c->dirty = false;
        dirty_count--;
        run[n++] = c;
    }
    spin_unlock_irqrestore(&cache_lock, flags);

    for (uint32_t k = 0; k < n; k++)
        memcpy(staging + (uint64_t)k * ss, run[k]->data, ss);
    crypt_sectors(d, e->lba, n, staging, false); // the cache keeps the plain text
    bool ok = d->write(d, e->lba, n, staging) == 0;
    d->unflushed = true; // only with sync_lock held
    if (!ok)
        kprintf("block: %s: writing sector %lu failed\n", d->name, e->lba);
    for (uint32_t k = 0; k < n; k++)
        cache_put(run[k], true, !ok);
}

// Writes out every entry that is dirty when it starts.
static void flush(void)
{
    for (int i = 0; i < CACHE_SIZE; i++)
    {
        struct centry *e = &cache[i];
        uint64_t flags = spin_lock_irqsave(&cache_lock);
        while (e->dirty && e->busy)
            wait_on(&cache_wq, &cache_lock); // being filled, or another flush writes it
        bool take = e->dirty;
        if (take)
            e->busy = true;
        spin_unlock_irqrestore(&cache_lock, flags);
        if (take)
            write_out(e);
    }
}

static struct mutex sync_lock = MUTEX_INIT; // one flush at a time, so block_sync waits for a running one

static bool behind; // written, but maybe only as far as the disks' own caches. sync_lock held to change it

static void write_back(bool through) // through: past the disks' own caches too
{
    mutex_lock(&sync_lock);
    flush();
    behind = !through;
    for (struct block_dev *d = devices; through && d != NULL; d = d->next)
        if (d->unflushed)
        {
            d->unflushed = false;
            if (d->flush != NULL && d->flush(d) != 0)
            {
                d->unflushed = true;
                kprintf("block: %s: flushing its cache failed\n", d->name);
            }
        }
    mutex_unlock(&sync_lock);
}

void block_sync(void)
{
    write_back(true);
}

static void flush_thread(void *arg)
{
    (void)arg;
    uint64_t flushed = 0; // when the disks' caches were
    for (;;)
    {
        uint64_t flags = spin_lock_irqsave(&cache_lock);
        while (dirty_count == 0 && !behind)
            wait_on(&flush_wq, &cache_lock);
        // a second after the first write, or at once when half the cache is dirty
        uint64_t deadline = timer_ns() + FLUSH_MS * 1000000ULL;
        while (dirty_count < CACHE_SIZE / 2 && timer_ns() < deadline)
            wait_on_until(&flush_wq, &cache_lock, deadline);
        // making room for more is not a reason to flush the disks' caches, which takes many milliseconds each time
        bool through = dirty_count < CACHE_SIZE / 2 || timer_ns() - flushed > FLUSH_MS * 1000000ULL;
        spin_unlock_irqrestore(&cache_lock, flags);
        write_back(through);
        if (through)
            flushed = timer_ns();
    }
}

// --- one command at a time per disk ---

// shortcut: no timeout; a device that never answers hangs its caller (make test's timeout catches it)
void block_begin(struct block_dev *d)
{
    uint64_t flags = spin_lock_irqsave(&d->lock);
    while (d->busy)
        wait_on(&d->wq, &d->lock);
    d->busy = true;
    spin_unlock_irqrestore(&d->lock, flags);
}

void block_wait(struct block_dev *d)
{
    uint64_t flags = spin_lock_irqsave(&d->lock);
    while (!d->done)
        wait_on(&d->wq, &d->lock); // not interruptible: the device writes into our buffer
    spin_unlock_irqrestore(&d->lock, flags);
}

void block_end(struct block_dev *d)
{
    uint64_t flags = spin_lock_irqsave(&d->lock);
    d->busy = false;
    wake_all(&d->wq);
    spin_unlock_irqrestore(&d->lock, flags);
}

// --- GPT ---

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

uint32_t block_crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFF;
    while (n--)
    {
        c ^= *p++;
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320 & -(c & 1));
    }
    return ~c;
}

static void add(struct block_dev *d)
{
    d->next = NULL;
    uint64_t flags = spin_lock_irqsave(&list_lock);
    struct block_dev **p = &devices;
    while (*p != NULL)
        p = &(*p)->next;
    *p = d;
    spin_unlock_irqrestore(&list_lock, flags);
}

// by name, gone partitions too
static struct block_dev *block_find_any(const char *name)
{
    uint64_t flags = spin_lock_irqsave(&list_lock);
    struct block_dev *d = devices;
    while (d != NULL && strcmp(d->name, name) != 0)
        d = d->next;
    spin_unlock_irqrestore(&list_lock, flags);
    return d;
}

// "vda" + 1 = "vda1"; a name ending in a digit gets a "p" first: "nvme0n1p1"
static void partition_name(char *out, const char *disk, uint32_t n)
{
    size_t len = strlen(disk);
    memcpy(out, disk, len);
    if (len > 0 && disk[len - 1] >= '0' && disk[len - 1] <= '9')
        out[len++] = 'p';
    char digits[10];
    int k = 0;
    do digits[k++] = '0' + n % 10; while ((n /= 10) != 0);
    while (k > 0 && len < 15)
        out[len++] = digits[--k];
    out[len] = '\0';
}

#define GPT_MAX_ENTRY_BYTES (64 * 1024) // the usual table is 128 entries of 128 bytes

struct part { uint32_t n; uint64_t first, last; uint8_t guid[16]; char label[37]; };

// the primary GPT only. shortcut: the backup header at the end of the disk is never read.
// -> the partitions (kmalloc'd) and how many, or NULL and why not
static struct part *read_gpt(struct block_dev *d, uint32_t *found, const char **why)
{
    uint32_t ss = d->sector_size;
    uint64_t hdr_page = pmm_alloc();
    uint8_t *hdr = PHYS_TO_VIRT(hdr_page);
    uint8_t *entries = NULL;
    struct part *parts = NULL;

    *why = NULL;
    *found = 0;
    if (block_read(d, 1, 1, hdr) < 0)
        *why = "cannot read LBA 1";
    else if (memcmp(hdr, "EFI PART", 8) != 0)
        *why = "no GPT";
    if (*why != NULL)
        goto out;

    uint32_t hsize = rd32(hdr + 12), hcrc = rd32(hdr + 16);
    uint64_t entries_lba = rd64(hdr + 72);
    uint32_t count = rd32(hdr + 80), esize = rd32(hdr + 84), ecrc = rd32(hdr + 88);
    memset(hdr + 16, 0, 4); // the CRC covers the header with its own CRC field zeroed
    if (hsize < 92 || hsize > ss || block_crc32(hdr, hsize) != hcrc)
    {
        *why = "bad GPT header";
        goto out;
    }
    if (esize < 128 || esize % 8 != 0 || (uint64_t)count * esize > GPT_MAX_ENTRY_BYTES)
    {
        *why = "unsupported GPT entry table";
        goto out;
    }

    uint32_t bytes = count * esize, secs = (bytes + ss - 1) / ss;
    entries = kmalloc((uint64_t)secs * ss);
    if (block_read(d, entries_lba, secs, entries) < 0 || block_crc32(entries, bytes) != ecrc)
    {
        *why = "bad GPT entry table";
        goto out;
    }

    memcpy(d->guid, hdr + 56, 16);
    parts = kmalloc((count + 1) * sizeof(*parts));
    static const uint8_t unused[16];
    for (uint32_t i = 0; i < count; i++)
    {
        const uint8_t *e = entries + (uint64_t)i * esize;
        if (memcmp(e, unused, 16) == 0) // type GUID zero: empty slot
            continue;
        struct part p = { .n = i + 1, .first = rd64(e + 32), .last = rd64(e + 40) };
        if (p.first > p.last || p.last >= d->sectors)
        {
            kprintf("%s: partition %u out of range, skipped\n", d->name, i + 1);
            continue;
        }
        memcpy(p.guid, e + 16, 16);
        for (int k = 0; k < 36 && (e[56 + 2 * k] | e[57 + 2 * k]) != 0; k++)
            p.label[k] = e[57 + 2 * k] == 0 && e[56 + 2 * k] < 128 ? (char)e[56 + 2 * k] : '?';
        parts[(*found)++] = p;
    }
out:
    kfree(entries);
    pmm_free(hdr_page);
    return parts;
}

static struct mutex rescan_lock = MUTEX_INIT;

int block_rescan(struct block_dev *disk)
{
    if (disk->parent != NULL)
        return -EINVAL;
    mutex_lock(&rescan_lock);
    uint32_t n;
    const char *why;
    struct part *parts = read_gpt(disk, &n, &why);
    int err = 0;
    for (struct block_dev *d = devices; d != NULL && err == 0; d = d->next)
    {
        if (d->parent != disk || d->sealed != NULL || !(d->mounted || d->plain != NULL)) // an unlocked volume: its partition counts
            continue;
        err = -EBUSY;
        for (uint32_t i = 0; i < n; i++)
            if (parts[i].first == d->start && parts[i].last - parts[i].first + 1 >= d->sectors)
            {
                char name[16];
                partition_name(name, disk->name, parts[i].n);
                if (strcmp(name, d->name) == 0)
                    err = 0;
            }
    }
    if (err == 0)
    {
        for (struct block_dev *d = devices; d != NULL; d = d->next)
            if (d->parent == disk && !d->mounted && d->plain == NULL && d->sealed == NULL)
                d->sectors = 0; // whoever has it open gets errors
        for (uint32_t i = 0; i < n; i++)
        {
            char name[16];
            partition_name(name, disk->name, parts[i].n);
            struct block_dev *p = block_find_any(name);
            if (p == NULL)
            {
                p = kmalloc(sizeof(*p));
                *p = (struct block_dev){ .lock = SPINLOCK_INIT, .sector_size = disk->sector_size, .parent = disk };
                memcpy(p->name, name, sizeof(name));
                add(p);
            }
            p->start = parts[i].first;
            memcpy(p->guid, parts[i].guid, 16);
            memcpy(p->label, parts[i].label, sizeof(p->label));
            __atomic_store_n(&p->sectors, parts[i].last - parts[i].first + 1, __ATOMIC_RELEASE);
            kprintf("%s: sectors %lu-%lu\n", p->name, parts[i].first, parts[i].last);
        }
    }
    if (why != NULL)
        kprintf("%s: %s, no partitions\n", disk->name, why);
    kfree(parts);
    mutex_unlock(&rescan_lock);
    return err;
}

void block_set_mounted(struct block_dev *d, bool mounted)
{
    __atomic_store_n(&d->mounted, mounted, __ATOMIC_RELEASE);
}

bool block_mounted(struct block_dev *d)
{
    return !block_writable(d, 0, d->sectors * d->sector_size);
}

bool block_writable(struct block_dev *d, uint64_t off, uint64_t len)
{
    struct block_dev *disk = d->parent != NULL ? d->parent : d;
    off += d->start * d->sector_size;
    for (struct block_dev *p = devices; p != NULL; p = p->next)
        if (p->mounted && (p == disk || p->parent == disk) && off < (p->start + p->sectors) * d->sector_size && off + len > p->start * d->sector_size)
            return false;
    return true;
}

// the plain text of an encrypted partition: "vda2c" is all of "vda2" but its header
int block_unlock(struct block_dev *part, uint32_t header_bytes, const uint8_t key[64], struct block_dev **plain)
{
    uint32_t skip = header_bytes / part->sector_size;
    if (part->parent == NULL || part->sealed != NULL || part->sectors <= skip)
        return -EINVAL;
    mutex_lock(&rescan_lock);
    int err = 0;
    struct block_dev *d = NULL;
    char name[16];
    size_t n = strlen(part->name);
    if (n + 2 > sizeof(name))
        err = -EINVAL;
    else if (part->plain != NULL || block_mounted(part))
        err = -EBUSY;
    else
    {
        memcpy(name, part->name, n);
        memcpy(name + n, "c", 2);
        if ((d = block_find_any(name)) == NULL) // else one closed before
        {
            d = kmalloc(sizeof(*d));
            *d = (struct block_dev){ .lock = SPINLOCK_INIT, .parent = part->parent };
            memcpy(d->name, name, n + 2);
            add(d);
        }
        d->sector_size = part->sector_size;
        d->start = part->start + skip;
        d->sealed = part;
        if (!block_crypt_range(part->parent, d->start, part->sectors - skip, key))
            err = -ENOSPC;
        else
        {
            part->plain = d;
            __atomic_store_n(&d->sectors, part->sectors - skip, __ATOMIC_RELEASE);
        }
    }
    mutex_unlock(&rescan_lock);
    if (err == 0 && plain != NULL)
        *plain = d;
    return err;
}

int block_lock(struct block_dev *part)
{
    mutex_lock(&rescan_lock);
    struct block_dev *d = part->plain;
    int err = d == NULL ? -EINVAL : d->mounted ? -EBUSY : 0;
    if (err == 0)
    {
        uint64_t sectors = d->sectors;
        __atomic_store_n(&d->sectors, 0, __ATOMIC_RELEASE);
        block_crypt_range(part->parent, d->start, sectors, NULL);
        part->plain = NULL;
    }
    mutex_unlock(&rescan_lock);
    return err;
}

// ---- a disk in memory ----

static int ram_read(struct block_dev *d, uint64_t lba, uint32_t count, void *buf)
{
    memcpy(buf, (uint8_t *)d->priv + lba * d->sector_size, (uint64_t)count * d->sector_size);
    return 0;
}

static int ram_write(struct block_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    memcpy((uint8_t *)d->priv + lba * d->sector_size, buf, (uint64_t)count * d->sector_size);
    return 0;
}

struct block_dev *ramdisk_new(void *data, uint64_t bytes)
{
    struct block_dev *d = kmalloc(sizeof(*d));
    *d = (struct block_dev){ .name = "ram0", .lock = SPINLOCK_INIT, .sector_size = 4096, .sectors = bytes / 4096,
                             .read = ram_read, .write = ram_write, .max_write = BLOCK_WRITE_MAX, .priv = data };
    block_register(d);
    return d;
}

void block_register(struct block_dev *d)
{
    if (cache[0].data == NULL) // all at once, so the cache never looks like a leak to make test
    {
        for (int i = 0; i < CACHE_SIZE; i++)
            cache[i].data = PHYS_TO_VIRT(pmm_alloc());
        thread_create("block-flush", flush_thread, NULL, 0);
    }
    kassert(d->sector_size > 0 && d->sector_size <= PAGE_SIZE && d->read != NULL && d->write != NULL);
    add(d);
    kprintf("%s: %lu sectors of %u bytes\n", d->name, d->sectors, d->sector_size);
    block_rescan(d);
}

struct block_dev *block_devices(void)
{
    return devices;
}

struct block_dev *block_find(const char *name)
{
    struct block_dev *d = block_find_any(name);
    return d != NULL && d->sectors != 0 ? d : NULL;
}

int block_access(struct block_dev *d, uint64_t off, void *buf, uint64_t len, bool write)
{
    uint32_t ss = d->sector_size;
    uint8_t *p = buf, *sec = NULL;
    int err = 0;

    while (len > 0 && err == 0)
    {
        uint64_t lba = off / ss;
        uint32_t in = off % ss;
        uint64_t n;

        if (in == 0 && len >= ss)
        {
            uint32_t count = len / ss > 64 ? 64 : len / ss;
            n = (uint64_t)count * ss;
            err = write ? block_write(d, lba, count, p) : block_read(d, lba, count, p);
        }
        else
        {
            // part of a sector: read it whole, then copy out or patch and write back
            n = len < ss - in ? len : ss - in;
            if (sec == NULL)
                sec = kmalloc(ss);
            err = block_read(d, lba, 1, sec);
            if (err == 0 && write)
            {
                memcpy(sec + in, p, n);
                err = block_write(d, lba, 1, sec);
            }
            else if (err == 0)
                memcpy(p, sec + in, n);
        }
        off += n;
        p += n;
        len -= n;
    }
    kfree(sec);
    return err;
}

void block_text(char *out, const uint8_t *in, uint32_t n, uint32_t swap)
{
    uint32_t len = 0, start = 0;
    while (start < n && in[start ^ swap] == ' ')
        start++;
    for (uint32_t i = start; i < n; i++)
        out[len++] = in[i ^ swap] >= 32 && in[i ^ swap] < 127 ? (char)in[i ^ swap] : ' ';
    while (len > 0 && out[len - 1] == ' ')
        len--;
    out[len] = '\0';
}
