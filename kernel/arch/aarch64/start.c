#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdbool.h>
#include "limine.h"

// M44 part 1: VEL OS's first aarch64 kernel. It boots on QEMU `virt` (UEFI, then Limine), maps the devices it needs,
// prints on the PL011 UART, takes exceptions through its own vectors and counts generic-timer interrupts from GICv3.
// shortcut: its own tiny printf and fixed QEMU `virt` addresses (UART 0x09000000, GICD 0x08000000, GICR 0x080a0000)
// instead of the shared kernel and ACPI/device tree; part 2 builds kernel/core on top of this

__attribute__((used, section(".limine_requests")))
static volatile uint64_t limine_base_revision[] = LIMINE_BASE_REVISION(6); // aarch64 needs 6 in Limine 12

__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request hhdm_request = { .id = LIMINE_HHDM_REQUEST_ID, .revision = 0 };

__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_address_request address_request = {
    .id = LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID, .revision = 0 };

__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request memmap_request = { .id = LIMINE_MEMMAP_REQUEST_ID, .revision = 0 };

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

// The first GiB of physical space (QEMU virt's devices) as device memory, at an L0 slot Limine leaves empty
#define DEVICE_BASE 0xffffff0000000000ULL
#define UART (DEVICE_BASE + 0x09000000ULL)
#define GICD (DEVICE_BASE + 0x08000000ULL)
#define GICR (DEVICE_BASE + 0x080a0000ULL)

static inline void mmio_write32(uint64_t addr, uint32_t value) { *(volatile uint32_t *)addr = value; }
static inline uint32_t mmio_read32(uint64_t addr) { return *(volatile uint32_t *)addr; }

#define read_sysreg(r) ({ uint64_t v_; __asm__ volatile("mrs %0, " #r : "=r"(v_)); v_; })
#define write_sysreg(r, v) __asm__ volatile("msr " #r ", %0" :: "r"((uint64_t)(v)))

static void halt(void)
{
    for (;;)
        __asm__ volatile("wfi");
}

// ---- the console ----

static void putc(char c)
{
    if (c == '\n')
        putc('\r');
    while (mmio_read32(UART + 0x18) & (1 << 5)) // FR.TXFF: the transmit FIFO is full
        ;
    mmio_write32(UART, (uint8_t)c);
}

static void puts_(const char *s)
{
    while (*s)
        putc(*s++);
}

static void put_num(uint64_t v, unsigned base)
{
    char buf[24];
    int n = 0;
    do
        buf[n++] = "0123456789abcdef"[v % base];
    while ((v /= base) != 0);
    while (n > 0)
        putc(buf[--n]);
}

// %s, %d (unsigned), %x, %lx and %%: all this part needs
static void kprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    for (; *fmt; fmt++)
    {
        if (*fmt != '%')
        {
            putc(*fmt);
            continue;
        }
        fmt++;
        bool is_long = *fmt == 'l';
        if (is_long)
            fmt++;
        switch (*fmt)
        {
        case 's': puts_(va_arg(ap, const char *)); break;
        case 'd': put_num(is_long ? va_arg(ap, uint64_t) : va_arg(ap, unsigned), 10); break;
        case 'x': put_num(is_long ? va_arg(ap, uint64_t) : va_arg(ap, unsigned), 16); break;
        case '%': putc('%'); break;
        default: putc('?'); break;
        }
    }
    va_end(ap);
}

// ---- mapping the devices ----

static uint64_t device_table[512] __attribute__((aligned(4096))); // an L1 table: 1 GiB blocks

static bool map_devices(void)
{
    uint64_t hhdm = hhdm_request.response->offset;
    struct limine_executable_address_response *a = address_request.response;
    uint64_t tcr = read_sysreg(tcr_el1);
    if (((tcr >> 16) & 63) != 16 || ((tcr >> 30) & 3) != 2) // T1SZ 16 (48-bit), TG1 4 KiB
        return false;

    // Device-nGnRnE is attribute byte 0x00: any MAIR slot Limine left at 0 is one
    uint64_t mair = read_sysreg(mair_el1);
    int attr = -1;
    for (int i = 7; i >= 0 && attr < 0; i--)
        if (((mair >> (i * 8)) & 0xff) == 0)
            attr = i;
    if (attr < 0)
        return false;

    uint64_t table_phys = (uint64_t)device_table - a->virtual_base + a->physical_base;
    device_table[0] = 0x0 | 1 | (uint64_t)attr << 2 | 1 << 10 | 1ULL << 53 | 1ULL << 54; // block, AF, PXN, UXN
    __asm__ volatile("dsb ishst");
    uint64_t *l0 = (uint64_t *)(hhdm + (read_sysreg(ttbr1_el1) & 0x0000fffffffff000ULL));
    unsigned slot = (DEVICE_BASE >> 39) & 511;
    if (l0[slot] & 1)
        return false; // Limine used it after all
    l0[slot] = table_phys | 3;
    __asm__ volatile("dsb ishst; isb");
    return true;
}

// ---- exceptions ----

struct frame { uint64_t x[31], elr, spsr, esr; };

static volatile uint64_t ticks, breakpoints;
static uint64_t timer_interval;

void exception(uint64_t kind, struct frame *f)
{
    if (kind == 1) // IRQ
    {
        uint32_t intid = (uint32_t)read_sysreg(icc_iar1_el1);
        if (intid == 27) // the virtual timer's PPI
        {
            ticks++;
            write_sysreg(cntv_tval_el0, timer_interval);
        }
        if (intid < 1020)
            write_sysreg(icc_eoir1_el1, intid);
        return;
    }
    uint32_t ec = (uint32_t)(f->esr >> 26);
    if (kind == 0 && ec == 0x3c) // brk
    {
        breakpoints++;
        f->elr += 4;
        return;
    }
    kprintf("panic: exception %d, ESR %lx at %lx, FAR %lx\n", (unsigned)kind, f->esr, f->elr, read_sysreg(far_el1));
    halt();
}

extern char vectors[];
static uint8_t exception_stack[16384] __attribute__((aligned(16)));

// ---- GICv3 and the timer ----

static void gic_init(void)
{
    mmio_write32(GICD + 0x0, (1 << 4) | (1 << 1)); // GICD_CTLR: ARE_NS, EnableGrp1NS
    uint32_t waker = mmio_read32(GICR + 0x14);
    mmio_write32(GICR + 0x14, waker & ~2u); // GICR_WAKER: clear ProcessorSleep
    while (mmio_read32(GICR + 0x14) & 4)    // until ChildrenAsleep clears
        ;
    uint64_t sgi = GICR + 0x10000;
    mmio_write32(sgi + 0x80, mmio_read32(sgi + 0x80) | (1u << 27));    // GICR_IGROUPR0: group 1
    *(volatile uint8_t *)(sgi + 0x400 + 27) = 0x80;                      // GICR_IPRIORITYR
    mmio_write32(sgi + 0x100, 1u << 27);                                 // GICR_ISENABLER0
    write_sysreg(icc_sre_el1, read_sysreg(icc_sre_el1) | 1);
    __asm__ volatile("isb");
    write_sysreg(icc_pmr_el1, 0xff);
    write_sysreg(icc_igrpen1_el1, 1);
    __asm__ volatile("isb");
}

void kmain(void)
{
    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision) || hhdm_request.response == NULL
        || address_request.response == NULL || !map_devices())
        halt(); // no console yet: nothing to say it on

    kprintf("VEL OS aarch64: booted at EL%d, kernel at %lx\n", (unsigned)(read_sysreg(currentel) >> 2) & 3,
            address_request.response->virtual_base);
    uint64_t usable = 0;
    if (memmap_request.response != NULL)
        for (uint64_t i = 0; i < memmap_request.response->entry_count; i++)
            if (memmap_request.response->entries[i]->type == LIMINE_MEMMAP_USABLE)
                usable += memmap_request.response->entries[i]->length;
    kprintf("aarch64: %d MiB usable memory\n", (unsigned)(usable >> 20));

    // Limine starts the kernel on SP_EL0 and leaves SP_EL1, the stack exceptions run on, pointing nowhere
    if ((read_sysreg(spsel) & 1) == 0)
        __asm__ volatile("msr spsel, #1; mov sp, %0; msr spsel, #0" :: "r"(exception_stack + sizeof(exception_stack)) : "memory");
    write_sysreg(vbar_el1, (uint64_t)vectors);
    __asm__ volatile("isb; brk #0");
    kprintf("aarch64: exception vectors: %d breakpoint taken and returned\n", (unsigned)breakpoints);

    gic_init();
    uint64_t freq = read_sysreg(cntfrq_el0);
    timer_interval = freq / 100; // 100 Hz
    write_sysreg(cntv_tval_el0, timer_interval);
    write_sysreg(cntv_ctl_el0, 1);
    __asm__ volatile("msr daifclr, #2");
    uint64_t start = read_sysreg(cntvct_el0);
    while (read_sysreg(cntvct_el0) - start < freq / 2) // half a second
        __asm__ volatile("wfi");
    kprintf("aarch64: timer at %d Hz, %d ticks in half a second\n", (unsigned)freq, (unsigned)ticks);
    kprintf("aarch64: ok\n");
    halt();
}
