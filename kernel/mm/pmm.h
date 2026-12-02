#pragma once
#include <stdint.h>
#include <limine.h>

#define PAGE_SIZE 4096ULL
#define ALIGN_DOWN(x, a) ((x) & ~((uint64_t)(a) - 1))
#define ALIGN_UP(x, a)   ALIGN_DOWN((x) + (a) - 1, (a))

// all physical memory is mapped at hhdm_offset (higher half direct map)
extern uint64_t hhdm_offset;
#define PHYS_TO_VIRT(phys) ((void *)((uint64_t)(phys) + hhdm_offset))

void pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm);
uint64_t pmm_alloc(void);
void pmm_free(uint64_t phys);
uint64_t pmm_free_pages(void);