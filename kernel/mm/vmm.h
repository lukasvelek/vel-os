#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <limine.h>

#define PTE_PRESENT (1ULL << 0)
#define PTE_WRITE   (1ULL << 1)
#define PTE_USER    (1ULL << 2)
#define PTE_PWT     (1ULL << 3)
#define PTE_PCD     (1ULL << 4)
#define PTE_PAT     (1ULL << 7)
#define PTE_COW     (1ULL << 9)  // ignored by the cpu: read-only now, copy on the first write
#define PTE_NX      (1ULL << 63)
#define PTE_ADDR    0x000FFFFFFFFFF000ULL

void vmm_init(struct limine_memmap_response *memmap, struct limine_executable_address_response * exec);

#define USER_END 0x0000800000000000ULL   // user space is everything below this

void vmm_map(uint64_t virt, uint64_t phys, uint64_t flags);     // maps one 4 KiB page in the kernel's page tables
void vmm_map_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags);
uint64_t vmm_unmap(uint64_t virt); // kernel tables, all cpus; returns the physical page it mapped (0 if none) for the caller to free
uint64_t vmm_kernel_pml4(void);
void *vmm_map_phys(uint64_t phys, uint64_t len, uint64_t flags); // maps it at its HHDM address
uint64_t vmm_new_address_space(void); // empty user half, shared kernel half
void vmm_free_address_space(uint64_t pml4_phys); // frees the user half and the PML4
bool vmm_user_readable(uint64_t addr, uint64_t len); // checks the current address space
bool vmm_user_writable(uint64_t addr, uint64_t len); // same, and writable; copies copy-on-write pages first
uint64_t vmm_fork_address_space(void); // copy-on-write clone of the current user half
bool vmm_handle_cow_fault(uint64_t addr); // write fault at addr: true if it was a copy-on-write page, now copied
