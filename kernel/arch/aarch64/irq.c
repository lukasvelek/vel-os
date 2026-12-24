#include <stddef.h>
#include <stdint.h>
#include "arch/percpu.h"
#include "arch/smp.h"
#include "arch/trap.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/profile.h"
#include "core/spinlock.h"
#include "drivers/acpi.h"
#include "drivers/serial.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

// The GICv3: a distributor for the devices' lines (SPIs, intid 32-1019), a redistributor in every cpu for its own
// interrupts (SGIs 0-15 from other cpus, PPIs 16-31), and the ITS, which turns PCI devices' messages into LPIs (8192 and up).
// shortcut: GICv3 only (QEMU's gic-version=3, servers since 2015); a Raspberry Pi 4's GICv2 needs its own few functions

#define DEVICE (PTE_WRITE | PTE_PCD | PTE_PWT)
#define PPI_TIMER 27 // the virtual timer
#define FIRST_LPI 8192

static irq_handler_t handlers[IRQ_COUNT];
static uint8_t irq_of_spi[1020]; // irq + 1; 0: none
static volatile uint32_t *gicd;
static struct { uint64_t phys, len; } gicr_range[4];
static int gicr_ranges;

static volatile uint64_t *reg64(volatile uint32_t *base, uint32_t off) { return (volatile uint64_t *)((volatile uint8_t *)base + off); }
static volatile uint32_t *reg32(volatile uint32_t *base, uint32_t off) { return base + off / 4; }

void irq_register(int irq, irq_handler_t handler)
{
    handlers[irq] = handler;
}

int irq_alloc(irq_handler_t handler)
{
    for (int irq = IRQ_MSI_FIRST; irq < IRQ_COUNT; irq++)
        if (__sync_bool_compare_and_swap(&handlers[irq], NULL, handler))
            return irq;
    return -1;
}

void irq_dispatch(struct interrupt_frame *f)
{
    uint32_t intid = (uint32_t)read_sysreg(icc_iar1_el1) & 0xFFFFFF;
    if (intid >= 1020 && intid < FIRST_LPI)
        return; // spurious
    int irq = intid == PPI_TIMER ? IRQ_TIMER : intid == SGI_RESCHEDULE ? IRQ_RESCHEDULE
            : intid >= FIRST_LPI && intid < FIRST_LPI + IRQ_COUNT ? (int)(intid - FIRST_LPI)
            : intid >= 32 && intid < 1020 ? irq_of_spi[intid] - 1 : -1;
    if (irq == IRQ_TIMER)
        profile_sample(f->pc, (f->pstate & 15) == 0);
    // finished before it is handled: the timer handler may switch to another thread. A line that is still raised comes
    // again only once interrupts are on, and by then its handler has silenced the device
    write_sysreg(icc_eoir1_el1, intid);
    isb();
    if (intid == SGI_STOP)
        smp_stopped();
    if (irq >= 0 && handlers[irq] != NULL)
        handlers[irq]();
}

void irq_send(uint64_t mpidr, uint32_t sgi)
{
    uint64_t aff0 = mpidr & 0xFF;
    uint64_t v = (mpidr >> 32 & 0xFF) << 48 | (mpidr >> 16 & 0xFF) << 32 | (mpidr >> 8 & 0xFF) << 16
               | (aff0 >> 4) << 44 | (uint64_t)sgi << 24 | 1ULL << (aff0 & 15);
    __asm__ volatile("dsb ishst" : : : "memory");
    write_sysreg(icc_sgi1r_el1, v);
    isb();
}

// ---- the ITS ----

static volatile uint32_t *its;
static uint64_t its_phys;
static uint64_t *its_commands, *its_devices; // a page of 32-byte commands; the first level of the device table
static uint32_t its_next;
static uint8_t *lpi_config;
// shortcut: every message goes to the first cpu; a collection per cpu (and LPI tables for each) spreads them
static uint64_t its_target; // its redistributor
static uint64_t itts[256];  // a page per device with messages: which LPI each event is
static uint32_t itt_rid[256];
static int nitts;
static spinlock_t its_lock = SPINLOCK_INIT;

static uint8_t lpi_tables[65536 + 16384] __attribute__((aligned(65536))); // the pending bits, then the priorities

static void its_command(uint64_t a, uint64_t b, uint64_t c)
{
    uint64_t *cmd = its_commands + its_next * 4;
    cmd[0] = a, cmd[1] = b, cmd[2] = c, cmd[3] = 0;
    its_next = (its_next + 1) % (PAGE_SIZE / 32);
    __asm__ volatile("dsb sy" : : : "memory");
    *reg64(its, 0x88) = its_next * 32; // GITS_CWRITER
    for (int i = 0; i < 10000000 && *reg64(its, 0x90) != its_next * 32; i++) // GITS_CREADR
        cpu_relax();
}

static void its_sync(void) { its_command(0x05, 0, its_target); }

static bool its_init(uint64_t phys)
{
    const uint64_t cached = 7ULL << 59 | 1ULL << 10; // inner write-back, shared by all cpus
    volatile uint32_t *r = vmm_map_phys(phys, 0x20000, DEVICE);
    volatile uint32_t *me = this_cpu()->gicr;
    uint64_t typer = *reg64(r, 8);
    if (!(typer & 1) || !(*reg32(me, 8) & 1)) // physical LPIs in the ITS and in the redistributor (GICR_TYPER)
        return false;
    *reg32(r, 0) = 0;
    for (int i = 0; i < 10000000 && !(*reg32(r, 0) & (1u << 31)); i++) // GITS_CTLR.Quiescent
        cpu_relax();

    // this cpu's LPI tables: 16384 interrupt numbers, of which the first half are not LPIs
    lpi_config = lpi_tables + 65536;
    memset(lpi_config, 0xA2, 8192); // priority 0xA0, disabled
    *reg64(me, 0x70) = vmm_symbol_phys(lpi_config) | 7ULL << 7 | 1ULL << 10 | 13; // GICR_PROPBASER, 14 bits of numbers
    *reg64(me, 0x78) = vmm_symbol_phys(lpi_tables) | 7ULL << 7 | 1ULL << 10 | 1ULL << 62; // GICR_PENDBASER: all zeros
    __asm__ volatile("dsb sy" : : : "memory");
    *reg32(me, 0) |= 1; // GICR_CTLR.EnableLPIs

    for (int i = 0; i < 8; i++)
    {
        volatile uint64_t *baser = reg64(r, 0x100 + 8 * i);
        uint32_t type = *baser >> 56 & 7;
        if (type != 1 && type != 4) // devices, collections
            continue;
        uint64_t page = pmm_alloc(), v = 1ULL << 63 | cached | page; // one 4 KiB page
        if (type == 1)
        {
            *baser = v | 1ULL << 62; // two levels: a page of pages
            if (!(*baser & (1ULL << 62)))
                return false; // shortcut: an ITS without two-level tables needs a big table in one piece
            its_devices = PHYS_TO_VIRT(page);
        }
        else
            *baser = v;
    }
    uint64_t commands = pmm_alloc();
    its_commands = PHYS_TO_VIRT(commands);
    *reg64(r, 0x80) = 1ULL << 63 | cached | commands; // GITS_CBASER
    *reg64(r, 0x88) = 0;
    *reg32(r, 0) = 1;
    its = r;
    its_phys = phys;
    return true;
}

bool irq_msi_available(void) { return its != NULL; }

// the page with rid's events, telling the ITS about the device the first time
static bool its_device(uint32_t rid)
{
    for (int i = 0; i < nitts; i++)
        if (itt_rid[i] == rid)
            return true;
    if (nitts == 256)
        return false;
    uint32_t entry = (uint32_t)PAGE_SIZE / ((*reg64(its, 0x100) >> 48 & 31) + 1); // devices per page of the second level
    if (its_devices[rid / entry] == 0)
        its_devices[rid / entry] = 1ULL << 63 | pmm_alloc();
    __asm__ volatile("dsb sy" : : : "memory");
    itts[nitts] = pmm_alloc();
    itt_rid[nitts] = rid;
    its_command(0x08 | (uint64_t)rid << 32, 0, 1ULL << 63 | itts[nitts]); // MAPD, one bit of event numbers
    nitts++;
    return true;
}

// shortcut: the PCI requester's number is taken for the ITS's device number, as on every machine whose IORT maps them 1:1
void irq_msi_message(uint32_t rid, int irq, uint64_t *addr, uint32_t *data)
{
    uint64_t flags = spin_lock_irqsave(&its_lock);
    if (its_device(rid))
    {
        lpi_config[irq] = 0xA3; // enabled
        __asm__ volatile("dsb sy" : : : "memory");
        its_command(0x0A | (uint64_t)rid << 32, (uint64_t)(FIRST_LPI + irq) << 32, 0); // MAPTI: event 0, collection 0
        its_command(0x0C | (uint64_t)rid << 32, 0, 0);                                   // INV: read the priority again
        its_sync();
    }
    spin_unlock_irqrestore(&its_lock, flags);
    *addr = its_phys + 0x10040; // GITS_TRANSLATER
    *data = 0;
}

// ---- the distributor and the redistributors ----

static void wait_rwp(volatile uint32_t *ctlr, uint32_t bit)
{
    for (int i = 0; i < 10000000 && (*ctlr & bit); i++)
        cpu_relax();
}

static uint64_t gicr_phys; // the one find_gicr found last

static volatile uint32_t *find_gicr(uint64_t mpidr)
{
    uint32_t want = (uint32_t)((mpidr >> 32 & 0xFF) << 24 | (mpidr & 0xFFFFFF));
    for (int i = 0; i < gicr_ranges; i++)
        for (uint64_t off = 0; off < gicr_range[i].len; )
        {
            volatile uint32_t *r = vmm_map_phys(gicr_range[i].phys + off, 0x20000, DEVICE);
            uint64_t typer = *reg64(r, 8);
            gicr_phys = gicr_range[i].phys + off;
            if ((uint32_t)(typer >> 32) == want)
                return r;
            off += typer & 2 ? 0x40000 : 0x20000; // VLPIS: two more frames
            if (typer & (1 << 4))
                break; // the last one of this range
        }
    return NULL;
}

void irqchip_init_cpu(void)
{
    struct cpu *cpu = this_cpu();
    volatile uint32_t *r = cpu->gicr = find_gicr(cpu->mpidr);
    if (r == NULL)
        panic("GIC: no redistributor for cpu %u (mpidr %lx)", cpu->id, cpu->mpidr);
    *reg32(r, 0x14) &= ~2u;                                  // GICR_WAKER: awake
    for (int i = 0; i < 10000000 && (*reg32(r, 0x14) & 4); i++)
        cpu_relax();
    volatile uint32_t *sgi = reg32(r, 0x10000);
    *reg32(sgi, 0x180) = UINT32_MAX;                         // all off
    *reg32(sgi, 0x80) = UINT32_MAX;                          // group 1
    for (int i = 0; i < 32; i += 4)
        *reg32(sgi, 0x400 + i) = 0xA0A0A0A0;                 // one priority for all
    *reg32(sgi, 0x100) = 1u << PPI_TIMER | 1u << SGI_RESCHEDULE | 1u << SGI_STOP;
    wait_rwp(reg32(r, 0), 1u << 3);
    write_sysreg(icc_sre_el1, read_sysreg(icc_sre_el1) | 1);
    isb();
    write_sysreg(icc_pmr_el1, 0xFF);
    write_sysreg(icc_bpr1_el1, 0);
    write_sysreg(icc_ctlr_el1, 0);
    write_sysreg(icc_igrpen1_el1, 1);
    isb();
}

static void enable_spi(uint32_t intid, int irq, bool level)
{
    irq_of_spi[intid] = (uint8_t)(irq + 1);
    uint32_t bit = 1u << (intid % 32), conf = 2u << (intid % 16 * 2);
    static spinlock_t lock = SPINLOCK_INIT;
    uint64_t flags = spin_lock_irqsave(&lock);
    *reg32(gicd, 0x80 + intid / 32 * 4) |= bit;
    ((volatile uint8_t *)gicd)[0x400 + intid] = 0xA0;
    uint32_t c = *reg32(gicd, 0xC00 + intid / 16 * 4);
    *reg32(gicd, 0xC00 + intid / 16 * 4) = level ? c & ~conf : c | conf;
    *reg64(gicd, 0x6000 + 8 * intid) = this_cpu()->mpidr;
    *reg32(gicd, 0x100 + intid / 32 * 4) = bit;
    spin_unlock_irqrestore(&lock, flags);
}

bool irq_route_pci(uint32_t gsi, int irq, bool level, bool active_low)
{
    (void)active_low; // the GIC only knows high; the board inverts
    if (gsi < 32 || gsi >= 1020)
        return false;
    enable_spi(gsi, irq, level);
    return true;
}

void serial_map(void); // serial.c

void irqchip_init(void)
{
    serial_map(); // the first moment devices can be mapped and ACPI says where they are
    struct sdt_header *madt = acpi_find("APIC");
    if (madt == NULL)
        panic("ACPI: no MADT");
    uint64_t dist = 0, its_at = 0;
    uint8_t *p = (uint8_t *)(madt + 1) + 8, *end = (uint8_t *)madt + madt->length;
    for (; p + 2 <= end && p[1] >= 2; p += p[1])
    {
        uint64_t base = 0;
        uint32_t len;
        if (p[0] == 0x0C) // GICD
            memcpy(&dist, p + 8, 8);
        else if (p[0] == 0x0E && gicr_ranges < 4) // GICR: a range of redistributors
        {
            memcpy(&base, p + 4, 8), memcpy(&len, p + 12, 4);
            gicr_range[gicr_ranges].phys = base, gicr_range[gicr_ranges++].len = len;
        }
        else if (p[0] == 0x0F && its_at == 0) // GIC ITS. shortcut: the first one only
            memcpy(&its_at, p + 8, 8);
    }
    if (dist == 0 || gicr_ranges == 0)
        panic("this machine has no GICv3");
    gicd = vmm_map_phys(dist, 0x10000, DEVICE);
    *gicd = 0;
    wait_rwp(gicd, 1u << 31);
    *gicd = 1 << 4 | 1 << 1; // affinity routing, group 1
    wait_rwp(gicd, 1u << 31);
    irqchip_init_cpu();
    if (its_at != 0 && its_init(its_at))
    {
        if (*reg64(its, 8) & (1 << 19)) // GITS_TYPER.PTA
        {
            find_gicr(this_cpu()->mpidr);
            its_target = gicr_phys;
        }
        else
            its_target = (*reg64(this_cpu()->gicr, 8) >> 8 & 0xFFFF) << 16;
        its_command(0x09, 0, 1ULL << 63 | its_target); // MAPC: collection 0
        its_sync();
    }
    kprintf("GICv3: %s\n", its != NULL ? "with an ITS for PCI messages" : "no ITS, PCI devices use their lines");
}

void irq_enable_line(uint32_t intid, int irq) { enable_spi(intid, irq, true); } // serial.c
