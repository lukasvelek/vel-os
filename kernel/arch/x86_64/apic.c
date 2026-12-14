#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/pic.h"
#include "core/kprintf.h"
#include "core/spinlock.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

struct madt {
    struct sdt_header header;
    uint32_t lapic_address;
    uint32_t flags;
    uint8_t entries[];      // {type, length, ...} records
} __attribute__((packed));

#define MADT_IOAPIC          1
#define MADT_IRQ_OVERRIDE    2
#define MADT_LAPIC_OVERRIDE  5

// ---- registers ----

#define MSR_APIC_BASE        0x1B
#define APIC_BASE_ENABLE     (1 << 11)

#define LAPIC_ID             0x020
#define LAPIC_TPR            0x080
#define LAPIC_EOI            0x0B0
#define LAPIC_ICR_LOW        0x300
#define LAPIC_ICR_HIGH       0x310
#define LAPIC_SVR            0x0F0
#define LAPIC_LVT_TIMER      0x320
#define LAPIC_LVT_LINT0      0x350
#define LAPIC_TIMER_INITIAL  0x380
#define LAPIC_TIMER_CURRENT  0x390
#define LAPIC_TIMER_DIVIDE   0x3E0

#define LVT_MASKED           (1 << 16)
#define LVT_TIMER_PERIODIC   (1 << 17)
#define LVT_TIMER_TSC_DEADLINE (2 << 17)
#define MSR_TSC_DEADLINE     0x6E0
#define SVR_ENABLE           (1 << 8)
#define TIMER_DIVIDE_16      0x3
#define ICR_NMI              (4 << 8)
#define ICR_PENDING          (1 << 12)

#define IOAPIC_VERSION       0x01
#define IOAPIC_REDIRECT(n)   (0x10 + 2 * (n))
#define REDIRECT_ACTIVE_LOW  (1 << 13)
#define REDIRECT_LEVEL       (1 << 15)
#define REDIRECT_MASKED      (1 << 16)

#define MAX_IOAPICS 8

struct ioapic {
    volatile uint32_t *regs;
    uint32_t gsi_base, gsi_count;
};

struct irq_override {
    bool present;
    uint32_t gsi;
    uint16_t flags;         // MPS INTI flags: bits 0-1 polarity, bits 2-3 trigger mode
};

static volatile uint32_t *lapic;    // same address on every CPU; each one sees its own LAPIC
static struct ioapic ioapics[MAX_IOAPICS];
static int ioapic_count;
static struct irq_override overrides[16];
static spinlock_t ioapic_lock = SPINLOCK_INIT;  // IOREGSEL + IOWIN is a two-step access
static uint32_t lapic_ticks_per_second;
static uint32_t bsp_lapic_id;

static uint32_t lapic_read(uint32_t reg)
{
    return lapic[reg / 4];
}

static void lapic_write(uint32_t reg, uint32_t value)
{
    lapic[reg / 4] = value;
}

static uint32_t ioapic_read(struct ioapic *io, uint32_t reg)
{
    io->regs[0] = reg;      // IOREGSEL
    return io->regs[4];     // IOWIN at +0x10
}

static void ioapic_write(struct ioapic *io, uint32_t reg, uint32_t value)
{
    io->regs[0] = reg;
    io->regs[4] = value;
}

static void *map_mmio(uint64_t phys)
{
    return vmm_map_phys(phys, PAGE_SIZE, PTE_WRITE | PTE_PCD | PTE_PWT); // uncached
}

static void parse_madt(struct madt *madt)
{
    uint64_t lapic_phys = madt->lapic_address;
    uint8_t *p = madt->entries;
    uint8_t *end = (uint8_t *)madt + madt->header.length;

    while (p + 2 <= end && p[1] >= 2)
    {
        if (p[0] == MADT_IOAPIC && ioapic_count < MAX_IOAPICS)
        {
            uint32_t addr, gsi_base;
            memcpy(&addr, p + 4, 4);
            memcpy(&gsi_base, p + 8, 4);

            struct ioapic *io = &ioapics[ioapic_count++];
            io->regs = map_mmio(addr);
            io->gsi_base = gsi_base;
            io->gsi_count = ((ioapic_read(io, IOAPIC_VERSION) >> 16) & 0xFF) + 1;
        }
        else if (p[0] == MADT_IRQ_OVERRIDE && p[3] < 16) // p[2] = bus (always ISA), p[3] = ISA IRQ
        {
            struct irq_override *o = &overrides[p[3]];
            o->present = true;
            memcpy(&o->gsi, p + 4, 4);
            memcpy(&o->flags, p + 8, 2);
        }
        else if (p[0] == MADT_LAPIC_OVERRIDE)
        {
            memcpy(&lapic_phys, p + 4, 8);
        }

        p += p[1];
    }

    if (ioapic_count == 0)
        panic("ACPI: MADT lists no IOAPIC");

    lapic = map_mmio(lapic_phys);
}

static struct ioapic *ioapic_for(uint32_t gsi)
{
    for (int i = 0; i < ioapic_count; i++)
        if (gsi >= ioapics[i].gsi_base && gsi < ioapics[i].gsi_base + ioapics[i].gsi_count)
            return &ioapics[i];

    panic("no IOAPIC handles GSI %u", gsi);
}

void apic_init(void)
{
    pic_disable();
    struct madt *madt = (struct madt *)acpi_find("APIC");
    if (madt == NULL)
        panic("ACPI: no MADT, so no APIC to use");
    parse_madt(madt);

    // firmware may leave entries enabled; start with everything masked, drivers route their own
    for (int i = 0; i < ioapic_count; i++)
        for (uint32_t n = 0; n < ioapics[i].gsi_count; n++)
            ioapic_write(&ioapics[i], IOAPIC_REDIRECT(n), REDIRECT_MASKED);

    lapic_init();
    bsp_lapic_id = lapic_id();
    kprintf("APIC: local APIC id %u, %d IOAPIC(s)\n", lapic_id(), ioapic_count);
}

void lapic_init(void)
{
    // shortcut: xAPIC (MMIO) only; firmware that leaves x2APIC on needs the MSR interface
    wrmsr(MSR_APIC_BASE, rdmsr(MSR_APIC_BASE) | APIC_BASE_ENABLE);
    lapic_write(LAPIC_TPR, 0);                    // accept every priority
    lapic_write(LAPIC_LVT_LINT0, LVT_MASKED);     // the 8259 wire: nothing should come from there now
    lapic_write(LAPIC_SVR, SVR_ENABLE | SPURIOUS_VECTOR);
}

uint32_t lapic_id(void)
{
    return lapic_read(LAPIC_ID) >> 24;
}

void lapic_eoi(void)
{
    lapic_write(LAPIC_EOI, 0);
}

static void send_icr(uint32_t dest_lapic_id, uint32_t low)
{
    uint64_t flags = irq_save();               // an interrupt on this cpu must not send between the two writes
    while (lapic_read(LAPIC_ICR_LOW) & ICR_PENDING)
        __builtin_ia32_pause();
    lapic_write(LAPIC_ICR_HIGH, dest_lapic_id << 24);
    lapic_write(LAPIC_ICR_LOW, low);           // writing the low half sends it
    irq_restore(flags);
}

void lapic_send_ipi(uint32_t dest_lapic_id, uint8_t vector)
{
    send_icr(dest_lapic_id, vector);           // fixed delivery, physical destination
}

void lapic_send_nmi(uint32_t dest_lapic_id)
{
    send_icr(dest_lapic_id, ICR_NMI);
}

// Counts LAPIC timer ticks during 10 ms measured by PIT channel 2, which needs no interrupt
static uint32_t calibrate_lapic_timer(void)
{
    const uint16_t pit_count = 1193182 / 100;

    outb(0x61, (inb(0x61) & ~0x02) | 0x01);   // speaker off, channel 2 gate on
    outb(0x43, 0xB0);                         // channel 2, low then high byte, mode 0 (one-shot)
    outb(0x42, pit_count & 0xFF);
    outb(0x42, pit_count >> 8);

    uint8_t gate = inb(0x61) & ~0x01;
    outb(0x61, gate);                         // a rising gate edge (re)starts the count
    lapic_write(LAPIC_TIMER_DIVIDE, TIMER_DIVIDE_16);
    lapic_write(LAPIC_TIMER_INITIAL, UINT32_MAX);
    outb(0x61, gate | 0x01);

    while (!(inb(0x61) & 0x20))               // channel 2 output goes high when it reaches 0
        __builtin_ia32_pause();

    uint32_t elapsed = UINT32_MAX - lapic_read(LAPIC_TIMER_CURRENT);
    lapic_write(LAPIC_TIMER_INITIAL, 0);      // stop
    kassert(elapsed > 0);
    return elapsed * 100;
}

void lapic_timer_start(uint32_t hz)
{
    if (lapic_ticks_per_second == 0)          // the BSP measures; all LAPIC timers run at the same rate
        lapic_ticks_per_second = calibrate_lapic_timer();

    lapic_write(LAPIC_TIMER_DIVIDE, TIMER_DIVIDE_16);
    lapic_write(LAPIC_LVT_TIMER, LVT_TIMER_PERIODIC | (IRQ_BASE + IRQ_LAPIC_TIMER));
    lapic_write(LAPIC_TIMER_INITIAL, lapic_ticks_per_second / hz);
}

void lapic_timer_oneshot_start(bool tsc_deadline)
{
    if (lapic_ticks_per_second == 0)
        lapic_ticks_per_second = calibrate_lapic_timer();

    lapic_write(LAPIC_TIMER_DIVIDE, TIMER_DIVIDE_16);
    lapic_write(LAPIC_LVT_TIMER, (tsc_deadline ? LVT_TIMER_TSC_DEADLINE : 0) | (IRQ_BASE + IRQ_LAPIC_TIMER));
    __asm__ volatile ("mfence" : : : "memory"); // the SDM: the mode change before any deadline write
}

void lapic_timer_at_tsc(uint64_t tsc)
{
    wrmsr(MSR_TSC_DEADLINE, tsc);
}

void lapic_timer_in(uint64_t ns)
{
    uint64_t count = 0;
    if (ns != UINT64_MAX)
    {
        // too far: fires early and is rearmed. Capped at 10 s, ns * rate fits 64 bits
        uint64_t c = (ns < 10000000000ULL ? ns : 10000000000ULL) * lapic_ticks_per_second / 1000000000;
        count = c == 0 ? 1 : c > UINT32_MAX ? UINT32_MAX : c;
    }
    lapic_write(LAPIC_TIMER_INITIAL, (uint32_t)count);
}

static void ioapic_route_gsi(uint32_t gsi, uint32_t low);

void ioapic_route(int isa_irq)
{
    kassert(isa_irq >= 0 && isa_irq < 16);

    // ISA IRQs are edge triggered, active high unless the MADT says otherwise
    uint32_t gsi = isa_irq;
    uint32_t low = IRQ_BASE + isa_irq;
    struct irq_override *o = &overrides[isa_irq];

    if (o->present)
    {
        gsi = o->gsi;
        if ((o->flags & 0x3) == 0x3)
            low |= REDIRECT_ACTIVE_LOW;
        if (((o->flags >> 2) & 0x3) == 0x3)
            low |= REDIRECT_LEVEL;
    }

    ioapic_route_gsi(gsi, low);
}

bool ioapic_route_pci(uint32_t gsi, int irq, bool level, bool active_low)
{
    bool found = false;
    for (int i = 0; i < ioapic_count; i++)
        found |= gsi >= ioapics[i].gsi_base && gsi < ioapics[i].gsi_base + ioapics[i].gsi_count;
    if (!found)
        return false;
    ioapic_route_gsi(gsi, (IRQ_BASE + irq) | (level ? REDIRECT_LEVEL : 0) | (active_low ? REDIRECT_ACTIVE_LOW : 0));
    return true;
}

// which cpu (its LAPIC id + 1) takes each irq; 0: the BSP. apic_spread_irqs fills it once all cpus run
static uint32_t irq_dest[IRQ_COUNT];

static uint32_t dest_of(uint32_t vector)
{
    int irq = (int)vector - IRQ_BASE;
    return irq >= 0 && irq < IRQ_COUNT && irq_dest[irq] != 0 ? irq_dest[irq] - 1 : bsp_lapic_id;
}

// low: the redirection entry's low half (vector and flags)
static void ioapic_route_gsi(uint32_t gsi, uint32_t low)
{
    struct ioapic *io = ioapic_for(gsi);
    uint32_t pin = gsi - io->gsi_base;

    uint64_t flags = spin_lock_irqsave(&ioapic_lock);
    ioapic_write(io, IOAPIC_REDIRECT(pin) + 1, dest_of(low & 0xFF) << 24); // destination first, then unmask
    ioapic_write(io, IOAPIC_REDIRECT(pin), low);
    spin_unlock_irqrestore(&ioapic_lock, flags);
}

void apic_msi_message(int irq, uint64_t *addr, uint32_t *data)
{
    *addr = 0xFEE00000 | (uint64_t)dest_of(IRQ_BASE + irq) << 12; // fixed delivery to one cpu
    *data = IRQ_BASE + irq;                            // edge triggered
}

// Spreads the device irqs over the cpus with these LAPIC ids, round robin (M45b), and moves the
// IOAPIC's routed pins there; MSIs move when pci_move_msi programs them again.
// shortcut: a fixed spread, not by load (no irqbalance); pin busy devices to cpus if it matters
void apic_spread_irqs(const uint32_t *ids, uint32_t n)
{
    for (int irq = 0; irq < IRQ_COUNT; irq++)
        if (irq != IRQ_LAPIC_TIMER)
            irq_dest[irq] = ids[irq % n] + 1;
    uint64_t flags = spin_lock_irqsave(&ioapic_lock);
    for (int i = 0; i < ioapic_count; i++)
        for (uint32_t pin = 0; pin < ioapics[i].gsi_count; pin++)
        {
            uint32_t low = ioapic_read(&ioapics[i], IOAPIC_REDIRECT(pin));
            if (!(low & REDIRECT_MASKED) && (low & 0xFF) >= IRQ_BASE && (low & 0xFF) < IRQ_BASE + IRQ_COUNT)
            {
                ioapic_write(&ioapics[i], IOAPIC_REDIRECT(pin), low | REDIRECT_MASKED);
                ioapic_write(&ioapics[i], IOAPIC_REDIRECT(pin) + 1, dest_of(low & 0xFF) << 24);
                ioapic_write(&ioapics[i], IOAPIC_REDIRECT(pin), low);
            }
        }
    spin_unlock_irqrestore(&ioapic_lock, flags);
}
