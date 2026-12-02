#pragma once
#include <stdint.h>
#include <limine.h>

#define PTE_PRESENT (1ULL << 0)
#define PTE_WRITE   (1ULL << 1)
#define PTE_USER    (1ULL << 2)
#define PTE_PWT     (1ULL << 3)
#define PTE_PAT     (1ULL << 7)
#define PTE_NX      (1ULL << 63)
#define PTE_ADDR    0x000FFFFFFFFFF000ULL

void vmm_init(struct limine_memmap_response *memmap, struct limine_executable_address_response * exec);
void vmm_map(uint64_t virt, uint64_t phys, uint64_t flags);     // maps one 4 KiB page in the kernel's page tables