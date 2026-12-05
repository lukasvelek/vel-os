#pragma once
#include <stdint.h>
#include <stdbool.h>

typedef struct {
    volatile uint32_t locked;
    uint32_t owner; // id of the cpu holding it, to catch a cpu locking it twice
} spinlock_t;

#define SPINLOCK_INIT { 0, UINT32_MAX }

// plain versions: for code that already runs with interrupts disabled
void spin_lock(spinlock_t *lock);
void spin_unlock(spinlock_t *lock);
bool spin_trylock(spinlock_t *lock); // takes it if free; false if held (by anyone, this cpu too)

// everywhere else. Interrupts must stay off while holding a lock, or an interrupt
// handler on the same CPU could try to take it and spin forever.
uint64_t spin_lock_irqsave(spinlock_t *lock);
void spin_unlock_irqrestore(spinlock_t *lock, uint64_t flags);
