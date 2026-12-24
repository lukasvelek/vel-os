#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <limine.h>

#define PAGE_SIZE 4096ULL
#define ALIGN_DOWN(x, a) ((x) & ~((uint64_t)(a) - 1))
#define ALIGN_UP(x, a)   ALIGN_DOWN((x) + (a) - 1, (a))

// all physical memory is mapped at hhdm_offset (higher half direct map)
extern uint64_t hhdm_offset;
#define PHYS_TO_VIRT(phys) ((void *)((uint64_t)(phys) + hhdm_offset))
#define DIRECT_TO_PHYS(virt) ((uint64_t)(virt) - hhdm_offset) // of an address PHYS_TO_VIRT gave

void pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm);
uint64_t pmm_alloc(void); // zeroed, with a reference count of 1
uint64_t pmm_alloc_run(uint64_t pages); // the same for pages next to each other; 0 if there are none. Early at boot: later memory is in pieces
// For memory user programs ask for: 0 once free memory is down to a reserve kept for the
// kernel (page tables, heap), so a greedy program fails instead of panicking the kernel.
uint64_t pmm_alloc_user(void);
void pmm_free(uint64_t phys); // drops one reference; the page is freed when none are left
void pmm_ref(uint64_t phys);  // one more reference (a page shared by several address spaces)
bool pmm_put_unless_last(uint64_t phys); // drops a reference unless it is the last (then false: the caller frees)
uint32_t pmm_refcount(uint64_t phys);
uint64_t pmm_free_pages(void);
uint64_t pmm_usable_pages(void); // the RAM the kernel manages, in pages
void pmm_reclaim(struct limine_memmap_response *memmap, const uint64_t *keep, uint32_t nkeep); // once, before init