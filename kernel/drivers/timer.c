#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/apic.h"
#include "core/kprintf.h"
#include "mm/vmm.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/percpu.h"
#include "core/sched.h"
#include "drivers/timer.h"

static volatile uint64_t ticks;
static uint32_t tick_hz;

static void timer_irq(void)
{
    if(this_cpu()->id == 0) // every cpu has its own timer, but only one may count time
    {
        ticks++;
        sched_wake_expired(timer_ns());
    }
    schedule(); // every tick (10 ms at 100 hz) the next thread gets the cpu
}

// ---- the clock: the TSC, calibrated against the HPET ----

#define HPET_CAPS    0x00 // bits 32-63: counter period in femtoseconds
#define HPET_CONFIG  0x10 // bit 0: counter runs
#define HPET_COUNTER 0xF0

struct hpet_table {
    struct sdt_header header;
    uint32_t block_id;
    uint8_t space, bit_width, bit_offset, access_size; // generic address: space 0 = memory
    uint64_t address;
} __attribute__((packed));

static uint64_t tsc_boot; // the TSC when calibrated
static uint64_t tsc_mult; // ns = ((tsc - tsc_boot) * tsc_mult) >> 32; 0 until calibrated

static void cpuid(uint32_t leaf, uint32_t r[4])
{
    __asm__ volatile ("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(0));
}

// Counts TSC cycles over 20 ms of the HPET (polled, so it works before interrupts are on).
static void tsc_calibrate(void)
{
    struct hpet_table *t = (struct hpet_table *)acpi_find("HPET");
    if (t == NULL || t->space != 0)
    {
        // shortcut: without an HPET the clock stays at tick resolution; calibrate against the PIT when a machine needs it
        kprintf("timer: no HPET, clock has 10 ms resolution\n");
        return;
    }

    volatile uint64_t *hpet = vmm_map_phys(t->address, 0x100, PTE_WRITE | PTE_PCD | PTE_PWT);
    uint64_t period_fs = hpet[HPET_CAPS / 8] >> 32;
    hpet[HPET_CONFIG / 8] |= 1;

    uint64_t wait = 20000000000000ULL / period_fs; // 20 ms in HPET ticks
    uint64_t h0 = hpet[HPET_COUNTER / 8], c0 = rdtsc();
    uint64_t h1, c1;
    // shortcut: a 32-bit HPET counter wraps after ~40 s at QEMU's 100 MHz, far longer than this loop
    do {
        h1 = hpet[HPET_COUNTER / 8];
        c1 = rdtsc();
    } while (h1 - h0 < wait);

    uint64_t elapsed_ns = (h1 - h0) * period_fs / 1000000;
    tsc_mult = (elapsed_ns << 32) / (c1 - c0);
    tsc_boot = c0; // before this, timer_ns() was 0: no tick has happened yet

    uint32_t r[4];
    cpuid(0x80000000, r);
    bool invariant = false;
    if (r[0] >= 0x80000007)
    {
        cpuid(0x80000007, r);
        invariant = r[3] & (1 << 8);
    }
    // shortcut: a TSC that is not invariant changes speed with CPU power states, and TSCs are assumed in sync across CPUs; both hold on QEMU and modern PCs
    kprintf("timer: TSC at %lu MHz (%sinvariant), calibrated against the HPET\n",
            ((c1 - c0) * 1000 / elapsed_ns), invariant ? "" : "not ");
}

void timer_init(uint32_t hz)
{
    tick_hz = hz;
    tsc_calibrate();
    irq_register(IRQ_LAPIC_TIMER, timer_irq);
    lapic_timer_start(hz);
}

void timer_init_ap(void)
{
    lapic_timer_start(tick_hz);
}

uint64_t timer_ticks(void)
{
    return ticks;
}

void timer_sleep_ms(uint64_t ms)
{
    uint64_t end = ticks + (ms * tick_hz + 999) / 1000;
    
    while (ticks < end)
        wait_for_interrupt();
}
uint64_t timer_ns(void)
{
    if (tsc_mult == 0)
        return ticks * (1000000000ULL / tick_hz);
    return ((unsigned __int128)(rdtsc() - tsc_boot) * tsc_mult) >> 32;
}
