#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "drivers/block.h"
#include "core/kprintf.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"

static spinlock_t list_lock = SPINLOCK_INIT;
static struct block_dev *devices;

// --- the cache: one sector per entry, keyed by (disk, lba); partitions map onto their disk ---

#define CACHE_SIZE 256 // 1 MiB: a page per sector. shortcut: pages are mostly empty with 512-byte sectors

struct centry {
    struct block_dev *dev;  // NULL: empty
    uint64_t lba;
    uint64_t stamp;         // last use, for least-recently-used replacement
    bool busy;              // someone is reading or filling it; others wait
    uint8_t *data;          // a page, allocated at the first block_register
};

static spinlock_t cache_lock = SPINLOCK_INIT;
static struct waitq cache_wq = WAITQ_INIT;
static struct centry cache[CACHE_SIZE];
static uint64_t cache_clock;

// The entry for (dev, lba), marked busy; *hit says whether it already holds the data. With
// wait false it returns NULL instead of sleeping, so a caller already holding entries (a run,
// taken in increasing lba order) never waits for another one and can't deadlock.
static struct centry *cache_get(struct block_dev *dev, uint64_t lba, bool *hit, bool wait)
{
    uint64_t flags = spin_lock_irqsave(&cache_lock);
    for (;;)
    {
        struct centry *e = NULL, *victim = NULL;
        for (int i = 0; i < CACHE_SIZE; i++)
        {
            struct centry *c = &cache[i];
            if (c->dev == dev && c->lba == lba)
            {
                e = c;
                break;
            }
            if (!c->busy && (victim == NULL || c->stamp < victim->stamp))
                victim = c;
        }
        if ((e != NULL && e->busy) || (e == NULL && victim == NULL))
        {
            if (!wait)
            {
                spin_unlock_irqrestore(&cache_lock, flags);
                return NULL;
            }
            wait_on(&cache_wq, &cache_lock); // in use, or every entry busy
            continue;
        }

        *hit = e != NULL;
        if (e == NULL)
        {
            e = victim;
            e->dev = dev;
            e->lba = lba;
        }
        e->busy = true;
        e->stamp = ++cache_clock;
        spin_unlock_irqrestore(&cache_lock, flags);

        return e;
    }
}

// valid = false drops the entry (its data could not be read or written)
static void cache_put(struct centry *e, bool valid)
{
    uint64_t flags = spin_lock_irqsave(&cache_lock);
    if (!valid)
        e->dev = NULL;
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
            cache_put(e, true);
            break;
        }
        run[n++] = e;
    }
    return n;
}

#define RUN_MAX (PAGE_SIZE / 512) // sectors in one driver command (the drivers take a page)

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
            cache_put(run[0], true);
            i++;
            continue;
        }

        // a miss: the missing sectors after it come in the same command, into run[0]'s page
        uint32_t n = take_run(d, lba + i, count - i < max ? count - i : max, true, run);
        bool ok = d->read(d, lba + i, n, run[0]->data) == 0;
        for (uint32_t k = 0; k < n; k++)
        {
            if (ok && k > 0)
                memcpy(run[k]->data, run[0]->data + (uint64_t)k * ss, ss);
            if (ok)
                memcpy(out + (uint64_t)(i + k) * ss, run[k]->data, ss);
            cache_put(run[k], ok);
        }
        if (!ok)
            return -EIO;
        i += n;
    }
    return 0;
}

// Write-through: every write is on the disk when this returns, so there is nothing to sync.
// shortcut: no write-back; add dirty entries and a flush if writes get too slow
int block_write(struct block_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    int err = resolve(&d, &lba, count);
    if (err < 0)
        return err;

    uint32_t ss = d->sector_size, max = PAGE_SIZE / ss;
    const uint8_t *in = buf;
    for (uint32_t i = 0; i < count; )
    {
        struct centry *run[RUN_MAX];
        bool hit;
        run[0] = cache_get(d, lba + i, &hit, true);
        uint32_t n = take_run(d, lba + i, count - i < max ? count - i : max, false, run);
        const uint8_t *src = in + (uint64_t)i * ss;
        bool ok = d->write(d, lba + i, n, src) == 0;
        for (uint32_t k = 0; k < n; k++)
        {
            if (ok)
                memcpy(run[k]->data, src + (uint64_t)k * ss, ss);
            cache_put(run[k], ok);
        }
        if (!ok)
            return -EIO;
        i += n;
    }
    return 0;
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

static uint32_t crc32(const uint8_t *p, size_t n)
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

// the primary GPT only. shortcut: the backup header at the end of the disk is never read
static void read_gpt(struct block_dev *d)
{
    uint32_t ss = d->sector_size;
    uint64_t hdr_page = pmm_alloc();
    uint8_t *hdr = PHYS_TO_VIRT(hdr_page);
    uint8_t *entries = NULL;
    const char *why = NULL;

    if (block_read(d, 1, 1, hdr) < 0)
        why = "cannot read LBA 1";
    else if (memcmp(hdr, "EFI PART", 8) != 0)
        why = "no GPT";
    if (why != NULL)
        goto out;

    uint32_t hsize = rd32(hdr + 12), hcrc = rd32(hdr + 16);
    uint64_t entries_lba = rd64(hdr + 72);
    uint32_t count = rd32(hdr + 80), esize = rd32(hdr + 84), ecrc = rd32(hdr + 88);
    memset(hdr + 16, 0, 4); // the CRC covers the header with its own CRC field zeroed
    if (hsize < 92 || hsize > ss || crc32(hdr, hsize) != hcrc)
    {
        why = "bad GPT header";
        goto out;
    }
    if (esize < 128 || esize % 8 != 0 || (uint64_t)count * esize > GPT_MAX_ENTRY_BYTES)
    {
        why = "unsupported GPT entry table";
        goto out;
    }

    uint32_t bytes = count * esize, secs = (bytes + ss - 1) / ss;
    entries = kmalloc((uint64_t)secs * ss);
    if (block_read(d, entries_lba, secs, entries) < 0 || crc32(entries, bytes) != ecrc)
    {
        why = "bad GPT entry table";
        goto out;
    }

    memcpy(d->guid, hdr + 56, 16);
    static const uint8_t unused[16];
    for (uint32_t i = 0; i < count; i++)
    {
        const uint8_t *e = entries + (uint64_t)i * esize;
        if (memcmp(e, unused, 16) == 0) // type GUID zero: empty slot
            continue;
        uint64_t first = rd64(e + 32), last = rd64(e + 40);
        if (first > last || last >= d->sectors)
        {
            kprintf("%s: partition %u out of range, skipped\n", d->name, i + 1);
            continue;
        }
        struct block_dev *p = kmalloc(sizeof(*p));
        *p = (struct block_dev){ .lock = SPINLOCK_INIT, .sector_size = ss,
                                 .sectors = last - first + 1, .parent = d, .start = first };
        partition_name(p->name, d->name, i + 1);
        memcpy(p->guid, e + 16, 16);
        add(p);
        kprintf("%s: sectors %lu-%lu\n", p->name, first, last);
    }

out:
    if (why != NULL)
        kprintf("%s: %s, no partitions\n", d->name, why);
    kfree(entries);
    pmm_free(hdr_page);
}

void block_register(struct block_dev *d)
{
    if (cache[0].data == NULL) // all at once, so the cache never looks like a leak to make test
        for (int i = 0; i < CACHE_SIZE; i++)
            cache[i].data = PHYS_TO_VIRT(pmm_alloc());
    kassert(d->sector_size > 0 && d->sector_size <= PAGE_SIZE && d->read != NULL && d->write != NULL);
    add(d);
    kprintf("%s: %lu sectors of %u bytes\n", d->name, d->sectors, d->sector_size);
    read_gpt(d);
}

struct block_dev *block_devices(void)
{
    return devices;
}

struct block_dev *block_find(const char *name)
{
    size_t len = strlen(name);
    uint64_t flags = spin_lock_irqsave(&list_lock);
    struct block_dev *d = devices;
    while (d != NULL && !(strlen(d->name) == len && memcmp(d->name, name, len) == 0))
        d = d->next;
    spin_unlock_irqrestore(&list_lock, flags);
    return d;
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
