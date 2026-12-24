#include <stdint.h>
#include "arch/cpu.h"
#include "arch/trap.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "drivers/timer.h"

// The architecture's own timer: one counter for all cpus, and a compare register in each.

static uint64_t boot, mult, per_ns; // as the TSC's in kernel/arch/x86_64/timer.c: ns = (count - boot) * mult >> 32
static uint32_t tick_hz;

static void timer_irq(void)
{
    sched_wake_expired(timer_ns());
    schedule(); // arms the timer again
}

uint64_t timer_ns(void)
{
    isb();
    return mult == 0 ? 0 : (uint64_t)(((unsigned __int128)(read_sysreg(cntvct_el0) - boot) * mult) >> 32);
}

uint64_t timer_slice_ns(void) { return 1000000000ULL / tick_hz; }
uint64_t timer_ticks(void) { return timer_ns() / timer_slice_ns(); }

void timer_arm(uint64_t deadline)
{
    if (deadline == UINT64_MAX)
    {
        write_sysreg(cntv_ctl_el0, 0);
        return;
    }
    write_sysreg(cntv_cval_el0, boot + (uint64_t)(((unsigned __int128)deadline * per_ns) >> 32) + 1);
    write_sysreg(cntv_ctl_el0, 1);
    isb();
}

void timer_init_ap(void)
{
    timer_arm(timer_ns() + timer_slice_ns()); // until the scheduler first arms it
}

void timer_init(uint32_t hz)
{
    uint64_t freq = read_sysreg(cntfrq_el0);
    tick_hz = hz;
    boot = read_sysreg(cntvct_el0);
    per_ns = (freq << 32) / 1000000000ULL;
    mult = (1000000000ULL << 32) / freq; // 1e9 * 2^32 fits 62 bits
    irq_register(IRQ_TIMER, timer_irq);
    kprintf("timer: %lu MHz\n", freq / 1000000);
    timer_init_ap();
}
