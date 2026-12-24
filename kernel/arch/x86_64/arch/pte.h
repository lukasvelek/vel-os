#pragma once
#include <stdint.h>
#include <stdbool.h>

// Page table entries. The shared code (mm/) knows only these names; kernel/arch/aarch64/arch/pte.h has the same ones.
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
#define PTE_HUGE (1ULL << 7)  // in a PD entry: a 2 MiB page, not a table (PTE_PAT's bit in a PT entry)
#define PTE_HUGE_PAT (1ULL << 12) // a 2 MiB page's PAT bit

#define PTE_TABLE (PTE_PRESENT | PTE_WRITE) // an entry that leads to another table: the last level decides
#define KERNEL_ROOT_FIRST 256 // the kernel's first slot of the top table, which every address space shares
#define KERNEL_ROOT_SHARED 1  // ... by having them in its own top table

// an entry the shared code put together, as the cpu wants it
static inline void code_sync(uint64_t phys) { (void)phys; } // the instruction caches see writes themselves
static inline uint64_t pte_leaf(uint64_t e, bool user) { (void)user; return e; } // user: in the user half
static inline uint64_t pte_big(uint64_t phys, uint64_t flags) { return phys | flags | PTE_PRESENT | PTE_HUGE; }
static inline uint64_t pte_big_flags(uint64_t big) // for the small pages that replace it
{
    return (big & ~(PTE_ADDR | PTE_HUGE | PTE_HUGE_PAT)) | (big & PTE_HUGE_PAT ? PTE_PAT : 0);
}
static inline void pte_replace(uint64_t *pte, uint64_t va, uint64_t e) { (void)va; *pte = e; } // another page; the caller flushes
static inline void pte_sync(void) {} // after entries were filled in that no TLB can have yet
