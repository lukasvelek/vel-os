#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "drivers/pci.h"
#include "drivers/block.h"
#include "drivers/timer.h"
#include "core/kprintf.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"

// NVMe: namespace 1 of each controller. An admin queue pair and one I/O queue pair, one command
// in flight, data through a bounce page (PRP1 only, so at most a page per command).

#define R_CAP       0x00
#define R_CC        0x14
#define R_CSTS      0x1C
#define R_AQA       0x24
#define R_ASQ       0x28
#define R_ACQ       0x30
#define CC_EN       (1u << 0)
#define CC_IOSQES   (6u << 16)  // 64-byte submission entries
#define CC_IOCQES   (4u << 20)  // 16-byte completion entries
#define CSTS_RDY    (1u << 0)
#define CSTS_CFS    (1u << 1)

#define OP_CREATE_SQ 0x01
#define OP_CREATE_CQ 0x05
#define OP_IDENTIFY  0x06
#define OP_LOG_PAGE   0x02
#define OP_FLUSH     0x00
#define OP_WRITE     0x01
#define OP_READ      0x02
#define OP_DATASET   0x09 // dataset management, with bit 2 of cdw11: deallocate (M59b)
#define MAX_TRIM     (1u << 21) // sectors

#define QSIZE       16          // entries per queue: 16 * 64 bytes fits a page

struct queue {
    uint64_t sq_phys, cq_phys;
    uint8_t *sq, *cq;
    volatile uint32_t *sq_doorbell, *cq_doorbell;
    uint16_t sq_tail, cq_head;
    uint8_t phase;              // the phase bit a new completion entry carries
};

struct nvme {
    struct block_dev dev;       // first, so a block_dev * is an nvme *
    volatile uint8_t *regs;
    struct queue admin, io;
    struct queue *waiting;      // the queue of the command in flight (guarded by dev.lock)
    uint16_t status;            // its completion status (guarded by dev.lock)
    uint64_t bounce_phys;
    uint8_t *bounce;
};

#define MAX_CTRLS 4
static struct nvme *ctrls[MAX_CTRLS];
static int nctrls;

#define REG32(n, off) (*(volatile uint32_t *)((n)->regs + (off)))
#define REG64(n, off) (*(volatile uint64_t *)((n)->regs + (off)))

static void queue_init(struct nvme *n, struct queue *q, int qid, uint32_t stride)
{
    q->sq_phys = pmm_alloc();
    q->cq_phys = pmm_alloc();
    q->sq = PHYS_TO_VIRT(q->sq_phys);
    q->cq = PHYS_TO_VIRT(q->cq_phys);
    q->sq_doorbell = (volatile uint32_t *)(n->regs + 0x1000 + (2 * qid) * stride);
    q->cq_doorbell = (volatile uint32_t *)(n->regs + 0x1000 + (2 * qid + 1) * stride);
    q->sq_tail = q->cq_head = 0;
    q->phase = 1;
}

static void nvme_irq(void)
{
    for (int i = 0; i < nctrls; i++)
    {
        struct nvme *n = ctrls[i];
        spin_lock(&n->dev.lock);
        struct queue *q = n->waiting;
        if (q != NULL)
        {
            volatile uint32_t *cqe = (volatile uint32_t *)(q->cq + q->cq_head * 16);
            if (((cqe[3] >> 16) & 1) == q->phase)
            {
                n->status = cqe[3] >> 17;
                if (++q->cq_head == QSIZE)
                {
                    q->cq_head = 0;
                    q->phase ^= 1;
                }
                *q->cq_doorbell = q->cq_head;
                n->waiting = NULL;
                n->dev.done = true;
                wake_all(&n->dev.wq);
            }
        }
        spin_unlock(&n->dev.lock);
    }
}

// submits one command (64 bytes, cdw[0..15]) and sleeps until it completes. 0 or -EIO.
// The caller holds the device (block_begin).
static int nvme_command(struct nvme *n, struct queue *q, uint32_t *cmd)
{
    uint64_t flags = spin_lock_irqsave(&n->dev.lock);
    memcpy(q->sq + q->sq_tail * 64, cmd, 64);
    q->sq_tail = (q->sq_tail + 1) % QSIZE;
    n->dev.done = false;
    n->waiting = q;
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // the entry is in memory before the doorbell
    *q->sq_doorbell = q->sq_tail;
    spin_unlock_irqrestore(&n->dev.lock, flags);

    block_wait(&n->dev);
    return n->status == 0 ? 0 : -EIO;
}

static int nvme_rw(struct block_dev *d, uint64_t lba, uint32_t count, void *buf, bool write)
{
    struct nvme *n = (struct nvme *)d;
    uint32_t bytes = count * d->sector_size;
    kassert(bytes <= PAGE_SIZE && count > 0);

    block_begin(d);
    if (write)
        memcpy(n->bounce, buf, bytes);
    uint32_t cmd[16] = { 0 };
    cmd[0] = write ? OP_WRITE : OP_READ;
    cmd[1] = 1;                             // namespace 1
    cmd[6] = (uint32_t)n->bounce_phys;      // PRP1
    cmd[7] = (uint32_t)(n->bounce_phys >> 32);
    cmd[10] = (uint32_t)lba;
    cmd[11] = (uint32_t)(lba >> 32);
    cmd[12] = count - 1;                    // number of blocks, 0-based
    int err = nvme_command(n, &n->io, cmd);
    if (err == 0 && !write)
        memcpy(buf, n->bounce, bytes);
    block_end(d);
    return err;
}

static int nvme_read(struct block_dev *d, uint64_t lba, uint32_t count, void *buf)
{
    return nvme_rw(d, lba, count, buf, false);
}

static int nvme_write(struct block_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    return nvme_rw(d, lba, count, (void *)buf, true);
}

// waits until CSTS.RDY is ready (1 or 0), within the controller's own timeout
static bool wait_ready(struct nvme *n, uint32_t ready, uint64_t cap)
{
    uint64_t ms = ((cap >> 24) & 0xFF) * 500 + 500;
    for (uint64_t t = 0; t < ms; t += 10)
    {
        uint32_t csts = REG32(n, R_CSTS);
        if (csts & CSTS_CFS)
            return false;
        if ((csts & CSTS_RDY) == ready)
            return true;
        timer_sleep_ms(10);
    }
    return false;
}

// admin command with only cdw10/cdw11 and PRP1 = the bounce page
static int admin(struct nvme *n, uint8_t op, uint32_t nsid, uint64_t prp1, uint32_t cdw10, uint32_t cdw11)
{
    uint32_t cmd[16] = { 0 };
    cmd[0] = op;
    cmd[1] = nsid;
    cmd[6] = (uint32_t)prp1;
    cmd[7] = (uint32_t)(prp1 >> 32);
    cmd[10] = cdw10;
    cmd[11] = cdw11;
    return nvme_command(n, &n->admin, cmd);
}

static int nvme_flush(struct block_dev *d)
{
    uint32_t cmd[16] = { OP_FLUSH, 1 }; // namespace 1
    struct nvme *n = (struct nvme *)d;
    block_begin(d);
    int err = nvme_command(n, &n->io, cmd);
    block_end(d);
    return err;
}

static int nvme_trim(struct block_dev *d, uint64_t lba, uint32_t count)
{
    struct nvme *n = (struct nvme *)d;
    struct { uint32_t attributes, count; uint64_t lba; } range = { 0, count, lba };
    uint32_t cmd[16] = { OP_DATASET, 1 }; // namespace 1; cdw10: one range
    block_begin(d);
    memcpy(n->bounce, &range, sizeof(range));
    cmd[6] = (uint32_t)n->bounce_phys;
    cmd[7] = (uint32_t)(n->bounce_phys >> 32);
    cmd[11] = 1 << 2;
    int err = nvme_command(n, &n->io, cmd);
    block_end(d);
    return err;
}

static int nvme_health(struct block_dev *d, struct sys_disk_health *h)
{
    struct nvme *n = (struct nvme *)d;
    block_begin(d);
    int err = admin(n, OP_IDENTIFY, 0, n->bounce_phys, 1, 0); // CNS 1: the controller
    if (err == 0)
    {
        block_text(h->serial, n->bounce + 4, 20, 0);
        block_text(h->model, n->bounce + 24, 40, 0);
        err = admin(n, OP_LOG_PAGE, 0xFFFFFFFF, n->bounce_phys, 127 << 16 | 2, 0); // 512 bytes of log 2, SMART / health
    }
    if (err == 0)
    {
        const uint8_t *log = n->bounce;
        uint16_t kelvin;
        uint64_t units; // of 1000 sectors of 512 bytes
        memcpy(&kelvin, log + 1, 2);
        memcpy(&units, log + 48, 8);
        memcpy(&h->hours, log + 128, 8);
        memcpy(&h->bad_sectors, log + 160, 8);
        h->failing = (log[0] & 0x1D) != 0; // all but "too hot": little spare left, unreliable, read-only, backup power gone
        h->wear = log[5] > 100 ? 100 : log[5];
        h->celsius = kelvin != 0 ? kelvin - 273 : -1;
        h->written_mib = units * 125 / 256;
    }
    block_end(d);
    return err;
}

static int nvme_probe(struct pci_device *pd)
{
    if (pd->prog_if != 0x02 || nctrls == MAX_CTRLS)
        return -1;
    volatile uint8_t *regs = pci_map_bar(pd, 0, NULL);
    if (regs == NULL)
        return -1;

    struct nvme *n = kmalloc(sizeof(*n));
    *n = (struct nvme){ .dev = { .lock = SPINLOCK_INIT, .read = nvme_read, .write = nvme_write, .health = nvme_health, .flush = nvme_flush }, .regs = regs };
    uint64_t cap = REG64(n, R_CAP);
    if (((cap >> 48) & 0xF) != 0 || (cap & 0xFFFF) + 1 < QSIZE) // needs 4 KiB pages and 16-entry queues
        goto fail;

    // MSI-X entry 0, for the admin queue and our I/O queue. Before the controller starts:
    // QEMU wires up a completion queue's vector only if MSI-X is already on when the queue is made.
    if (pci_enable_irq(pd, nvme_irq) < 0)
        goto fail;
    REG32(n, R_CC) = 0;
    if (!wait_ready(n, 0, cap))
        goto fail;

    uint32_t stride = 4u << ((cap >> 32) & 0xF);
    queue_init(n, &n->admin, 0, stride);
    queue_init(n, &n->io, 1, stride);
    n->bounce_phys = pmm_alloc();
    n->bounce = PHYS_TO_VIRT(n->bounce_phys);

    REG32(n, R_AQA) = (QSIZE - 1) << 16 | (QSIZE - 1);
    REG64(n, R_ASQ) = n->admin.sq_phys;
    REG64(n, R_ACQ) = n->admin.cq_phys;
    REG32(n, R_CC) = CC_EN | CC_IOSQES | CC_IOCQES; // NVM command set, 4 KiB pages, round robin
    if (!wait_ready(n, CSTS_RDY, cap))
        goto fail;

    ctrls[nctrls++] = n; // the irq handler now serves it

    block_begin(&n->dev);
    int err = admin(n, OP_IDENTIFY, 1, n->bounce_phys, 0, 0); // CNS 0: namespace 1
    uint64_t sectors = 0;
    uint32_t lbads = 0;
    if (err == 0)
    {
        memcpy(&sectors, n->bounce, 8);                       // NSZE
        uint8_t format = n->bounce[26] & 0xF;                 // FLBAS: the LBA format in use
        lbads = n->bounce[128 + 4 * format + 2];              // log2 of its sector size
    }
    bool trims = err == 0 && admin(n, OP_IDENTIFY, 0, n->bounce_phys, 1, 0) == 0 && (n->bounce[520] & 1 << 2); // ONCS
    // the I/O queues: completion queue 1 on interrupt vector 0, then submission queue 1 feeding it
    if (err == 0)
        err = admin(n, OP_CREATE_CQ, 0, n->io.cq_phys, (QSIZE - 1) << 16 | 1, 0 << 16 | 2 | 1);
    if (err == 0)
        err = admin(n, OP_CREATE_SQ, 0, n->io.sq_phys, (QSIZE - 1) << 16 | 1, 1 << 16 | 1);
    block_end(&n->dev);

    if (err < 0 || sectors == 0 || lbads < 9 || lbads > 12)
    {
        kprintf("nvme: setup failed (identify/queue error, or no usable namespace 1)\n");
        return -1; // shortcut: stays in ctrls[] with its pages and irq; the controller is left idle
    }
    n->dev.sectors = sectors;
    n->dev.sector_size = 1u << lbads;
    n->dev.max_trim = MAX_TRIM;
    n->dev.trim = trims ? nvme_trim : NULL;

    int index = nctrls - 1;
    memcpy(n->dev.name, "nvme0n1", 8);
    n->dev.name[4] = '0' + index;
    pd->priv = n;
    block_register(&n->dev);
    return 0;

fail:
    kprintf("nvme: controller did not start\n");
    kfree(n); // shortcut: any queue pages already allocated stay allocated
    return -1;
}

static const struct pci_id nvme_ids[] = { { PCI_ANY, PCI_ANY, 0x01, 0x08 }, { 0 } };
const struct pci_driver nvme_driver = { "nvme", nvme_ids, nvme_probe };
