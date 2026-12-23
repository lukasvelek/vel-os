#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Swap (M65): one block device that private, idle user pages are written to when memory runs low, always encrypted with a
// random key made at swapon, so its contents mean nothing after a power off. A page that is out leaves its slot's number in
// its not-present page table entry (PTE_SWAP); the next touch reads it back (uspace.c).
int64_t swap_on(const char *path);  // "/dev/vdb3"; what was on it is lost. -EBUSY if one is on or it is mounted
int64_t swap_off(void);             // reads everything back first; -ENOMEM if it doesn't fit
bool swap_active(void);
uint64_t swap_total_pages(void);
uint64_t swap_free_pages(void);
// for a page fault that found no memory: waits until pages were written out; false if swap can't help (then the OOM killer)
bool swap_wait(void);

// for the page tables (vmm.c), under any spinlock below LOCK_PMM
uint64_t swap_slot_new(void);       // a free slot with one reference; 0: none
void swap_slot_ref(uint64_t slot);  // fork shares it
void swap_slot_put(uint64_t slot);
bool swap_read(uint64_t slot, uint64_t phys); // sleeps
