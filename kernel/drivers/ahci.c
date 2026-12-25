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

// AHCI (SATA) disks: every ATA disk on every AHCI controller. ATAPI ports (the QEMU -cdrom is
// on the q35 controller) are skipped. One command slot per port, data through a bounce page.

// HBA registers
#define HBA_CAP         0x00
#define HBA_GHC         0x04
#define HBA_IS          0x08
#define HBA_PI          0x0C
#define CAP_S64A        (1u << 31)
#define GHC_AE          (1u << 31)
#define GHC_IE          (1u << 1)

// port registers, at 0x100 + port * 0x80
#define P_CLB           0x00
#define P_FB            0x08
#define P_IS            0x10
#define P_IE            0x14
#define P_CMD           0x18
#define P_TFD           0x20
#define P_SIG           0x24
#define P_SSTS          0x28
#define P_SERR          0x30
#define P_CI            0x38
#define CMD_ST          (1u << 0)
#define CMD_FRE         (1u << 4)
#define CMD_FR          (1u << 14)
#define CMD_CR          (1u << 15)
#define TFD_ERR         0x01
#define TFD_DRQ         0x08
#define TFD_BSY         0x80
#define IS_TFES         (1u << 30)  // task file error
// interrupts we take: D2H register FIS, PIO setup FIS, DMA setup FIS, set device bits, descriptor done, errors
#define PORT_IE         ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | IS_TFES)

#define SIG_ATA         0x00000101

#define ATA_IDENTIFY    0xEC
#define ATA_SMART       0xB0
#define ATA_DATASET     0x06 // data set management, feature 1: TRIM (M59b)
#define ATA_FLUSH_EXT   0xEA
#define ATA_READ_EXT    0x25
#define ATA_WRITE_EXT   0x35

// the port page: command list at 0 (1 KiB), received FISes at 1024 (256 bytes), command table at 2048
#define OFF_FIS         1024
#define OFF_TABLE       2048

struct port {
    struct block_dev dev;   // first, so a block_dev * is a port *
    volatile uint8_t *hba, *regs;
    int index;              // port number on the controller
    uint64_t page_phys, bounce_phys;
    uint8_t *page, *bounce;
    uint32_t is;            // P_IS bits seen since the command was issued (guarded by dev.lock)
};

#define MAX_PORTS 8
static struct port *ports[MAX_PORTS];
static int nports;

#define REG(base, off) (*(volatile uint32_t *)((base) + (off)))

static void ahci_irq(void)
{
    for (int i = 0; i < nports; i++)
    {
        struct port *p = ports[i];
        spin_lock(&p->dev.lock);
        uint32_t is = REG(p->regs, P_IS);
        if (is != 0)
        {
            REG(p->regs, P_IS) = is;        // port first, then the controller's bit for it
            REG(p->hba, HBA_IS) = 1u << p->index;
            p->is |= is;
            if (!(REG(p->regs, P_CI) & 1) || (is & IS_TFES))
            {
                p->dev.done = true;
                wake_all(&p->dev.wq);
            }
        }
        spin_unlock(&p->dev.lock);
    }
}

// runs one ATA command (its features in the high byte) on slot 0 with up to a page of data in the bounce page; 0 or -EIO
static int ahci_command(struct port *p, uint16_t command, uint64_t lba, uint32_t count, uint32_t bytes, bool write)
{
    uint32_t *header = (uint32_t *)p->page;    // command header 0
    header[0] = 5 | (write ? 1u << 6 : 0) | (bytes != 0 ? 1u << 16 : 0); // 5-dword FIS, direction, one PRDT entry
    header[1] = 0;                              // bytes transferred, set by the HBA
    header[2] = (uint32_t)(p->page_phys + OFF_TABLE);
    header[3] = (uint32_t)((p->page_phys + OFF_TABLE) >> 32);

    uint8_t *table = p->page + OFF_TABLE;
    memset(table, 0, 0x90);
    uint8_t *fis = table;                       // register FIS, host to device
    fis[0] = 0x27;
    fis[1] = 0x80;                              // this is a command
    fis[2] = (uint8_t)command;
    fis[3] = command >> 8;
    fis[4] = lba, fis[5] = lba >> 8, fis[6] = lba >> 16;
    fis[7] = 0x40;                              // LBA mode
    fis[8] = lba >> 24, fis[9] = lba >> 32, fis[10] = lba >> 40;
    fis[12] = count, fis[13] = count >> 8;
    uint32_t *prdt = (uint32_t *)(table + 0x80);
    prdt[0] = (uint32_t)p->bounce_phys;
    prdt[1] = (uint32_t)(p->bounce_phys >> 32);
    prdt[3] = (bytes - 1) | (1u << 31);         // byte count - 1, interrupt when done

    for (int i = 0; REG(p->regs, P_TFD) & (TFD_BSY | TFD_DRQ); i++)
        if (i > 1000000)
            return -EIO; // the drive never became ready

    uint64_t flags = spin_lock_irqsave(&p->dev.lock);
    p->dev.done = false;
    p->is = 0;
    REG(p->regs, P_CI) = 1;
    spin_unlock_irqrestore(&p->dev.lock, flags);

    block_wait(&p->dev);
    return (p->is & IS_TFES) || (REG(p->regs, P_TFD) & TFD_ERR) ? -EIO : 0;
}

static int ahci_rw(struct block_dev *d, uint64_t lba, uint32_t count, void *buf, bool write)
{
    struct port *p = (struct port *)d;
    uint32_t bytes = count * d->sector_size;
    kassert(bytes <= PAGE_SIZE);

    block_begin(d);
    if (write)
        memcpy(p->bounce, buf, bytes);
    int err = ahci_command(p, write ? ATA_WRITE_EXT : ATA_READ_EXT, lba, count, bytes, write);
    if (err == 0 && !write)
        memcpy(buf, p->bounce, bytes);
    block_end(d);
    return err;
}

static int ahci_read(struct block_dev *d, uint64_t lba, uint32_t count, void *buf)
{
    return ahci_rw(d, lba, count, buf, false);
}

static int ahci_write(struct block_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    return ahci_rw(d, lba, count, (void *)buf, true);
}

static int ahci_flush(struct block_dev *d)
{
    block_begin(d);
    int err = ahci_command((struct port *)d, ATA_FLUSH_EXT, 0, 0, 0, false);
    block_end(d);
    return err;
}

static int ahci_trim(struct block_dev *d, uint64_t lba, uint32_t count)
{
    struct port *p = (struct port *)d;
    block_begin(d);
    memset(p->bounce, 0, 512); // one block of ranges: 48 bits of address, 16 of length
    for (uint32_t i = 0, n; count > 0; i++, lba += n, count -= n)
    {
        n = count < 0xFFFF ? count : 0xFFFF;
        uint64_t range = lba | (uint64_t)n << 48;
        memcpy(p->bounce + i * 8, &range, 8);
    }
    int err = ahci_command(p, ATA_DATASET | 1 << 8, 0, 1, 512, true);
    block_end(d);
    return err;
}

static int ahci_health(struct block_dev *d, struct sys_disk_health *h)
{
    struct port *p = (struct port *)d;
    uint8_t limits[512], *data = p->bounce;
    block_begin(d);
    int err = ahci_command(p, ATA_IDENTIFY, 0, 0, 512, false);
    if (err == 0)
    {
        block_text(h->model, data + 54, 40, 1);
        block_text(h->serial, data + 20, 20, 1);
        if (!(data[82 * 2] & 1) || !(data[85 * 2] & 1)) // no S.M.A.R.T., or it is off
            err = -ENOTTY;
    }
    if (err == 0)
        err = ahci_command(p, ATA_SMART | 0xD1 << 8, 0xC24F00, 1, 512, false); // the attributes' thresholds
    memcpy(limits, data, sizeof(limits));
    if (err == 0)
        err = ahci_command(p, ATA_SMART | 0xD0 << 8, 0xC24F00, 1, 512, false);
    if (err == 0)
    {
        h->failing = 0;
        h->bad_sectors = 0;
        for (int i = 0; i < 30; i++)
        {
            const uint8_t *a = data + 2 + 12 * i;
            uint64_t raw = 0;
            memcpy(&raw, a + 5, 6);
            for (int k = 0; k < 30; k++) // of the attributes that foretell a failure, one at its limit
                if (a[0] != 0 && limits[2 + 12 * k] == a[0] && limits[3 + 12 * k] != 0 && (a[1] & 1) && a[3] <= limits[3 + 12 * k])
                    h->failing = 1;
            switch (a[0])
            {
                case 5: case 197: h->bad_sectors += raw & 0xFFFFFFFF; break;
                case 9:   h->hours = raw & 0xFFFFFFFF; break;
                case 194: h->celsius = (int32_t)(raw & 0xFF); break;
                case 231: h->wear = a[3] <= 100 ? 100 - a[3] : 0xFF; break;
                case 241: h->written_mib = raw / 2048; break; // most count sectors
            }
        }
    }
    block_end(d);
    return err;
}

// clears ST and FRE and waits for the port's engines to stop; false if they don't
static bool port_stop(volatile uint8_t *regs)
{
    REG(regs, P_CMD) &= ~(CMD_ST | CMD_FRE);
    for (int i = 0; i < 50; i++)
    {
        if (!(REG(regs, P_CMD) & (CMD_CR | CMD_FR)))
            return true;
        timer_sleep_ms(10);
    }
    return false;
}

static void port_init(volatile uint8_t *hba, int index)
{
    volatile uint8_t *regs = hba + 0x100 + index * 0x80;
    if ((REG(regs, P_SSTS) & 0xF) != 3 || REG(regs, P_SIG) != SIG_ATA)
        return; // nothing attached, or not a plain ATA disk (ATAPI, port multiplier, ...)
    if (nports == MAX_PORTS)
    {
        kprintf("ahci: more than %d disks, port %d ignored\n", MAX_PORTS, index);
        return;
    }
    if (!port_stop(regs))
    {
        kprintf("ahci: port %d does not stop\n", index);
        return;
    }

    struct port *p = kmalloc(sizeof(*p));
    *p = (struct port){ .dev = { .lock = SPINLOCK_INIT, .read = ahci_read, .write = ahci_write, .health = ahci_health, .flush = ahci_flush },
                        .hba = hba, .regs = regs, .index = index };
    p->page_phys = pmm_alloc();
    p->bounce_phys = pmm_alloc();
    p->page = PHYS_TO_VIRT(p->page_phys);
    p->bounce = PHYS_TO_VIRT(p->bounce_phys);
    // shortcut: a 32-bit-only HBA panics if the pages land above 4 GiB; add a low-memory allocator then
    if (!(REG(hba, HBA_CAP) & CAP_S64A))
        kassert(p->page_phys + PAGE_SIZE <= (1ULL << 32) && p->bounce_phys + PAGE_SIZE <= (1ULL << 32));

    REG(regs, P_CLB) = (uint32_t)p->page_phys;
    REG(regs, P_CLB + 4) = (uint32_t)(p->page_phys >> 32);
    REG(regs, P_FB) = (uint32_t)(p->page_phys + OFF_FIS);
    REG(regs, P_FB + 4) = (uint32_t)((p->page_phys + OFF_FIS) >> 32);
    REG(regs, P_SERR) = 0xFFFFFFFF;
    REG(regs, P_IS) = 0xFFFFFFFF;
    REG(regs, P_IE) = PORT_IE;
    REG(regs, P_CMD) |= CMD_FRE;
    REG(regs, P_CMD) |= CMD_ST;
    ports[nports++] = p; // the irq handler now serves it

    block_begin(&p->dev);
    int err = ahci_command(p, ATA_IDENTIFY, 0, 0, 512, false);
    uint16_t id[256];
    memcpy(id, p->bounce, sizeof(id));
    block_end(&p->dev);
    if (err < 0)
    {
        kprintf("ahci: port %d: IDENTIFY failed\n", index);
        return; // shortcut: the port stays in ports[] and its pages allocated
    }

    if (!(id[83] & (1 << 10)))
    {
        kprintf("ahci: port %d: no 48-bit LBA, ignored\n", index);
        return;
    }
    p->dev.sectors = id[100] | (uint64_t)id[101] << 16 | (uint64_t)id[102] << 32 | (uint64_t)id[103] << 48;
    p->dev.sector_size = 512;
    if ((id[106] & 0xC000) == 0x4000 && (id[106] & (1 << 12))) // logical sector bigger than 512 bytes
        p->dev.sector_size = 2 * (id[117] | (uint32_t)id[118] << 16);
    if (p->dev.sector_size > PAGE_SIZE)
    {
        kprintf("ahci: port %d: %u-byte sectors, ignored\n", index, p->dev.sector_size);
        return;
    }
    if (id[169] & 1)
    {
        p->dev.trim = ahci_trim;
        p->dev.max_trim = 64 * 0xFFFF;
    }

    static int disks;
    p->dev.name[0] = 's';
    p->dev.name[1] = 'd';
    p->dev.name[2] = 'a' + disks++;
    block_register(&p->dev);
}

static int ahci_probe(struct pci_device *pd)
{
    if (pd->prog_if != 0x01) // AHCI, not legacy IDE or vendor-specific
        return -1;
    volatile uint8_t *hba = pci_map_bar(pd, 5, NULL);
    if (hba == NULL)
        return -1;
    // shortcut: no BIOS/OS handoff (BOHC); firmware that keeps the HBA needs it on real hardware
    REG(hba, HBA_GHC) |= GHC_AE;
    if (pci_enable_irq(pd, ahci_irq) < 0)
        return -1;
    REG(hba, HBA_IS) = 0xFFFFFFFF;
    REG(hba, HBA_GHC) |= GHC_IE;

    uint32_t implemented = REG(hba, HBA_PI);
    for (int i = 0; i < 32; i++)
        if (implemented & (1u << i))
            port_init(hba, i);
    return 0; // bound even without disks: the controller is ours
}

static const struct pci_id ahci_ids[] = { { PCI_ANY, PCI_ANY, 0x01, 0x06 }, { 0 } };
const struct pci_driver ahci_driver = { "ahci", ahci_ids, ahci_probe };
