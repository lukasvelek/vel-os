#include <stdint.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "drivers/pit.h"

#define PIT_BASE_HZ 1193182

static volatile uint64_t ticks;
static uint32_t tick_hz;

static void pit_irq(void)
{
    ticks++;
    schedule(); // every tick (10 ms at 100 hz) the next thread gets the cpu
}

void pit_init(uint32_t hz)
{
    kassert(hz >= 19 && hz <= PIT_BASE_HZ); // divisor must fit in 16 bits
    tick_hz = hz;
    uint16_t divisor = (uint16_t)(PIT_BASE_HZ / hz);

    outb(0x43, 0x36); // channel 0, low byte then high byte, mode 3 (square wave)
    outb(0x40, divisor & 0xFF);
    outb(0x40, divisor >> 8);
    irq_register(0, pit_irq);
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