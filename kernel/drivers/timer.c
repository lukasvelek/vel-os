#include <stdint.h>
#include "arch/x86_64/apic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "core/sched.h"
#include "drivers/timer.h"

static volatile uint64_t ticks;
static uint32_t tick_hz;

static void timer_irq(void)
{
    ticks++;
    schedule(); // every tick (10 ms at 100 hz) the next thread gets the cpu
}

void timer_init(uint32_t hz)
{
    tick_hz = hz;
    irq_register(IRQ_LAPIC_TIMER, timer_irq);
    lapic_timer_start(hz);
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