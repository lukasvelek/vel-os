#include "mm/swap.h"
#include "arch/x86_64/cpu.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "drivers/block.h"
#include "drivers/timer.h"
#include "fs/pcache.h"
#include "fs/procfs.h"
#include "fs/vfs.h"
#include "lib/aes.h"
#include "lib/lz4.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/uspace.h"
#include "mm/vmm.h"

// shortcut: one swap device; a list with priorities when somebody has two disks for it
static struct block_dev *dev;      // NULL while on: compressed in memory only ("ram")
static struct vnode *file;         // a swap file on dev, held; NULL: all of dev
static uint64_t *sectors;          // and where each of its pages is on dev
static uint32_t *packed;           // per slot: where it lies compressed in memory (pool_put); 0: on dev
static struct xts xts;
static uint16_t *refs;      // per slot (a page): how many page table entries name it; slot 0 is never used
static uint64_t nslots, used, hint;
static bool active;         // slots may be handed out
static spinlock_t lock = SPINLOCK_INIT_LEVEL(LOCK_PMM);
static struct mutex switching = MUTEX_INIT; // swapon and swapoff, one at a time
static uint64_t written;    // pages written out so far: swap_wait's sign of progress
static bool failed;         // the last round found nothing to write out

#define MAX_SLOTS (1ULL << 24) // 64 GiB
#define LOW_PAGES  6144        // 24 MiB: start writing out (the kernel's reserve is 8 MiB, pmm.c)
#define HIGH_PAGES 10240       // 40 MiB: enough
#define RUN (BLOCK_WRITE_MAX / PAGE_SIZE)
static uint8_t *bounce;        // RUN pages, encrypted, on their way out; only the reclaim thread uses it

// ---- compressed pages in memory, in front of the disk ----
//
// A page of the pool starts with a struct pool_page and holds n pieces of equal size; a page that LZ4 brings under half goes
// into the smallest piece that fits. Named by its physical page number << 4 | piece.
// shortcut: what is in the pool stays until somebody wants it, so once it is full new pages go to the disk though older ones
// in the pool may be idler; write the oldest out when that shows in a measurement
struct pool_page { struct pool_page *prev, *next; uint32_t n, used; };
#define POOL_SPACE (PAGE_SIZE - sizeof(struct pool_page))
#define POOL_PIECES 15
static struct pool_page *partly[POOL_PIECES + 1]; // by n: those with a free piece
static spinlock_t pool_lock = SPINLOCK_INIT_LEVEL(LOCK_PMM);
static uint64_t pool_pages, pool_count, pool_max;

static void pool_link(struct pool_page *g)
{
    g->prev = NULL;
    g->next = partly[g->n];
    if (g->next != NULL)
        g->next->prev = g;
    partly[g->n] = g;
}

static void pool_unlink(struct pool_page *g)
{
    if (g->prev != NULL)
        g->prev->next = g->next;
    else
        partly[g->n] = g->next;
    if (g->next != NULL)
        g->next->prev = g->prev;
}

static uint8_t *pool_piece(uint32_t name, uint32_t *size)
{
    struct pool_page *g = PHYS_TO_VIRT((uint64_t)(name >> 4) * PAGE_SIZE);
    *size = POOL_SPACE / g->n;
    return (uint8_t *)(g + 1) + (name & 15) * *size;
}

// a compressed copy of the page at phys; 0: it doesn't compress well, or the pool is full
static uint32_t pool_put(uint64_t phys)
{
    static uint8_t buf[POOL_SPACE / 2]; // only the reclaim thread comes here
    size_t len = pool_max == 0 ? 0 : lz4_pack(PHYS_TO_VIRT(phys), PAGE_SIZE, buf, sizeof(buf));
    if (len == 0)
        return 0;
    uint32_t n = POOL_SPACE / len < POOL_PIECES ? POOL_SPACE / len : POOL_PIECES;
    uint64_t flags = spin_lock_irqsave(&pool_lock);
    struct pool_page *g = partly[n];
    if (g == NULL)
    {
        bool room = pool_pages < pool_max;
        spin_unlock_irqrestore(&pool_lock, flags);
        uint64_t page = room ? pmm_alloc_user() : 0;
        if (page == 0 || page / PAGE_SIZE >= 1u << 28)
        {
            if (page != 0)
                pmm_free(page);
            return 0;
        }
        g = PHYS_TO_VIRT(page);
        *g = (struct pool_page){ .n = n };
        flags = spin_lock_irqsave(&pool_lock);
        pool_pages++;
        pool_link(g);
    }
    uint32_t i = (uint32_t)__builtin_ctz(~g->used);
    g->used |= 1u << i;
    pool_count++;
    if (g->used == (1u << n) - 1)
        pool_unlink(g);
    spin_unlock_irqrestore(&pool_lock, flags);
    uint32_t name = (uint32_t)(DIRECT_TO_PHYS(g) / PAGE_SIZE) << 4 | i, size;
    memcpy(pool_piece(name, &size), buf, len);
    return name;
}

static void pool_free(uint32_t name)
{
    struct pool_page *g = PHYS_TO_VIRT((uint64_t)(name >> 4) * PAGE_SIZE);
    uint64_t flags = spin_lock_irqsave(&pool_lock);
    if (g->used == (1u << g->n) - 1)
        pool_link(g);
    g->used &= ~(1u << (name & 15));
    pool_count--;
    bool empty = g->used == 0;
    if (empty)
        pool_unlink(g), pool_pages--;
    spin_unlock_irqrestore(&pool_lock, flags);
    if (empty)
        pmm_free(DIRECT_TO_PHYS(g));
}

uint64_t swap_packed_pages(void) { return __atomic_load_n(&pool_count, __ATOMIC_RELAXED); }
uint64_t swap_pool_pages(void)   { return __atomic_load_n(&pool_pages, __ATOMIC_RELAXED); }

bool swap_active(void)          { return __atomic_load_n(&active, __ATOMIC_ACQUIRE); }
uint64_t swap_total_pages(void) { return swap_active() ? nslots - 1 : 0; }
uint64_t swap_free_pages(void)  { return swap_active() ? nslots - 1 - __atomic_load_n(&used, __ATOMIC_RELAXED) : 0; }

uint64_t swap_slot_new(void)
{
    uint64_t flags = spin_lock_irqsave(&lock), slot = 0;
    for (uint64_t i = 0; active && used < nslots - 1 && i < nslots && slot == 0; i++)
    {
        uint64_t s = (hint + i) % nslots;
        if (s != 0 && refs[s] == 0)
            slot = s;
    }
    if (slot != 0)
    {
        refs[slot] = 1;
        used++;
        hint = slot + 1; // neighbours go out in one command
    }
    spin_unlock_irqrestore(&lock, flags);
    return slot;
}

void swap_slot_ref(uint64_t slot)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    kassert(slot < nslots && refs[slot] > 0 && refs[slot] < UINT16_MAX);
    refs[slot]++;
    spin_unlock_irqrestore(&lock, flags);
}

void swap_slot_put(uint64_t slot)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    kassert(slot < nslots && refs[slot] > 0);
    uint32_t name = 0;
    if (--refs[slot] == 0)
    {
        used--;
        name = packed[slot];
        packed[slot] = 0;
    }
    spin_unlock_irqrestore(&lock, flags);
    if (name != 0)
        pool_free(name);
}

static uint64_t sector_of(uint64_t slot)
{
    return file != NULL ? sectors[slot] : slot * (PAGE_SIZE / dev->sector_size);
}

bool swap_read(uint64_t slot, uint64_t phys)
{
    if (packed[slot] != 0) // it stays while the caller's page table entry names the slot
    {
        uint32_t size;
        const uint8_t *piece = pool_piece(packed[slot], &size);
        return lz4_unpack(piece, size, PHYS_TO_VIRT(phys), PAGE_SIZE) == 0;
    }
    // shortcut: one page a fault; its neighbours with it when sequential reads from a slow disk matter
    if (block_direct(dev, sector_of(slot), PAGE_SIZE / dev->sector_size, PHYS_TO_VIRT(phys), false) != 0)
        return false;
    xts_crypt(&xts, slot, PHYS_TO_VIRT(phys), PAGE_SIZE, true);
    return true;
}

// writes the n pages, whose slots follow each other, in one command
static bool write_run(const struct vmm_swapped *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
    {
        memcpy(bounce + i * PAGE_SIZE, PHYS_TO_VIRT(p[i].phys), PAGE_SIZE);
        xts_crypt(&xts, p[i].slot, bounce + i * PAGE_SIZE, PAGE_SIZE, false);
    }
    uint32_t per = PAGE_SIZE / dev->sector_size;
    return block_direct(dev, sector_of(p->slot), n * per, bounce, true) == 0;
}

#define BATCH 64

// writes out idle pages of p, whose address space is the current one, until want of them went; returns how many did
static uint64_t shrink(struct process *p, uint64_t want)
{
    static struct vmm_swapped out[BATCH]; // one reclaim thread
    static struct vmm_pin pins[64];
    struct uspace *us = &p->mem;
    uint32_t run_max = dev == NULL ? 0 : (dev->max_write != 0 ? dev->max_write : dev->parent != NULL && dev->parent->max_write != 0 ? dev->parent->max_write : PAGE_SIZE) / PAGE_SIZE;
    uint64_t done = 0;
    mutex_lock(&us->lock);
    for (struct vm_area *a = us->areas; a != NULL && done < want; a = a->next)
        for (uint64_t at = a->shared || a->locked ? a->end : a->start; at < a->end && done < want; at += 2 << 20)
        {
            uint64_t end = a->end - at < 2 << 20 ? a->end : at + (2 << 20);
            // buffers of system calls in progress stay: the kernel touches them without expecting a fault
            int npins = process_pins(p, pins, 64);
            if (npins < 0)
                goto unlock;
            for (;;)
            {
                uint32_t n = vmm_swap_take(at, end, pins, npins, out, BATCH);
                for (uint32_t i = 0; i < n; i++)
                    packed[out[i].slot] = pool_put(out[i].phys); // the slot is ours: its entry is waiting at us->lock
                for (uint32_t i = 0, len; i < n; i += len)
                {
                    bool in_pool = packed[out[i].slot] != 0;
                    len = 1;
                    // compressed ones in between are written too: a few more bytes, but one command instead of many
                    for (uint32_t k = 1; !in_pool && i + k < n && k < run_max && out[i + k].slot == out[i].slot + k
                                         && sector_of(out[i + k].slot) == sector_of(out[i].slot) + k * (PAGE_SIZE / dev->sector_size); k++)
                        if (packed[out[i + k].slot] == 0)
                            len = k + 1;
                    bool ok = in_pool || (dev != NULL && write_run(&out[i], len));
                    for (uint32_t k = i; k < i + len; k++)
                        if (ok)
                            pmm_free(out[k].phys), done++;
                        else // as it was; the process waits at us->lock meanwhile, if it wants the page
                            vmm_swap_undo(&out[k]);
                    if (ok)
                        __atomic_fetch_add(&written, len, __ATOMIC_RELEASE);
                    if (!ok && dev != NULL)
                        kprintf("swap: %s: a write failed\n", dev->name);
                }
                if (n < BATCH || done >= want)
                    break;
            }
        }
unlock:
    mutex_unlock(&us->lock);
    return done;
}

// Keeps some memory free: page cache pages nothing maps first, while there are many, then idle pages of the processes, in
// turns. A page counts as idle when it was not touched since the last visit (its accessed bit).
static void reclaim_thread(void *arg)
{
    (void)arg;
    int64_t pid = 0; // where the last round stopped
    uint32_t dry = 0;
    for (;;)
    {
        timer_sleep_ms(pmm_free_pages() < LOW_PAGES ? 1 : 20);
        if (!swap_active() || pmm_free_pages() >= LOW_PAGES)
            continue;
        if (pcache_pages() > pmm_usable_pages() / 16 && pcache_evict() > 0 && pmm_free_pages() >= HIGH_PAGES)
            continue;
        uint64_t done = 0;
        mutex_lock(&switching); // the device stays; a swapoff in progress wants nothing more out
        for (int turns = 0; swap_active() && turns < 2 * PROCESS_INFO_MAX && pmm_free_pages() < HIGH_PAGES; turns++)
        {
            struct process *p = process_next(&pid); // it can't exit or run another program until process_leave
            if (p == NULL)
            {
                bool all = pid == 0 || turns > 0;
                pid = 0;
                if (all)
                    break; // once round, or none at all
                continue;
            }
            thread_set_cr3(process_address_space(p));
            done += shrink(p, HIGH_PAGES - LOW_PAGES);
            thread_set_cr3(vmm_kernel_pml4());
            process_leave(p);
        }
        mutex_unlock(&switching);
        dry = done > 0 ? 0 : dry + 1;
        __atomic_store_n(&failed, dry > 4, __ATOMIC_RELEASE); // twice round clears every accessed bit and takes the rest
    }
}

bool swap_wait(void)
{
    if (!swap_active())
        return false;
    uint64_t before = __atomic_load_n(&written, __ATOMIC_ACQUIRE);
    // shortcut: no measure of a machine that does nothing but swap; it goes on slowly until swap is full
    for (int i = 0; i < 5000; i++) // 10 s: a slow disk, not a stuck one
    {
        timer_sleep_ms(2);
        if (__atomic_load_n(&written, __ATOMIC_ACQUIRE) != before)
            return true;
        if (__atomic_load_n(&failed, __ATOMIC_ACQUIRE) || !swap_active() || swap_free_pages() == 0)
            return false;
    }
    return false;
}

// finds what path names: dev, file and sectors, and how many pages it has
static int64_t open_backing(const char *path, uint64_t *pages)
{
    if (strcmp(path, "ram") == 0)
        return *pages = pmm_usable_pages() / 2, 0;
    if (strncmp(path, "/dev/", 5) == 0)
    {
        struct block_dev *d = block_find(path + 5);
        if (d == NULL)
            return -ENODEV;
        if (block_mounted(d))
            return -EBUSY;
        block_set_mounted(d, true); // nobody else writes there
        *pages = d->sectors / (PAGE_SIZE / d->sector_size);
        dev = d;
        return 0;
    }
    struct vnode *n = vfs_lookup(path);
    if (n == NULL)
        return -ENOENT;
    uint64_t count = n->size / PAGE_SIZE;
    int64_t err = n->type != VFS_FILE || n->ops->swap_file == NULL || count < 16 ? -EINVAL : 0;
    if (count > MAX_SLOTS)
        count = MAX_SLOTS;
    if (err == 0)
    {
        sectors = kmalloc(count * sizeof(*sectors));
        err = n->ops->swap_file(n, &dev, sectors, count);
    }
    if (err < 0)
    {
        kfree(sectors);
        sectors = NULL;
        dev = NULL;
        vfs_put(n);
        return err;
    }
    file = n;
    *pages = count;
    return 0;
}

static void close_backing(void)
{
    if (file != NULL)
    {
        file->ops->swap_file(file, NULL, NULL, 0);
        vfs_put(file);
        kfree(sectors);
    }
    else if (dev != NULL)
        block_set_mounted(dev, false);
    dev = NULL;
    file = NULL;
    sectors = NULL;
}

int64_t swap_on(const char *path)
{
    static bool started;
    if (!aes_selftest())
        return -EIO;
    mutex_lock(&switching);
    uint64_t n = 0;
    int64_t err = nslots != 0 ? -EBUSY : open_backing(path, &n);
    if (err == 0 && n < 16)
    {
        close_backing();
        err = -EINVAL;
    }
    if (err == 0)
    {
        block_sync();               // nothing written before arrives later
        n = n < MAX_SLOTS ? n : MAX_SLOTS;
        refs = kmalloc(n * sizeof(*refs));
        memset(refs, 0, n * sizeof(*refs));
        packed = kmalloc(n * sizeof(*packed));
        memset(packed, 0, n * sizeof(*packed));
        if (bounce == NULL)
            bounce = kmalloc(BLOCK_WRITE_MAX);
        pool_max = cmdline_has("nozswap") ? 0 : pmm_usable_pages() / 4;
        uint64_t key[8];
        for (int i = 0; i < 8; i++)
            key[i] = random_u64();
        xts_set_key(&xts, (uint8_t *)key, 32);
        memset(key, 0, sizeof(key));
        __asm__ volatile ("" : : "r"(key) : "memory"); // the wipe stays
        used = 0;
        hint = 1;
        failed = false;
        nslots = n;
        __atomic_store_n(&active, true, __ATOMIC_RELEASE);
        if (!started)
            thread_create("reclaim", reclaim_thread, NULL, 0);
        started = true;
        kprintf("swap: %lu MiB on %s, %s\n", nslots * PAGE_SIZE >> 20, path, dev != NULL ? "encrypted" : "compressed");
    }
    mutex_unlock(&switching);
    return err;
}

int64_t swap_off(void)
{
    mutex_lock(&switching);
    if (nslots == 0)
    {
        mutex_unlock(&switching);
        return -EINVAL;
    }
    __atomic_store_n(&active, false, __ATOMIC_RELEASE); // no new slots
    int64_t err = 0, pid = 0;
    // a process may fork while we go round, so until none is left; one that is ending needs a moment
    for (int tries = 0; __atomic_load_n(&used, __ATOMIC_ACQUIRE) != 0 && err == 0 && tries < 1000;)
    {
        struct process *p = process_next(&pid);
        if (p == NULL)
        {
            pid = 0;
            tries++;
            timer_sleep_ms(5);
            continue;
        }
        uint64_t old = thread_current_process() != NULL ? process_address_space(thread_current_process()) : vmm_kernel_pml4();
        thread_set_cr3(process_address_space(p));
        if (!uspace_swap_in(&p->mem))
            err = -ENOMEM;
        thread_set_cr3(old);
        process_leave(p);
    }
    if (err == 0 && used != 0)
        err = -EBUSY;
    if (err == 0)
    {
        nslots = 0;
        close_backing();
        kfree(refs);
        kfree(packed);
        refs = NULL;
        packed = NULL;
        memset(&xts, 0, sizeof(xts));
    }
    else
        __atomic_store_n(&active, true, __ATOMIC_RELEASE);
    mutex_unlock(&switching);
    return err;
}
