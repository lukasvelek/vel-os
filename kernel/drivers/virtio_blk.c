#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "drivers/pci.h"
#include "drivers/block.h"
#include "core/kprintf.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"

// virtio-blk over modern virtio-pci (virtio 1.x, device 1af4:1042; QEMU: disable-legacy=on).
// One split queue, one request in flight, data through a bounce page.

#define CAP_VENDOR      0x09
#define CFG_COMMON      1
#define CFG_NOTIFY      2
#define CFG_DEVICE      4

// common configuration registers
#define C_DFSELECT      0x00
#define C_DF            0x04
#define C_GFSELECT      0x08
#define C_GF            0x0C
#define C_MSIX_CONFIG   0x10
#define C_STATUS        0x14
#define C_Q_SELECT      0x16
#define C_Q_SIZE        0x18
#define C_Q_MSIX        0x1A
#define C_Q_ENABLE      0x1C
#define C_Q_NOTIFY_OFF  0x1E
#define C_Q_DESC        0x20
#define C_Q_DRIVER      0x28
#define C_Q_DEVICE      0x30

#define S_ACKNOWLEDGE   1
#define S_DRIVER        2
#define S_DRIVER_OK     4
#define S_FEATURES_OK   8

#define NO_VECTOR       0xFFFF
#define QSIZE           16      // we use 3 descriptors; the rest are spare

#define DESC_NEXT       1
#define DESC_WRITE      2       // the device writes this buffer

#define REQ_IN          0       // read
#define REQ_OUT         1       // write

struct desc { uint64_t addr; uint32_t len; uint16_t flags, next; };
struct req  { uint32_t type, reserved; uint64_t sector; };

// one page: descriptors at 0, avail ring at 256, used ring at 512, request header and status at 2048
#define OFF_AVAIL       256
#define OFF_USED        512
#define OFF_REQ         2048
#define OFF_STATUS      (OFF_REQ + sizeof(struct req))

struct vblk {
    struct block_dev dev;       // first, so a block_dev * is a vblk *
    volatile uint8_t *common;
    volatile uint16_t *notify;
    uint64_t ring_phys, bounce_phys;
    uint8_t *ring, *bounce;
    uint16_t avail_idx, used_seen;
};

#define MAX_DEVS 4
static struct vblk *devs[MAX_DEVS];
static int ndevs;

#define avail_idx_ptr(v) ((volatile uint16_t *)((v)->ring + OFF_AVAIL + 2))
#define avail_ring(v)    ((volatile uint16_t *)((v)->ring + OFF_AVAIL + 4))
#define used_idx_ptr(v)  ((volatile uint16_t *)((v)->ring + OFF_USED + 2))

static void vblk_irq(void)
{
    for (int i = 0; i < ndevs; i++)
    {
        struct vblk *v = devs[i];
        spin_lock(&v->dev.lock);
        if (*used_idx_ptr(v) != v->used_seen)
        {
            v->used_seen = *used_idx_ptr(v);
            v->dev.done = true;
            wake_all(&v->dev.wq);
        }
        spin_unlock(&v->dev.lock);
    }
}

static int vblk_rw(struct block_dev *d, uint64_t lba, uint32_t count, void *buf, bool write)
{
    struct vblk *v = (struct vblk *)d;
    uint32_t bytes = count * d->sector_size;
    kassert(bytes <= PAGE_SIZE);

    block_begin(d);
    if (write)
        memcpy(v->bounce, buf, bytes);

    struct req *r = (struct req *)(v->ring + OFF_REQ);
    *r = (struct req){ .type = write ? REQ_OUT : REQ_IN, .sector = lba };
    volatile uint8_t *status = v->ring + OFF_STATUS;
    *status = 0xFF;

    volatile struct desc *desc = (volatile struct desc *)v->ring;
    desc[0] = (struct desc){ v->ring_phys + OFF_REQ, sizeof(struct req), DESC_NEXT, 1 };
    desc[1] = (struct desc){ v->bounce_phys, bytes, DESC_NEXT | (write ? 0 : DESC_WRITE), 2 };
    desc[2] = (struct desc){ v->ring_phys + OFF_STATUS, 1, DESC_WRITE, 0 };

    uint64_t flags = spin_lock_irqsave(&d->lock);
    d->done = false;
    avail_ring(v)[v->avail_idx % QSIZE] = 0; // the chain starts at descriptor 0
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // descriptors visible before the index
    *avail_idx_ptr(v) = ++v->avail_idx;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *v->notify = 0; // queue 0
    spin_unlock_irqrestore(&d->lock, flags);

    block_wait(d);
    int err = *status == 0 ? 0 : -EIO;
    if (err == 0 && !write)
        memcpy(buf, v->bounce, bytes);
    block_end(d);
    return err;
}

static int vblk_read(struct block_dev *d, uint64_t lba, uint32_t count, void *buf)
{
    return vblk_rw(d, lba, count, buf, false);
}

static int vblk_write(struct block_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    return vblk_rw(d, lba, count, (void *)buf, true);
}

// the BAR area a virtio capability points at
static volatile uint8_t *cap_area(struct pci_device *pd, uint8_t cap)
{
    volatile uint8_t *bar = pci_map_bar(pd, pci_read8(pd, cap + 4), NULL);
    return bar == NULL ? NULL : bar + pci_read32(pd, cap + 8);
}

static int vblk_probe(struct pci_device *pd)
{
    if (ndevs == MAX_DEVS)
        return -1; // the irq handler serves this many

    volatile uint8_t *common = NULL, *notify = NULL, *devcfg = NULL;
    uint32_t notify_mul = 0;
    for (uint8_t cap = pci_find_cap(pd, CAP_VENDOR, 0); cap != 0; cap = pci_find_cap(pd, CAP_VENDOR, cap))
    {
        uint8_t type = pci_read8(pd, cap + 3);
        if (type == CFG_COMMON && common == NULL)
            common = cap_area(pd, cap);
        else if (type == CFG_NOTIFY && notify == NULL)
        {
            notify = cap_area(pd, cap);
            notify_mul = pci_read32(pd, cap + 16);
        }
        else if (type == CFG_DEVICE && devcfg == NULL)
            devcfg = cap_area(pd, cap);
    }
    if (common == NULL || notify == NULL || devcfg == NULL)
        return -1;

    // reset, then the handshake of virtio 1.x section 3.1.1
    common[C_STATUS] = 0;
    while (common[C_STATUS] != 0)
        ;
    common[C_STATUS] = S_ACKNOWLEDGE | S_DRIVER;
    *(volatile uint32_t *)(common + C_DFSELECT) = 1;
    if (!(*(volatile uint32_t *)(common + C_DF) & 1)) // VIRTIO_F_VERSION_1 (bit 32)
        return -1;
    *(volatile uint32_t *)(common + C_GFSELECT) = 0;
    *(volatile uint32_t *)(common + C_GF) = 0;
    *(volatile uint32_t *)(common + C_GFSELECT) = 1;
    *(volatile uint32_t *)(common + C_GF) = 1;          // VERSION_1, nothing else
    common[C_STATUS] = S_ACKNOWLEDGE | S_DRIVER | S_FEATURES_OK;
    if (!(common[C_STATUS] & S_FEATURES_OK))
        return -1;

    *(volatile uint16_t *)(common + C_Q_SELECT) = 0;
    if (*(volatile uint16_t *)(common + C_Q_SIZE) < QSIZE)
        return -1; // the largest queue it offers; QEMU offers 256

    int irq = pci_enable_irq(pd, vblk_irq);
    if (irq < 0)
        return -1;

    struct vblk *v = kmalloc(sizeof(*v));
    *v = (struct vblk){ .dev = { .lock = SPINLOCK_INIT, .sector_size = 512, .read = vblk_read, .write = vblk_write } };
    v->ring_phys = pmm_alloc();
    v->bounce_phys = pmm_alloc();
    v->ring = PHYS_TO_VIRT(v->ring_phys);
    v->bounce = PHYS_TO_VIRT(v->bounce_phys);
    v->common = common;
    v->dev.sectors = *(volatile uint64_t *)devcfg; // capacity, always in 512-byte sectors

    *(volatile uint16_t *)(common + C_Q_SIZE) = QSIZE;
    *(volatile uint64_t *)(common + C_Q_DESC) = v->ring_phys;
    *(volatile uint64_t *)(common + C_Q_DRIVER) = v->ring_phys + OFF_AVAIL;
    *(volatile uint64_t *)(common + C_Q_DEVICE) = v->ring_phys + OFF_USED;
    // MSI-X: queue interrupts on table entry 0 (what pci_enable_irq set up), none for config changes
    *(volatile uint16_t *)(common + C_MSIX_CONFIG) = NO_VECTOR;
    *(volatile uint16_t *)(common + C_Q_MSIX) = 0;
    if (*(volatile uint16_t *)(common + C_Q_MSIX) != 0)
    {
        kprintf("virtio-blk: device refused MSI-X vector 0\n");
        return -1; // shortcut: the pages and irq stay allocated
    }
    uint16_t notify_off = *(volatile uint16_t *)(common + C_Q_NOTIFY_OFF);
    v->notify = (volatile uint16_t *)(notify + notify_off * notify_mul);
    *(volatile uint16_t *)(common + C_Q_ENABLE) = 1;
    common[C_STATUS] = S_ACKNOWLEDGE | S_DRIVER | S_FEATURES_OK | S_DRIVER_OK;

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
