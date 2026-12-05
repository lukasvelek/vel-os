#pragma once
#include <stdint.h>
#include <stdbool.h>

// Lock levels, the lock order of DEVELOPMENT.md §5: while holding a lock, only a lock of a higher
// level may be spun on (spin_trylock may take any). LOCK_ANY (subsystem locks, the default) nest
// among themselves; a second LOCK_RUNQ only with spin_trylock. spin_lock panics on a violation.
enum {
    LOCK_ANY,   // process, pipe, tty, drivers, ...
    LOCK_WAITQ, // the scheduler's waitq_lock
    LOCK_RUNQ,  // a cpu's run queue
    LOCK_HEAP,  // heap_lock, the free kernel stacks
    LOCK_VMM,   // vmm_lock: page tables
    LOCK_TLB,   // one TLB shootdown at a time (vmm_lock held)
    LOCK_PMM,   // physical pages
    LOCK_LEAF,  // kprintf's lock and the console's: taken anywhere, take no other lock
    LOCK_LEVELS
};

typedef struct {
    volatile uint32_t locked;
    uint32_t owner; // id of the cpu holding it, to catch a cpu locking it twice
    uint32_t level; // LOCK_*
} spinlock_t;

#define SPINLOCK_INIT { 0, UINT32_MAX, LOCK_ANY }
#define SPINLOCK_INIT_LEVEL(level) { 0, UINT32_MAX, level }

// plain versions: for code that already runs with interrupts disabled (checked)
void spin_lock(spinlock_t *lock);
void spin_unlock(spinlock_t *lock);
bool spin_trylock(spinlock_t *lock); // takes it if free; false if held (by anyone, this cpu too)

// everywhere else. Interrupts must stay off while holding a lock, or an interrupt
// handler on the same CPU could try to take it and spin forever.
uint64_t spin_lock_irqsave(spinlock_t *lock);
void spin_unlock_irqrestore(spinlock_t *lock, uint64_t flags);

bool lock_order_ok(const spinlock_t *lock); // false if spinning on lock now breaks the lock order
bool locks_held_only_runq(void);            // this cpu holds one run queue lock and nothing else
extern bool lock_checks_off;                // set by panic: its message must print, whatever is held
