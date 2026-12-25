// RAID 1 (M51c), a disk whose driver is two other disks. It is above the drivers and below the block cache, so filesystems,
// swap and partitions on it need to know nothing. Every write goes to both members, a read to one that has everything.
//
// The first 64 KiB of a member are its header. `gen` is a random number that both members share. When one is lost the other
// one goes on `alone` with a new number and remembers the old one in `before`. So a member that comes back is known: the same
// number, it was not away; the number the other one had before, it is old and gets a new copy; anything else, both went on
// apart, and only a person can say which one counts (mirror add).
// `dirty` is on the disks before the first write and goes a while after the last: if it is there at the start, the power
// went between the write to one and to the other, and the second gets a copy of the first.
#include "drivers/mirror.h"
#include "drivers/timer.h"
#include "arch/cpu.h"
#include "core/kprintf.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"

#define MIRRORS      4
#define HEADER_BYTES (64 * 1024)
#define SETTLE_NS    2000000000ULL
#define MAGIC        "VELMIRR1"

struct header {
    char magic[8];
    uint8_t uuid[16];   // the mirror's
    uint64_t gen, before;
    uint64_t sectors;   // of data, after the header
    uint32_t sector_size;
    uint32_t synced;    // this member has everything
    uint32_t dirty;
    uint32_t alone;
    uint32_t crc;       // of all before it
};

struct mirror {
    struct block_dev dev;           // md0
    uint8_t uuid[16];
    uint64_t gen, before;
    bool alone, dirty, running;
    struct block_dev *member[2];    // stay set when lost: a read may still be on its way there (a block_dev is never freed)
    bool live[2], synced[2];        // live: gets the writes. synced: reads may use it. Changed with lock held
    uint64_t copied;                // sectors the member that is not synced has got so far
    uint64_t written;               // when, timer_ns
    struct mutex lock;              // writes, the copying and changes: one at a time
    spinlock_t sleep_lock;
    struct waitq wq;                // the mirror's thread
    bool poked;                     // there is something for it to do
    uint8_t *chunk;                 // its buffer
};

static struct mirror mirrors[MIRRORS];
static struct mutex mirrors_lock = MUTEX_INIT; // creating, starting and stopping

static uint32_t skip_of(struct block_dev *d) { return HEADER_BYTES / d->sector_size; }

// ---- one member ----

static int member_io(struct block_dev *d, uint64_t lba, uint32_t count, uint8_t *buf, bool write)
{
    uint32_t max = (write && d->parent != NULL ? d->parent->max_write : write ? d->max_write : 0) / d->sector_size;
    if (max == 0)
        max = PAGE_SIZE / d->sector_size;
    for (uint32_t n; count > 0; count -= n, lba += n, buf += (uint64_t)n * d->sector_size)
    {
        n = count < max ? count : max;
        if (block_direct(d, lba, n, buf, write) < 0)
            return -EIO;
    }
    return 0;
}

static int member_flush(struct block_dev *d)
{
    struct block_dev *disk = d->parent != NULL ? d->parent : d;
    return disk->flush != NULL ? disk->flush(disk) : 0;
}

static bool read_header(struct block_dev *d, struct header *h)
{
    if (d->sectors <= skip_of(d) || d->sector_size < 512)
        return false;
    uint8_t *sector = kmalloc(d->sector_size);
    bool ok = member_io(d, 0, 1, sector, false) == 0;
    memcpy(h, sector, sizeof(*h));
    kfree(sector);
    return ok && memcmp(h->magic, MAGIC, 8) == 0 && h->crc == block_crc32((uint8_t *)h, offsetof(struct header, crc))
        && h->sector_size == d->sector_size && h->sectors > 0 && h->sectors <= d->sectors - skip_of(d);
}

static int write_header(struct mirror *m, int i)
{
    struct block_dev *d = m->member[i];
    struct header h = { .gen = m->gen, .before = m->before, .sectors = m->dev.sectors, .sector_size = d->sector_size,
                        .synced = m->synced[i], .dirty = m->dirty, .alone = m->alone };
    memcpy(h.magic, MAGIC, 8);
    memcpy(h.uuid, m->uuid, 16);
    h.crc = block_crc32((uint8_t *)&h, offsetof(struct header, crc));
    uint8_t *sector = kmalloc(d->sector_size);
    memset(sector, 0, d->sector_size);
    memcpy(sector, &h, sizeof(h));
    int err = member_io(d, 0, 1, sector, true);
    kfree(sector);
    return err == 0 ? member_flush(d) : err;
}

// nothing of a filesystem that was there before may be found in front of the data
static int clear_front(struct block_dev *d)
{
    uint8_t *zeros = kmalloc(HEADER_BYTES);
    memset(zeros, 0, HEADER_BYTES);
    int err = member_io(d, 0, skip_of(d), zeros, true);
    kfree(zeros);
    return err;
}

static void poke(struct mirror *m)
{
    uint64_t flags = spin_lock_irqsave(&m->sleep_lock);
    m->poked = true;
    wake_all(&m->wq);
    spin_unlock_irqrestore(&m->sleep_lock, flags);
}

// ---- a running mirror; m->lock held ----

static void new_gen(struct mirror *m, bool alone)
{
    m->before = m->gen;
    m->gen = random_u64();
    m->alone = alone;
}

// goes on without member i. false: it is the last one with all the data, so it stays
static bool drop(struct mirror *m, int i, const char *why)
{
    if (!m->live[!i] || !m->synced[!i])
        return false;
    m->live[i] = m->synced[i] = false;
    if (!m->alone) // else it was only getting its copy
        new_gen(m, true);
    kprintf("%s: %s %s, going on with %s alone\n", m->dev.name, m->member[i]->name, why, m->member[!i]->name);
    return true;
}

static int write_headers(struct mirror *m)
{
    for (int i = 0; i < 2; i++)
        if (m->live[i] && write_header(m, i) < 0)
        {
            if (!drop(m, i, "failed"))
                return -EIO;
            i = -1; // the other one's has to say so
        }
    return 0;
}

static int lost(struct mirror *m, int i, const char *why)
{
    return drop(m, i, why) ? write_headers(m) : -EIO;
}

static int mirror_write(struct block_dev *dev, uint64_t lba, uint32_t count, const void *buf)
{
    struct mirror *m = dev->priv;
    mutex_lock(&m->lock);
    int err = m->running ? 0 : -EIO;
    if (err == 0 && !m->dirty)
    {
        m->dirty = true;
        poke(m);
        err = write_headers(m);
        if (err < 0)
            m->dirty = false; // tried again with the next write
    }
    // shortcut: one after the other, so a write takes as long as both; at the same time when that is too slow
    for (int i = 0; i < 2 && err == 0; i++)
        if (m->live[i] && member_io(m->member[i], lba + skip_of(dev), count, (uint8_t *)buf, true) < 0)
            err = lost(m, i, "can't be written"); // recorded before the write counts as done
    m->written = timer_ns();
    mutex_unlock(&m->lock);
    return err;
}

static int mirror_read(struct block_dev *dev, uint64_t lba, uint32_t count, void *buf)
{
    struct mirror *m = dev->priv;
    int first = lba >> 11 & 1; // each has its share of the reading
    for (int k = 0; k < 2; k++)
    {
        int i = first ^ k;
        struct block_dev *d = __atomic_load_n(&m->member[i], __ATOMIC_ACQUIRE); // it may be taken out now
        if (d == NULL || !m->running || !m->synced[i])
            continue;
        if (member_io(d, lba + skip_of(dev), count, buf, false) == 0)
            return 0;
        // the other one has it: the bad place is written again, which makes a disk use a spare one. The sectors are the
        // cache's own while it reads them, so nobody writes them now
        mutex_lock(&m->lock);
        int err = -EIO;
        if (m->live[i] && m->synced[i] && m->synced[!i]
            && (err = member_io(m->member[!i], lba + skip_of(dev), count, buf, false)) == 0
            && (member_io(m->member[i], lba + skip_of(dev), count, buf, true) < 0 || member_io(m->member[i], lba + skip_of(dev), count, buf, false) < 0))
            lost(m, i, "can't be read");
        mutex_unlock(&m->lock);
        if (err == 0)
            return 0;
    }
    return -EIO;
}

static int mirror_flush(struct block_dev *dev)
{
    struct mirror *m = dev->priv;
    mutex_lock(&m->lock);
    int err = 0;
    for (int i = 0; i < 2 && err == 0; i++)
        if (m->live[i] && member_flush(m->member[i]) < 0)
            err = lost(m, i, "can't be written");
    mutex_unlock(&m->lock);
    return err;
}

static int mirror_trim(struct block_dev *dev, uint64_t lba, uint32_t count)
{
    struct mirror *m = dev->priv;
    int done = 0;
    mutex_lock(&m->lock); // the copying goes on in between; a free sector may differ between the two
    for (int i = 0; i < 2; i++)
        if (m->running && m->live[i] && block_trim(m->member[i], lba + skip_of(dev), count) == 0)
            done++;
    mutex_unlock(&m->lock);
    return done > 0 ? 0 : -EOPNOTSUPP;
}

static void settle(struct mirror *m)
{
    int err = 0;
    for (int i = 0; i < 2 && err == 0; i++)
        if (m->live[i] && member_flush(m->member[i]) < 0)
            err = lost(m, i, "can't be written");
    if (err == 0)
    {
        m->dirty = false;
        write_headers(m);
    }
}

// the next piece of the copy; false when there is nothing to copy
static bool copy_some(struct mirror *m)
{
    int to = m->live[0] && !m->synced[0] ? 0 : 1;
    if (!m->running || !m->live[to] || m->synced[to] || !m->synced[!to])
        return false;
    uint32_t n = BLOCK_WRITE_MAX / m->dev.sector_size;
    if (n > m->dev.sectors - m->copied)
        n = m->dev.sectors - m->copied;
    uint64_t lba = m->copied + skip_of(&m->dev);
    if (member_io(m->member[!to], lba, n, m->chunk, false) < 0)
    {
        // shortcut: one unreadable sector ends the copy; skip it when a disk like that has to be saved
        kprintf("%s: %s can't be read, so %s gets no copy\n", m->dev.name, m->member[!to]->name, m->member[to]->name);
        lost(m, to, "has no full copy");
        return false;
    }
    if (member_io(m->member[to], lba, n, m->chunk, true) < 0)
    {
        lost(m, to, "can't be written");
        return false;
    }
    m->copied += n;
    if (m->copied == m->dev.sectors)
    {
        if (member_flush(m->member[to]) < 0)
        {
            lost(m, to, "can't be written");
            return false;
        }
        m->synced[to] = true;
        new_gen(m, false);
        write_headers(m);
        kprintf("%s: %s has everything\n", m->dev.name, m->member[to]->name);
    }
    return true;
}

static void mirror_thread(void *arg)
{
    struct mirror *m = arg;
    for (;;)
    {
        mutex_lock(&m->lock);
        bool more = copy_some(m);
        uint64_t due = m->written + SETTLE_NS;
        if (m->running && m->dirty && timer_ns() >= due)
            settle(m);
        bool dirty = m->running && m->dirty;
        mutex_unlock(&m->lock);
        if (more)
        {
            thread_yield(); // writers get their turn
            continue;
        }
        uint64_t flags = spin_lock_irqsave(&m->sleep_lock);
        while (!m->poked && (!dirty || timer_ns() < due))
            if (dirty)
                wait_on_until(&m->wq, &m->sleep_lock, due);
            else
                wait_on(&m->wq, &m->sleep_lock);
        m->poked = false;
        spin_unlock_irqrestore(&m->sleep_lock, flags);
    }
}

// ---- starting and stopping; mirrors_lock held ----

static struct mirror *mirror_by(struct block_dev *d)
{
    for (int i = 0; i < MIRRORS; i++)
        if (&mirrors[i].dev == d)
            return &mirrors[i];
    return NULL;
}

// a disk or partition with nothing on it that is in use
static bool usable(struct block_dev *d)
{
    return d != NULL && d->sectors > skip_of(d) && !block_mounted(d) && d->plain == NULL && d->sealed == NULL && (d->parent == NULL || mirror_by(d->parent) == NULL)
        && mirror_by(d) == NULL;
}

// block_forget(d) goes before it, without m->lock: what is in the cache of it would be written over us
static void take(struct mirror *m, int i, struct block_dev *d, bool synced)
{
    block_set_mounted(d, true);
    m->member[i] = d;
    m->live[i] = true;
    m->synced[i] = synced;
}

static struct mirror *start(const struct header *h, struct block_dev *a, bool a_synced, struct block_dev *b, bool b_synced)
{
    struct mirror *m = mirrors;
    while (m < mirrors + MIRRORS && m->running)
        m++;
    if (m == mirrors + MIRRORS)
        return NULL;
    bool first = m->chunk == NULL;
    if (first)
    {
        m->dev = (struct block_dev){ .lock = SPINLOCK_INIT, .read = mirror_read, .write = mirror_write, .flush = mirror_flush, .trim = mirror_trim, .max_trim = 1 << 21,
                                     .max_write = BLOCK_WRITE_MAX, .priv = m };
        ksnprintf(m->dev.name, sizeof(m->dev.name), "md%d", (int)(m - mirrors));
        m->lock = (struct mutex)MUTEX_INIT;
        m->sleep_lock = (spinlock_t)SPINLOCK_INIT;
        m->wq = (struct waitq)WAITQ_INIT;
        m->chunk = kmalloc(BLOCK_WRITE_MAX);
    }
    block_forget(a);
    if (b != NULL)
        block_forget(b);
    mutex_lock(&m->lock);
    memcpy(m->uuid, h->uuid, 16);
    memcpy(m->dev.guid, h->uuid, 16);
    m->gen = h->gen;
    m->before = h->before;
    m->alone = h->alone;
    m->dev.sector_size = h->sector_size;
    m->dev.sectors = h->sectors;
    m->dirty = false;
    m->copied = 0;
    m->live[0] = m->live[1] = m->synced[0] = m->synced[1] = false;
    m->member[1] = NULL;
    take(m, 0, a, a_synced);
    if (b != NULL)
        take(m, 1, b, b_synced);
    else if (!m->alone) // the other one may come back, with the number both had
        new_gen(m, true);
    int err = write_headers(m);
    m->running = err == 0;
    if (err < 0)
        for (int i = 0; i < 2; i++)
            if (m->member[i] != NULL)
                block_set_mounted(m->member[i], false);
    mutex_unlock(&m->lock);
    if (err < 0)
    {
        m->dev.sectors = 0;
        return NULL;
    }
    kprintf("%s: %s and %s%s\n", m->dev.name, a->name, b != NULL ? b->name : "nothing else: its other half is missing",
            b != NULL && a_synced != b_synced ? ", copying from one to the other" : "");
    if (first)
    {
        block_register(&m->dev);
        thread_create("mirror", mirror_thread, m, 0);
    }
    else
        block_rescan(&m->dev);
    poke(m);
    return m;
}

static void scan(void)
{
    for (struct block_dev *a = block_devices(); a != NULL; a = a->next)
    {
        struct header ha, hb;
        if (!usable(a) || !read_header(a, &ha))
            continue;
        struct mirror *running = NULL;
        for (int i = 0; i < MIRRORS; i++)
            if (mirrors[i].running && memcmp(mirrors[i].uuid, ha.uuid, 16) == 0)
                running = &mirrors[i];
        if (running != NULL)
        {
            kprintf("%s: %s belongs to it too: mirror add gives it a new copy\n", running->dev.name, a->name);
            continue;
        }
        struct block_dev *b = a->next;
        while (b != NULL && !(usable(b) && read_header(b, &hb) && memcmp(ha.uuid, hb.uuid, 16) == 0 && ha.sectors == hb.sectors))
            b = b->next;
        bool sa = ha.synced, sb = b != NULL && hb.synced;
        const struct header *h = &ha;
        struct block_dev *first = a;
        if (b != NULL && ha.gen == hb.gen)
        {
            if (sa && sb && (ha.dirty || hb.dirty))
                sb = false;
        }
        else if (b != NULL && sa && ha.before == hb.gen)
            sb = false;
        else if (b != NULL && sb && hb.before == ha.gen)
            sa = false, h = &hb;
        else if (b != NULL)
        {
            kprintf("mirror: %s and %s were both used without the other: %s counts, mirror add gives the other one a new copy\n",
                    a->name, b->name, sa ? a->name : b->name);
            if (!sa)
                first = b, h = &hb, sa = sb;
            b = NULL;
        }
        if (!sa && !sb)
        {
            kprintf("mirror: %s has no full copy, and the one with it is missing\n", a->name);
            continue;
        }
        start(h, first, sa, b, sb);
    }
}

void mirror_scan(void)
{
    mutex_lock(&mirrors_lock);
    scan();
    mutex_unlock(&mirrors_lock);
}

struct block_dev *mirror_of(struct block_dev *member)
{
    for (int i = 0; i < MIRRORS; i++)
        for (int k = 0; k < 2; k++)
            if (mirrors[i].running && mirrors[i].member[k] == member && mirrors[i].live[k])
                return &mirrors[i].dev;
    return NULL;
}

static bool in_use(struct mirror *m)
{
    return block_mounted(&m->dev);
}

static int64_t create(struct block_dev *a, struct block_dev *b)
{
    if (!usable(a) || !usable(b))
        return -EBUSY;
    if (a == b || a->sector_size != b->sector_size || a->sector_size < 512 || a->parent == b || b->parent == a)
        return -EINVAL;
    struct header h = { .gen = random_u64(), .sector_size = a->sector_size, .sectors = (a->sectors < b->sectors ? a->sectors : b->sectors) - skip_of(a) };
    for (int i = 0; i < 2; i++)
    {
        uint64_t r = random_u64();
        memcpy(h.uuid + 8 * i, &r, 8);
    }
    block_forget(a);
    block_forget(b);
    if (clear_front(a) < 0 || clear_front(b) < 0)
        return -EIO;
    struct mirror *m = start(&h, a, true, b, false);
    return m == NULL ? -EIO : m - mirrors;
}

static int64_t remove_member(struct mirror *m, struct block_dev *d)
{
    mutex_lock(&m->lock);
    int64_t err = -EINVAL;
    for (int i = 0; i < 2; i++)
        if (m->running && d != NULL && m->member[i] == d)
        {
            err = m->live[i] ? lost(m, i, "was taken out") : 0;
            if (err == 0)
            {
                block_set_mounted(d, false);
                m->member[i] = NULL;
            }
            else if (m->live[i])
                err = -EBUSY; // the last one with the data
        }
    mutex_unlock(&m->lock);
    return err;
}

static int64_t add_member(struct mirror *m, struct block_dev *d)
{
    if (!m->running)
        return -EINVAL;
    for (int i = 0; i < 2; i++)
        if (m->member[i] == d && !m->live[i]) // the lost one again
            remove_member(m, d);
    if (!usable(d))
        return -EBUSY;
    if (d->sector_size != m->dev.sector_size || d->sectors - skip_of(d) < m->dev.sectors)
        return -ENOSPC;
    if (m->live[0] && m->live[1])
        return -EEXIST; // before anything of d is gone
    block_forget(d);
    mutex_lock(&m->lock);
    int i = m->live[0] ? 1 : 0;
    int64_t err = m->live[i] ? -EEXIST : clear_front(d);
    if (err == 0)
    {
        if (m->member[i] != NULL)
            block_set_mounted(m->member[i], false);
        m->copied = 0;
        take(m, i, d, false);
        err = write_headers(m);
    }
    mutex_unlock(&m->lock);
    poke(m);
    return err;
}

static int64_t stop(struct mirror *m)
{
    if (!m->running)
        return -EINVAL;
    if (in_use(m))
        return -EBUSY;
    block_forget(&m->dev);
    mutex_lock(&m->lock);
    settle(m);
    m->running = false;
    __atomic_store_n(&m->dev.sectors, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < 2; i++)
        if (m->member[i] != NULL)
        {
            block_set_mounted(m->member[i], false);
            m->member[i] = NULL;
            m->live[i] = m->synced[i] = false;
        }
    mutex_unlock(&m->lock);
    for (struct block_dev *p = block_devices(); p != NULL; p = p->next)
        if (p->parent == &m->dev)
            p->sectors = 0;
    return 0;
}

int64_t mirror_control(struct block_dev *d, const struct sys_mirror *what)
{
    char name[sizeof(what->name) + 1] = "";
    memcpy(name, what->name, sizeof(what->name));
    struct block_dev *other = name[0] != '\0' ? block_find(name) : NULL;
    struct mirror *m = mirror_by(d);
    mutex_lock(&mirrors_lock);
    int64_t r = -EINVAL;
    if (what->op == SYS_MIRROR_CREATE && m == NULL)
        r = other != NULL ? create(d, other) : -ENODEV;
    else if (what->op == SYS_MIRROR_START)
        scan(), r = 0;
    else if (what->op == SYS_MIRROR_ADD && m != NULL)
        r = other != NULL ? add_member(m, other) : -ENODEV;
    else if (what->op == SYS_MIRROR_REMOVE && m != NULL)
        r = other != NULL ? remove_member(m, other) : -ENODEV;
    else if (what->op == SYS_MIRROR_STOP && m != NULL)
        r = stop(m);
    mutex_unlock(&mirrors_lock);
    return r;
}

void mirror_settle(void)
{
    for (int i = 0; i < MIRRORS; i++)
        if (mirrors[i].running)
        {
            mutex_lock(&mirrors[i].lock);
            if (mirrors[i].dirty)
                settle(&mirrors[i]);
            mutex_unlock(&mirrors[i].lock);
        }
}

size_t mirror_format(char *buf, size_t size)
{
    size_t n = 0;
    if (size > 0)
        buf[0] = '\0';
    for (struct mirror *m = mirrors; m < mirrors + MIRRORS; m++)
    {
        if (!m->running)
            continue;
        n += ksnprintf(buf + (n < size ? n : size), n < size ? size - n : 0, "%s %lu MiB", m->dev.name, m->dev.sectors * m->dev.sector_size >> 20);
        for (int i = 0; i < 2; i++)
        {
            struct block_dev *d = m->member[i];
            char state[24];
            ksnprintf(state, sizeof(state), "copying %lu%%", m->copied * 100 / m->dev.sectors);
            n += ksnprintf(buf + (n < size ? n : size), n < size ? size - n : 0, " %s: %s%s", d != NULL ? d->name : "-",
                           d == NULL ? "missing" : !m->live[i] ? "failed" : m->synced[i] ? "good" : state, i == 0 ? "," : "\n");
        }
    }
    return n;
}
