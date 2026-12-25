#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "drivers/pci.h"
#include "drivers/block.h"
#include "drivers/virtio.h"
#include "core/kprintf.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"

// virtio-blk over modern virtio-pci (device 1af4:1042; QEMU: disable-legacy=on).
// One split queue, one request in flight, data through bounce pages.

#define PAGES           (BLOCK_WRITE_MAX / PAGE_SIZE) // bounce pages: the longest command
#define QSIZE           16      // a request takes 2 descriptors and one per page of data

#define REQ_IN          0       // read
#define REQ_OUT         1       // write
#define REQ_FLUSH       4
#define REQ_DISCARD     11
#define F_DISCARD       (1u << 13) // M59b: it wants to know what is no longer needed
#define CFG_MAX_DISCARD 36      // sectors in one REQ_DISCARD
#define F_FLUSH         (1u << 9) // the feature: it has a cache, and REQ_FLUSH

struct req  { uint32_t type, reserved; uint64_t sector; };

// the request header and status share the queue's page, after the rings
#define OFF_REQ         2048
#define OFF_STATUS      (OFF_REQ + sizeof(struct req))

struct vblk {
    struct block_dev dev;       // first, so a block_dev * is a vblk *
    volatile uint16_t *notify;
    uint64_t ring_phys, bounce_phys[PAGES];
    uint8_t *ring;
    uint16_t avail_idx, used_seen;
};

#define MAX_DEVS 4
static struct vblk *devs[MAX_DEVS];
static int ndevs;

static void vblk_irq(void)
{
    for (int i = 0; i < ndevs; i++)
    {
        struct vblk *v = devs[i];
        spin_lock(&v->dev.lock);
        if (*virtq_used_idx(v->ring) != v->used_seen)
        {
            v->used_seen = *virtq_used_idx(v->ring);
            v->dev.done = true;
            wake_all(&v->dev.wq);
        }
        spin_unlock(&v->dev.lock);
    }
}

// one request: buf goes there or comes from there (REQ_IN)
static int vblk_request(struct block_dev *d, uint32_t type, uint64_t lba, void *buf, uint32_t bytes)
{
    struct vblk *v = (struct vblk *)d;
    bool write = type != REQ_IN;
    kassert(bytes <= PAGES * PAGE_SIZE);

    block_begin(d);
    for (uint32_t at = 0; write && at < bytes; at += PAGE_SIZE)
        memcpy(PHYS_TO_VIRT(v->bounce_phys[at / PAGE_SIZE]), (uint8_t *)buf + at, bytes - at < PAGE_SIZE ? bytes - at : PAGE_SIZE);

    struct req *r = (struct req *)(v->ring + OFF_REQ);
    *r = (struct req){ .type = type, .sector = lba };
    volatile uint8_t *status = v->ring + OFF_STATUS;
    *status = 0xFF;

    volatile struct virtq_desc *desc = (volatile struct virtq_desc *)v->ring;
    desc[0] = (struct virtq_desc){ v->ring_phys + OFF_REQ, sizeof(struct req), VIRTQ_DESC_NEXT, 1 };
    uint16_t k = 1;
    for (uint32_t at = 0; at < bytes; at += PAGE_SIZE, k++)
        desc[k] = (struct virtq_desc){ v->bounce_phys[at / PAGE_SIZE], bytes - at < PAGE_SIZE ? bytes - at : PAGE_SIZE,
                                       VIRTQ_DESC_NEXT | (write ? 0 : VIRTQ_DESC_WRITE), k + 1 };
    desc[k] = (struct virtq_desc){ v->ring_phys + OFF_STATUS, 1, VIRTQ_DESC_WRITE, 0 };

    uint64_t flags = spin_lock_irqsave(&d->lock);
    d->done = false;
    virtq_avail_ring(v->ring)[v->avail_idx % QSIZE] = 0; // the chain starts at descriptor 0
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // descriptors visible before the index
    *virtq_avail_idx(v->ring) = ++v->avail_idx;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *v->notify = 0; // queue 0
    spin_unlock_irqrestore(&d->lock, flags);

    block_wait(d);
    int err = *status == 0 ? 0 : -EIO;
    for (uint32_t at = 0; err == 0 && !write && at < bytes; at += PAGE_SIZE)
        memcpy((uint8_t *)buf + at, PHYS_TO_VIRT(v->bounce_phys[at / PAGE_SIZE]), bytes - at < PAGE_SIZE ? bytes - at : PAGE_SIZE);
    block_end(d);
    return err;
}

static int vblk_read(struct block_dev *d, uint64_t lba, uint32_t count, void *buf)
{
    return vblk_request(d, REQ_IN, lba, buf, count * d->sector_size);
}

static int vblk_write(struct block_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    return vblk_request(d, REQ_OUT, lba, (void *)buf, count * d->sector_size);
}

static int vblk_flush(struct block_dev *d)
{
    return vblk_request(d, REQ_FLUSH, 0, NULL, 0);
}

static int vblk_trim(struct block_dev *d, uint64_t lba, uint32_t count)
{
    struct { uint64_t sector; uint32_t count, flags; } range = { lba, count, 0 };
    return vblk_request(d, REQ_DISCARD, 0, &range, sizeof(range));
}

static int vblk_probe(struct pci_device *pd)
{
    struct virtio vio;
    // F_FLUSH: without it QEMU must assume that nobody flushes and syncs its file after every single write (20 ms each)
    static const uint32_t wanted[] = { F_FLUSH | F_DISCARD, F_FLUSH, 0 };
    uint32_t have = 0;
    bool started = false;
    for (int i = 0; ndevs < MAX_DEVS && !started && i < 3; i++) // the irq handler serves MAX_DEVS
        started = virtio_start(pd, &vio, have = wanted[i]) == 0;
    if (!started)
        return -1;
    if (pci_enable_irq(pd, vblk_irq) < 0)
        return -1;

    struct vblk *v = kmalloc(sizeof(*v));
    *v = (struct vblk){ .dev = { .lock = SPINLOCK_INIT, .sector_size = 512, .read = vblk_read, .write = vblk_write, .max_write = BLOCK_WRITE_MAX, .flush = have & F_FLUSH ? vblk_flush : NULL } };
    v->ring_phys = pmm_alloc();
    for (uint64_t i = 0; i < PAGES; i++)
        v->bounce_phys[i] = pmm_alloc();
    v->ring = PHYS_TO_VIRT(v->ring_phys);
    v->dev.sectors = *(volatile uint64_t *)vio.device; // capacity, always in 512-byte sectors
    v->dev.max_trim = have & F_DISCARD ? *(volatile uint32_t *)(vio.device + CFG_MAX_DISCARD) : 0;
    v->dev.trim = v->dev.max_trim != 0 ? vblk_trim : NULL;

    v->notify = virtio_queue(&vio, 0, QSIZE, v->ring_phys);
    if (v->notify == NULL)
        return -1; // shortcut: the pages and irq stay allocated
    virtio_ready(&vio);

    v->dev.name[0] = 'v';
    v->dev.name[1] = 'd';
    v->dev.name[2] = 'a' + ndevs;
    devs[ndevs++] = v;
    pd->priv = v;
    block_register(&v->dev);
    return 0;
}

static const struct pci_id vblk_ids[] = { { 0x1af4, 0x1042, PCI_ANY, PCI_ANY }, { 0 } };
const struct pci_driver virtio_blk_driver = { "virtio-blk", vblk_ids, vblk_probe };
