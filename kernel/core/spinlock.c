#include "core/spinlock.h"
#include "core/kprintf.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "drivers/serial.h"

#define NO_OWNER UINT32_MAX

bool lock_checks_off;

// The lock-order checker: each cpu counts the locks it holds per level (struct cpu). Locks are
// only held with interrupts off, so a cpu's locks are exactly those of the code running on it.
// shortcut: LOCK_ANY locks taken in both orders (ABBA) aren't caught; give subsystem locks
// levels of their own when that bites.
bool lock_order_ok(const spinlock_t *lock)
{
    const uint16_t *held = this_cpu()->locks_held;
    for (uint32_t l = lock->level + 1; l < LOCK_LEVELS; l++)
        if (held[l] != 0)
            return false;
    return lock->level != LOCK_RUNQ || held[LOCK_RUNQ] == 0;
}

bool locks_held_only_runq(void)
{
    const uint16_t *held = this_cpu()->locks_held;
    for (uint32_t l = 0; l < LOCK_LEVELS; l++)
        if (held[l] != (l == LOCK_RUNQ))
            return false;
    return true;
}

static void lock_at(spinlock_t *lock, void *caller)
{
    uint32_t me = this_cpu()->id;

    if (lock->locked && lock->owner == me)
    {
        // not panic(): printing takes a lock too, maybe this one
        static const char msg[] = "\n*** DEADLOCK: cpu tried to take a spinlock it already holds ***\n";

        serial_write(msg, sizeof(msg) - 1);
        halt();
    }

    // panic() is safe here: panic turns the checks off before it prints
    uint64_t rflags;
    __asm__ volatile ("pushfq; popq %0" : "=r"(rflags));
    if ((rflags & (1 << 9)) && !lock_checks_off)
        panic("spin_lock(%p) from %p with interrupts on", lock, caller);
    if (!lock_order_ok(lock) && !lock_checks_off)
        panic("lock order: lock %p (level %u) taken from %p while holding a higher level", lock, lock->level, caller);

    while (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE))
    {
        while (lock->locked)
        {
            __builtin_ia32_pause();  // spin on a plain read, tells the cpu we're waiting
            smp_tlb_flush_pending(); // the holder may be waiting for us to flush, with our interrupts off
        }
    }

    lock->owner = me;
    this_cpu()->locks_held[lock->level]++;
}

void spin_lock(spinlock_t *lock)
{
    lock_at(lock, __builtin_return_address(0));
}

void spin_unlock(spinlock_t *lock)
{
    uint16_t *held = &this_cpu()->locks_held[lock->level];
    if ((*held == 0 || lock->owner != this_cpu()->id) && !lock_checks_off)
        panic("spin_unlock(%p) from %p: cpu %u doesn't hold it (owner %u, locked %u, held at its level %u)", lock,
              __builtin_return_address(0), this_cpu()->id, (unsigned)lock->owner, (unsigned)lock->locked, (unsigned)*held);
    if (*held != 0)
        (*held)--;
    lock->owner = NO_OWNER;
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
}

uint64_t spin_lock_irqsave(spinlock_t *lock)
{
    uint64_t flags = irq_save();
    lock_at(lock, __builtin_return_address(0));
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
    this_cpu()->locks_held[lock->level]++;
    return true;
}
