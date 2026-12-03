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

#define CACHE_SIZE 64

struct centry {
    struct block_dev *dev;  // NULL: empty
    uint64_t lba;
    uint64_t stamp;         // last use, for least-recently-used replacement
    bool busy;              // someone is reading or filling it; others wait
    uint8_t *data;          // a page, allocated on first use
};

static spinlock_t cache_lock = SPINLOCK_INIT;
static struct waitq cache_wq = WAITQ_INIT;
static struct centry cache[CACHE_SIZE];
static uint64_t cache_clock;

// the entry for (dev, lba), marked busy; *hit says whether it already holds the data
static struct centry *cache_get(struct block_dev *dev, uint64_t lba, bool *hit)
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

        if (e->data == NULL)
            e->data = PHYS_TO_VIRT(pmm_alloc());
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

// shortcut: one device command per sector on a miss; read whole runs once ext2 makes this slow
int block_read(struct block_dev *d, uint64_t lba, uint32_t count, void *buf)
{
    int err = resolve(&d, &lba, count);
    if (err < 0)
        return err;

    uint8_t *out = buf;
    for (uint32_t i = 0; i < count; i++)
    {
        bool hit;
        struct centry *e = cache_get(d, lba + i, &hit);
        if (!hit && d->read(d, lba + i, 1, e->data) < 0)
        {
            cache_put(e, false);
            return -EIO;
        }
        memcpy(out + (uint64_t)i * d->sector_size, e->data, d->sector_size);
        cache_put(e, true);
    }
    return 0;
}

// shortcut: write-through, no dirty blocks; add write-back with sync in M15
int block_write(struct block_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    int err = resolve(&d, &lba, count);
    if (err < 0)
        return err;

    const uint8_t *in = buf;
    for (uint32_t i = 0; i < count; i++)
    {
        bool hit;
        struct centry *e = cache_get(d, lba + i, &hit);
        const uint8_t *src = in + (uint64_t)i * d->sector_size;
        if (d->write(d, lba + i, 1, src) < 0)
        {
            cache_put(e, false);
            return -EIO;
        }
        memcpy(e->data, src, d->sector_size);
        cache_put(e, true);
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
