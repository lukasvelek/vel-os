#include "core/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "drivers/serial.h"

#define NO_OWNER UINT32_MAX

void spin_lock(spinlock_t *lock)
{
    uint32_t me = this_cpu()->id;

    if (lock->locked && lock->owner == me)
    {
        // not panic(): printing takes a lock too, maybe this one
        static const char msg[] = "\n*** DEADLOCK: cpu tried to take a spinlock it already holds ***\n";
        
        serial_write(msg, sizeof(msg) - 1);
        halt();
    }

    while (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE))
    {
        while (lock->locked)
        {
            __builtin_ia32_pause();  // spin on a plain read, tells the cpu we're waiting
            smp_tlb_flush_pending(); // the holder may be waiting for us to flush, with our interrupts off
        }
    }

    lock->owner = me;
}

void spin_unlock(spinlock_t *lock)
{
    lock->owner = NO_OWNER;
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
}

uint64_t spin_lock_irqsave(spinlock_t *lock)
{
    uint64_t flags = irq_save();
    spin_lock(lock);
    return flags;
}

void spin_unlock_irqrestore(spinlock_t *lock, uint64_t flags)
{
    spin_unlock(lock);
    irq_restore(flags);
}

bool spin_trylock(spinlock_t *lock)
{
    if (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE))
        return false;
    lock->owner = this_cpu()->id;
    return true;
}
