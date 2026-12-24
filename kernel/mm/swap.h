#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Swap (M65): one block device that private, idle user pages are written to when memory runs low, always encrypted with a
// random key made at swapon, so its contents mean nothing after a power off. A page that is out leaves its slot's number in
// its not-present page table entry (PTE_SWAP); the next touch reads it back (uspace.c).
// "/dev/vdb3", or a file without holes; what was on it is lost. "ram": half of memory, compressed only. -EBUSY if one is
// on or it is mounted. Pages that compress to less than half stay in memory, up to a quarter of it, before the disk is used
int64_t swap_on(const char *path);
uint64_t swap_packed_pages(void); // how many pages are out but in memory, compressed,
uint64_t swap_pool_pages(void);   // and how many they take there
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
