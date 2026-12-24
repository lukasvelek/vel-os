#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <limine.h>

#define PTE_PRESENT (1ULL << 0)
#define PTE_WRITE   (1ULL << 1)
#define PTE_USER    (1ULL << 2)
#define PTE_PWT     (1ULL << 3)
#define PTE_PCD     (1ULL << 4)
#define PTE_ACCESSED (1ULL << 5) // set by the cpu on any access
#define PTE_DIRTY   (1ULL << 6)  // set by the cpu on a write through the entry
#define PTE_PAT     (1ULL << 7)
#define PTE_SWAP    (1ULL << 8)  // in a not-present entry (M65): the page is in the swap slot that the address bits number
#define PTE_COW     (1ULL << 9)  // ignored by the cpu: read-only now, copy on the first write
#define PTE_SHARED  (1ULL << 10) // ignored by the cpu: shared memory (SYS_SHM), never copy-on-write
#define PTE_DOOMED  (1ULL << 11) // in a not-present entry: unmapped, the page freed once other cpus flushed it
#define PTE_NX      (1ULL << 63)
#define PTE_ADDR    0x000FFFFFFFFFF000ULL

void vmm_init(struct limine_memmap_response *memmap, struct limine_executable_address_response * exec);

#define USER_END 0x0000800000000000ULL   // user space is everything below this

uint64_t vmm_kernel_tables(void); // page tables made for the kernel half so far (make test: they are kept)
void vmm_map(uint64_t virt, uint64_t phys, uint64_t flags);     // maps one 4 KiB page in the kernel's page tables
void vmm_map_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags);
uint64_t vmm_unmap(uint64_t virt); // kernel tables, all cpus; returns the physical page it mapped (0 if none) for the caller to free
uint64_t vmm_kernel_pml4(void);
void *vmm_map_phys(uint64_t phys, uint64_t len, uint64_t flags); // maps it at its HHDM address
uint64_t vmm_symbol_phys(const void *symbol); // where a static of the kernel is: its image is in one piece
uint64_t vmm_new_address_space(void); // empty user half, shared kernel half
void vmm_free_address_space(uint64_t pml4_phys); // frees the user half and the PML4
// Threads of one process share its address space (M26b): each holds a reference, and the last
// put frees it. vmm_new_address_space and vmm_fork_address_space return one with one reference.
void vmm_ref_address_space(uint64_t pml4_phys);
void vmm_put_address_space(uint64_t pml4_phys);
// The current address space's user half. When the process has several threads, other cpus may
// cache its entries: changes are shot down on every cpu then (M26b).
uint64_t vmm_fork_address_space(void); // copy-on-write clone; 0 if out of memory
uint64_t vmm_user_entry(uint64_t va);   // the page table entry for va, 0 if none
int vmm_user_cow(uint64_t va);          // copies the copy-on-write page at va: 1 done, 0 not one, -1 out of memory
// ptrace: the private page at va gets a copy of its own if anything else has it too, protected as before; false if it can't
bool vmm_user_unshare(uint64_t va);
bool vmm_user_map_zero(uint64_t va, uint64_t flags); // maps a new zeroed page; false if out of memory
void vmm_user_map(uint64_t va, uint64_t phys, uint64_t flags); // maps phys at va, taking a reference to it
uint64_t vmm_user_unmap(uint64_t start, uint64_t end); // unmaps and frees the pages in [start, end); -> how many were mapped
// Gives the present pages in [start, end) these of flags: PTE_WRITE, PTE_NX and PTE_USER (without
// it user code can't touch them: PROT_NONE). Writable pages stay read-only until the first write
// copies them (vmm_user_cow), since they may be shared after a fork.
void vmm_user_protect(uint64_t start, uint64_t end, uint64_t flags);

// Swap (M65), all for the current address space, with its uspace's lock held.
struct vmm_pin { uint64_t start, end; };                 // user memory a system call in progress uses
struct vmm_swapped { uint64_t va, phys, slot, entry; };  // a page taken out: where it was, itself, its slot, its old entry
// takes up to max idle private pages of [start, end) out of the page tables and gives each a slot; the caller writes them
// out and frees them. A page touched since the last call only loses its accessed bit.
uint32_t vmm_swap_take(uint64_t start, uint64_t end, const struct vmm_pin *pins, int npins, struct vmm_swapped *out, uint32_t max);
void vmm_swap_undo(const struct vmm_swapped *s); // it could not be written: back in its place
bool vmm_swap_in(uint64_t va); // reads the page at va back in; false: no memory (or the disk failed)
// the first address in [start, end) whose page is in swap, or end
uint64_t vmm_swap_find(uint64_t start, uint64_t end);
