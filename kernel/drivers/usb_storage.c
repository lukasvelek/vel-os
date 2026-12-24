#include <stdint.h>
#include <stdbool.h>
#include "drivers/usb.h"
#include "drivers/block.h"
#include "drivers/timer.h"
#include "core/kprintf.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"

// USB mass storage, bulk-only transport with SCSI commands: LUN 0 becomes block device usbN.
// One command at a time, data through a bounce page.
// shortcut: no reset recovery; a stalled endpoint ends the device's use until reboot

struct ums {
    struct block_dev dev;   // first, so a block_dev * is a ums *
    struct usb_dev *u;
    int in, out;            // bulk endpoints (DCI)
    uint32_t tag;
    uint64_t cmd_phys;      // command block wrapper at 0, status wrapper at 64
    uint8_t *cmd;
    uint64_t bounce_phys;
    uint8_t *bounce;
};

static int disks;

static void put_be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// one SCSI command with len bytes of data in the bounce page. 0, or -EIO (also if the device
// reports the command failed)
static int scsi(struct ums *m, const uint8_t *cb, uint8_t cb_len, uint32_t len, bool in)
{
    uint8_t *cbw = m->cmd, *csw = m->cmd + 64;
    uint32_t tag = ++m->tag;
    memset(cbw, 0, 31);
    put_be32(cbw, 0x55534243);      // "USBC", little endian on the wire
    memcpy(cbw + 4, &tag, 4);
    memcpy(cbw + 8, &len, 4);
    cbw[12] = in ? 0x80 : 0;
    cbw[14] = cb_len;
    memcpy(cbw + 15, cb, cb_len);
    if (usb_bulk(m->u, m->out, m->cmd_phys, 31) != 31)
        return -EIO;
    if (len > 0 && usb_bulk(m->u, in ? m->in : m->out, m->bounce_phys, len) < 0)
        return -EIO;
    if (usb_bulk(m->u, m->in, m->cmd_phys + 64, 13) != 13)
        return -EIO;
    uint32_t residue;
    memcpy(&residue, csw + 8, 4);
    return be32(csw) == 0x55534253 && memcmp(csw + 4, &tag, 4) == 0 && csw[12] == 0 && residue == 0 ? 0 : -EIO;
}

static int ums_rw(struct block_dev *d, uint64_t lba, uint32_t count, void *buf, bool write)
{
    struct ums *m = (struct ums *)d;
    uint32_t bytes = count * d->sector_size;
    kassert(bytes <= PAGE_SIZE && count > 0);
    if (lba + count > 0xFFFFFFFFull) // READ(10)/WRITE(10) address 2 TiB of 512-byte sectors
        return -EIO;

    uint8_t cb[10] = { write ? 0x2A : 0x28 };
    put_be32(cb + 2, (uint32_t)lba);
    cb[7] = count >> 8;
    cb[8] = count;
    block_begin(d);
    if (write)
        memcpy(m->bounce, buf, bytes);
    int err = scsi(m, cb, 10, bytes, !write);
    if (err == 0 && !write)
        memcpy(buf, m->bounce, bytes);
    block_end(d);
    return err;
}

static int ums_read(struct block_dev *d, uint64_t lba, uint32_t count, void *buf)
{
    return ums_rw(d, lba, count, buf, false);
}

static int ums_flush(struct block_dev *d)
{
    static const uint8_t cb[10] = { 0x35 }; // SYNCHRONIZE CACHE (10), all of it
    struct ums *m = (struct ums *)d;
    block_begin(d);
    scsi(m, cb, 10, 0, false); // many sticks don't know it: they have no cache to flush
    block_end(d);
    return 0;
}

static int ums_write(struct block_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    return ums_rw(d, lba, count, (void *)buf, true);
}

int usb_storage_probe(struct usb_dev *u, const uint8_t *desc, const uint8_t *end)
{
    if (desc[5] != 8 || desc[6] != 6 || desc[7] != 0x50) // mass storage, SCSI, bulk-only
        return -1;

    const uint8_t *in = NULL, *out = NULL;
    for (const uint8_t *p = desc + desc[0]; p + 2 <= end && p[0] >= 2 && p + p[0] <= end && p[1] != 4; p += p[0])
        if (p[1] == 5 && p[0] >= 7 && (p[3] & 3) == 2)
        {
            if (p[2] & 0x80)
                in = in != NULL ? in : p;
            else
                out = out != NULL ? out : p;
        }
    if (in == NULL || out == NULL)
        return -1;

    struct ums *m = kmalloc(sizeof(*m));
    *m = (struct ums){ .dev = { .lock = SPINLOCK_INIT, .read = ums_read, .write = ums_write, .flush = ums_flush }, .u = u,
                       .cmd_phys = pmm_alloc(), .bounce_phys = pmm_alloc() };
    m->cmd = PHYS_TO_VIRT(m->cmd_phys);
    m->bounce = PHYS_TO_VIRT(m->bounce_phys);
    if ((m->in = usb_endpoint(u, in)) < 0 || (m->out = usb_endpoint(u, out)) < 0)
        goto fail;

    // TEST UNIT READY until the medium is ready (sticks can take a moment), then READ CAPACITY(10)
    static const uint8_t tur[6] = { 0 }, capacity[10] = { 0x25 };
    for (int t = 0; t < 20 && scsi(m, tur, 6, 0, false) < 0; t++)
        timer_sleep_ms(50);
    if (scsi(m, capacity, 10, 8, true) < 0)
        goto fail;
    uint32_t last = be32(m->bounce), size = be32(m->bounce + 4);
    if (size < 512 || size > PAGE_SIZE || (size & (size - 1)) != 0)
        goto fail;
    m->dev.sectors = (uint64_t)last + 1;
    m->dev.sector_size = size;

    memcpy(m->dev.name, "usb0", 5);
    m->dev.name[3] = '0' + disks++; // shortcut: names stop making sense past usb9
    block_register(&m->dev);
    return 0;

fail:
    kprintf("usb storage: setup failed\n");
    pmm_free(m->cmd_phys);
    pmm_free(m->bounce_phys);
    kfree(m); // shortcut: endpoints already configured stay configured
    return -1;
}
