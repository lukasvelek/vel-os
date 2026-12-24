#include <stdint.h>
#include <stdbool.h>
#include "drivers/pci.h"
#include "drivers/acpi.h"
#include "arch/trap.h"
#include "core/kprintf.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

#define PCI_COMMAND       0x04
#define CMD_MEMORY        (1 << 1)
#define CMD_BUS_MASTER    (1 << 2)
#define CMD_INTX_DISABLE  (1 << 10)
#define PCI_STATUS        0x06
#define STATUS_CAPS       (1 << 4)
#define PCI_HEADER_TYPE   0x0E
#define PCI_BAR0          0x10
#define PCI_SECONDARY_BUS 0x19 // on a PCI-to-PCI bridge
#define PCI_CAPS          0x34
#define PCI_INT_PIN       0x3D // 1-4: INTA-INTD, 0: none

#define CAP_MSI           0x05
#define CAP_MSIX          0x11

// every driver; pci_init offers each device to them in this order
extern const struct pci_driver edu_driver, e1000e_driver, e1000_driver, virtio_net_driver, virtio_blk_driver, ahci_driver, nvme_driver,
    xhci_driver, virtio_gpu_driver, virtio_snd_driver, hda_driver, watchdog_driver;
static const struct pci_driver *const drivers[] = {
    &edu_driver, &e1000e_driver, &e1000_driver, &virtio_net_driver, &virtio_blk_driver, &ahci_driver, &nvme_driver, &xhci_driver, &virtio_gpu_driver,
    &virtio_snd_driver, &hda_driver, &watchdog_driver
};

struct mcfg_entry {
    uint64_t base;          // config space of bus 0 in this segment
    uint16_t segment;
    uint8_t start_bus, end_bus;
    uint32_t reserved;
} __attribute__((packed));

struct mcfg {
    struct sdt_header header;
    uint64_t reserved;
    struct mcfg_entry entries[];
} __attribute__((packed));

// built once by pci_init on the BSP and never changed after, so readers need no lock
static struct pci_device *devices;
static struct pci_device **devices_tail = &devices;

uint8_t pci_read8(struct pci_device *d, uint16_t off)   { return *(volatile uint8_t *)(d->cfg + off); }
uint16_t pci_read16(struct pci_device *d, uint16_t off) { return *(volatile uint16_t *)(d->cfg + off); }
uint32_t pci_read32(struct pci_device *d, uint16_t off) { return *(volatile uint32_t *)(d->cfg + off); }
void pci_write16(struct pci_device *d, uint16_t off, uint16_t v) { *(volatile uint16_t *)(d->cfg + off) = v; }
void pci_write32(struct pci_device *d, uint16_t off, uint32_t v) { *(volatile uint32_t *)(d->cfg + off) = v; }

struct pci_device *pci_devices(void)
{
    return devices;
}

static struct mcfg *mcfg;

volatile uint8_t *pci_config(uint16_t segment, uint8_t bus, uint8_t dev, uint8_t fn)
{
    if (mcfg == NULL || dev >= 32 || fn >= 8)
        return NULL;

    uint32_t count = (mcfg->header.length - sizeof(*mcfg)) / sizeof(struct mcfg_entry);
    for (uint32_t i = 0; i < count; i++)
    {
        struct mcfg_entry *e = &mcfg->entries[i];
        if (e->segment == segment && bus >= e->start_bus && bus <= e->end_bus)
            return vmm_map_phys(e->base + ((uint64_t)bus << 20 | (uint64_t)dev << 15 | (uint64_t)fn << 12),
                                PAGE_SIZE, PTE_WRITE | PTE_PCD | PTE_PWT);
    }
    return NULL;
}

static void scan_bus(const struct mcfg_entry *e, uint8_t bus, int depth, struct pci_device *bridge);

// adds the function if it exists; NULL if it doesn't
static struct pci_device *scan_function(const struct mcfg_entry *e, uint8_t bus, uint8_t dev, uint8_t fn, int depth,
                                        struct pci_device *bridge)
{
    uint64_t phys = e->base + ((uint64_t)bus << 20 | (uint64_t)dev << 15 | (uint64_t)fn << 12);
    volatile uint8_t *cfg = vmm_map_phys(phys, PAGE_SIZE, PTE_WRITE | PTE_PCD | PTE_PWT);
    if (*(volatile uint16_t *)cfg == 0xFFFF) // nothing there
        return NULL;

    struct pci_device *d = kmalloc(sizeof(*d));
    *d = (struct pci_device){ .segment = e->segment, .bus = bus, .dev = dev, .fn = fn, .cfg = cfg, .parent = bridge };
    d->vendor = pci_read16(d, 0x00);
    d->device = pci_read16(d, 0x02);
    d->prog_if = pci_read8(d, 0x09);
    d->subclass = pci_read8(d, 0x0A);
    d->class = pci_read8(d, 0x0B);
    *devices_tail = d;
    devices_tail = &d->next;

    // a PCI-to-PCI bridge (PCIe root and switch ports too): its devices are on another bus
    uint8_t secondary = pci_read8(d, PCI_SECONDARY_BUS);
    if (d->class == 0x06 && d->subclass == 0x04 && secondary > bus && depth < 16)
        scan_bus(e, secondary, depth + 1, d);
    return d;
}

// shortcut: scans only from the first bus of each segment, so a second host bridge's root bus is missed; fine on QEMU and PCs with one
static void scan_bus(const struct mcfg_entry *e, uint8_t bus, int depth, struct pci_device *bridge)
{
    if (bus < e->start_bus || bus > e->end_bus)
        return;

    for (uint8_t dev = 0; dev < 32; dev++)
    {
        struct pci_device *d = scan_function(e, bus, dev, 0, depth, bridge);
        if (d != NULL && (pci_read8(d, PCI_HEADER_TYPE) & 0x80)) // multi-function
            for (uint8_t fn = 1; fn < 8; fn++)
                scan_function(e, bus, dev, fn, depth, bridge);
    }
}

static bool matches(const struct pci_id *id, const struct pci_device *d)
{
    return (id->vendor == PCI_ANY || id->vendor == d->vendor)
        && (id->device == PCI_ANY || id->device == d->device)
        && (id->class == PCI_ANY || id->class == d->class)
        && (id->subclass == PCI_ANY || id->subclass == d->subclass);
}

static void bind(struct pci_device *d)
{
    for (unsigned i = 0; i < sizeof(drivers) / sizeof(drivers[0]); i++)
        for (const struct pci_id *id = drivers[i]->ids; id->vendor || id->device || id->class || id->subclass; id++)
            if (matches(id, d))
            {
                if (drivers[i]->probe(d) == 0)
                {
                    d->driver = drivers[i];
                    return;
                }
                break; // this driver said no; the next one may want it
            }
}

static const char *class_name(uint8_t class)
{
    static const char *const names[] = {
        "unclassified", "storage", "network", "display", "multimedia", "memory", "bridge",
        "communication", "system", "input", "docking", "processor", "serial bus", "wireless",
    };
    return class < sizeof(names) / sizeof(names[0]) ? names[class] : "other";
}

void pci_init(void)
{
    mcfg = (struct mcfg *)acpi_find("MCFG");
    if (mcfg == NULL)
    {
        // shortcut: no legacy port 0xCF8 access; every PCIe machine (and QEMU q35) has an MCFG
        kprintf("pci: no MCFG table, so no PCI devices\n");
        return;
    }

    uint32_t count = (mcfg->header.length - sizeof(*mcfg)) / sizeof(struct mcfg_entry);
    for (uint32_t i = 0; i < count; i++)
        scan_bus(&mcfg->entries[i], mcfg->entries[i].start_bus, 0, NULL);

    for (struct pci_device *d = devices; d != NULL; d = d->next)
    {
        bind(d);
        kprintf("pci %04x:%02x:%02x.%x %04x:%04x %s (%02x.%02x.%02x): %s\n",
                d->segment, d->bus, d->dev, d->fn, d->vendor, d->device, class_name(d->class),
                d->class, d->subclass, d->prog_if, d->driver != NULL ? d->driver->name : "no driver");
    }
}

volatile void *pci_map_bar(struct pci_device *d, int n, uint64_t *size)
{
    if (n < 0 || n > 5)
        return NULL;
    uint16_t off = PCI_BAR0 + 4 * n;
    uint32_t low = pci_read32(d, off);
    if (low & 1) // I/O BAR
        return NULL;
    bool is64 = ((low >> 1) & 3) == 2;
    if (is64 && n == 5)
        return NULL;

    // size it: write all ones, see which address bits stick. Decoding is off meanwhile.
    uint16_t cmd = pci_read16(d, PCI_COMMAND);
    pci_write16(d, PCI_COMMAND, cmd & ~CMD_MEMORY);
    uint64_t high = is64 ? pci_read32(d, off + 4) : 0;
    pci_write32(d, off, 0xFFFFFFFF);
    uint64_t mask = pci_read32(d, off) & ~0xFULL;
    pci_write32(d, off, low);
    if (is64)
    {
        pci_write32(d, off + 4, 0xFFFFFFFF);
        mask |= (uint64_t)pci_read32(d, off + 4) << 32;
        pci_write32(d, off + 4, (uint32_t)high);
    }
    else
    {
        mask |= 0xFFFFFFFF00000000ULL;
    }
    pci_write16(d, PCI_COMMAND, cmd | CMD_MEMORY | CMD_BUS_MASTER);

    uint64_t phys = (high << 32) | (low & ~0xFULL);
    if (mask == 0 || mask == 0xFFFFFFFF00000000ULL || phys == 0)
        return NULL; // no address bits stick: no BAR; or the firmware gave it no address

    if (size != NULL)
        *size = ~mask + 1;
    return vmm_map_phys(phys, ~mask + 1, PTE_WRITE | PTE_PCD | PTE_PWT);
}

uint8_t pci_find_cap(struct pci_device *d, uint8_t id, uint8_t after)
{
    if (!(pci_read16(d, PCI_STATUS) & STATUS_CAPS))
        return 0;
    uint8_t off = (after == 0 ? pci_read8(d, PCI_CAPS) : pci_read8(d, after + 1)) & ~3;
    for (int i = 0; off != 0 && i < 48; i++) // bounded: a broken list must not hang the boot
    {
        if (pci_read8(d, off) == id)
            return off;
        off = pci_read8(d, off + 1) & ~3;
    }
    return 0;
}

static uint32_t rid(const struct pci_device *d) { return (uint32_t)d->bus << 8 | (uint32_t)d->dev << 3 | d->fn; }

static bool enable_msix(struct pci_device *d, uint8_t cap, int irq)
{
    uint32_t table = pci_read32(d, cap + 4); // BAR number in bits 0-2, offset in the rest
    volatile uint8_t *bar = pci_map_bar(d, table & 7, NULL);
    if (bar == NULL)
        return false;

    uint64_t addr;
    uint32_t data;
    irq_msi_message(rid(d), irq, &addr, &data);

    uint16_t ctrl = pci_read16(d, cap + 2);
    pci_write16(d, cap + 2, ctrl | (1 << 15) | (1 << 14)); // enable, every vector masked while we set up

    // entry 0; the others stay masked (their reset state)
    volatile uint32_t *entry = (volatile uint32_t *)(bar + (table & ~7u));
    entry[0] = (uint32_t)addr;
    entry[1] = (uint32_t)(addr >> 32);
    entry[2] = data;
    entry[3] = 0; // unmask
    d->msi_irq = irq;
    d->msix_entry = entry;

    pci_write16(d, cap + 2, (ctrl | (1 << 15)) & ~(1 << 14));
    return true;
}

static void enable_msi(struct pci_device *d, uint8_t cap, int irq)
{
    uint64_t addr;
    uint32_t data;
    irq_msi_message(rid(d), irq, &addr, &data);

    uint16_t ctrl = pci_read16(d, cap + 2);
    bool is64 = ctrl & (1 << 7);
    pci_write32(d, cap + 4, (uint32_t)addr);
    if (is64)
        pci_write32(d, cap + 8, (uint32_t)(addr >> 32));
    pci_write16(d, cap + (is64 ? 12 : 8), (uint16_t)data);
    if (ctrl & (1 << 8)) // per-vector masking: unmask vector 0
        pci_write32(d, cap + (is64 ? 16 : 12), 0);

    pci_write16(d, cap + 2, (ctrl & ~(7 << 4)) | 1); // one vector, enabled
    d->msi_irq = irq;
    d->msi_cap = cap;
}

// devices on legacy INTx, routed by pci_route_intx once the AML is loaded
#define MAX_INTX 8
static struct { struct pci_device *d; int irq; } intx[MAX_INTX];
static int nintx;

static int enable_intx(struct pci_device *d, irq_handler_t handler)
{
    uint8_t pin = pci_read8(d, PCI_INT_PIN);
    if (pin == 0 || pin > 4 || nintx == MAX_INTX)
        return -1;
    int irq = irq_alloc(handler);
    if (irq < 0)
        return -1;
    pci_write16(d, PCI_COMMAND, (pci_read16(d, PCI_COMMAND) | CMD_BUS_MASTER) & ~CMD_INTX_DISABLE);
    intx[nintx].d = d;
    intx[nintx++].irq = irq;
    return irq;
}

void pci_route_intx(void)
{
    uint32_t routed[MAX_INTX];
    for (int i = 0; i < nintx; i++)
    {
        struct pci_device *d = intx[i].d, *up = d;
        uint8_t pin = pci_read8(d, PCI_INT_PIN) - 1; // 0 = INTA
        for (; up->parent != NULL; up = up->parent) // each bridge rotates the pins of the slots below it
            pin = (pin + up->dev) % 4;
        bool level, active_low;
        int gsi = acpi_pci_gsi(up->bus, up->dev, pin, &level, &active_low);
        // shortcut: a line shared by two devices would need a list of handlers per irq; refused
        for (int k = 0; gsi >= 0 && k < i; k++)
            if (routed[k] == (uint32_t)gsi)
                gsi = -1;
        if (gsi < 0 || !irq_route_pci(gsi, intx[i].irq, level, active_low))
        {
            kprintf("pci %02x:%02x.%x: no route for its INT%c; it gets no interrupts\n",
                    d->bus, d->dev, d->fn, 'A' + pin);
            routed[i] = UINT32_MAX;
            continue;
        }
        routed[i] = gsi;
        kprintf("pci %02x:%02x.%x: INT%c is GSI %d (%s, active %s)\n", d->bus, d->dev, d->fn, 'A' + pin,
                gsi, level ? "level" : "edge", active_low ? "low" : "high");
    }
}

int pci_enable_irq(struct pci_device *d, irq_handler_t handler)
{
    uint8_t msix = pci_find_cap(d, CAP_MSIX, 0), msi = pci_find_cap(d, CAP_MSI, 0);
    if ((msix == 0 && msi == 0) || !irq_msi_available())
        return enable_intx(d, handler);

    int irq = irq_alloc(handler);
    if (irq < 0)
        return -1;

    // the device delivers MSIs as memory writes, so it needs bus mastering
    pci_write16(d, PCI_COMMAND, pci_read16(d, PCI_COMMAND) | CMD_BUS_MASTER | CMD_INTX_DISABLE);
    if (msix != 0 && enable_msix(d, msix, irq))
        return irq;
    if (msi == 0)
        return -1; // shortcut: the irq stays allocated; nothing gives irqs back yet

    enable_msi(d, msi, irq);
    return irq;
}

// Programs every device's MSI again with irq_msi_message's current destination: after
// apic_spread_irqs, so the irqs go to the cpus it picked (M45b)
void pci_move_msi(void)
{
    for (struct pci_device *d = pci_devices(); d != NULL; d = d->next)
    {
        if (d->msi_irq == 0)
            continue;
        uint64_t addr;
        uint32_t data;
        irq_msi_message(rid(d), d->msi_irq, &addr, &data);
        if (d->msix_entry != NULL)
        {
            d->msix_entry[3] = 1; // masked while the address changes
            d->msix_entry[0] = (uint32_t)addr;
            d->msix_entry[1] = (uint32_t)(addr >> 32);
            d->msix_entry[3] = 0;
        }
        else
        {
            pci_write32(d, d->msi_cap + 4, (uint32_t)addr); // the high half stays 0: the LAPIC is below 4 GiB
        }
    }
}
