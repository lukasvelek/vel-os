#include <stdint.h>
#include "core/sched.h"
#include "core/spinlock.h"
#include "drivers/timer.h"

// The clock and the timer interrupt themselves are in kernel/arch/*/timer.c.

// Sleeps in a wait queue nobody wakes but the timer (and signals, which only end one round early).
// It used to wait with hlt, so the cpu never looked idle: new threads went elsewhere, and a thread
// that slept forever (virtio-gpu's) kept a cpu to itself, which hung the smp stress test.
static spinlock_t sleep_lock = SPINLOCK_INIT;
static struct waitq sleepers = WAITQ_INIT;

void timer_sleep_ms(uint64_t ms)
{
    uint64_t deadline = timer_ns() + ms * 1000000;
    uint64_t flags = spin_lock_irqsave(&sleep_lock);
    while (timer_ns() < deadline)
        wait_on_until(&sleepers, &sleep_lock, deadline);
    spin_unlock_irqrestore(&sleep_lock, flags);
}
