#pragma once
#include <stdint.h>
#include <stdbool.h>

// Page table entries: kernel/arch/x86_64/arch/pte.h's names on aarch64's bits (4 KiB pages, 48-bit addresses). The shared
// code combines them as if they were x86's; pte_leaf then adds what this cpu wants besides.
#define PTE_PRESENT  3ULL            // a page or a table
#define PTE_PCD      (1ULL << 2)     // these three number the memory type: MAIR_VALUE has x86's meanings in that order
#define PTE_PWT      (1ULL << 3)
#define PTE_PAT      (1ULL << 4)
#define PTE_USER     (1ULL << 6)
#define PTE_ACCESSED (1ULL << 10)    // clear: the next access faults, and vmm_user_touched sets it
#define PTE_WRITE    (1ULL << 51)    // ignored by the cpu, which has the opposite: PTE_READONLY
#define PTE_DIRTY    PTE_WRITE       // shortcut: a writable page counts as written, so msync writes more than it must
#define PTE_NX       (1ULL << 54)    // for user mode; the kernel's own bit is PTE_KERNEL_NX
#define PTE_COW      (1ULL << 55)    // 55-58: free for us
#define PTE_SHARED   (1ULL << 56)
#define PTE_HUGE     (1ULL << 57)
#define PTE_SWAP     (1ULL << 59)    // only in entries that are not present
#define PTE_DOOMED   (1ULL << 60)
#define PTE_ADDR     0x0000FFFFFFFFF000ULL

#define PTE_READONLY  (1ULL << 7)
#define PTE_INNER     (3ULL << 8)    // shared by all cpus
#define PTE_NOTGLOBAL (1ULL << 11)   // dropped from the TLB when the address space changes
#define PTE_KERNEL_NX (1ULL << 53)

// by PAT, PWT, PCD: normal; device (PCD, PWT or both); normal uncached, which combines writes (with PAT); device
#define MAIR_VALUE 0x04444444040404FFULL

#define PTE_TABLE PTE_PRESENT
#define KERNEL_ROOT_FIRST 0  // the kernel has the whole top table of its half ...
#define KERNEL_ROOT_SHARED 0 // ... and address spaces hold nothing of it

void code_sync(uint64_t phys); // percpu.c: what was written to the page can be run

static inline uint64_t pte_leaf(uint64_t e, bool user) // user: in the user half
{
    e = (e & ~(PTE_READONLY | PTE_NOTGLOBAL | PTE_KERNEL_NX)) | PTE_INNER | PTE_ACCESSED;
    if (!(e & PTE_WRITE))
        e |= PTE_READONLY;
    if (user)
        e |= PTE_NOTGLOBAL;
    if (!(e & PTE_NX))
        code_sync(e & PTE_ADDR);
    if (e & (PTE_USER | PTE_NX))
        e |= PTE_KERNEL_NX;
    return e & PTE_USER ? e : e | PTE_NX; // the kernel's code (and the firmware's, in efi.c's address space) is no program's
}
static inline uint64_t pte_big(uint64_t phys, uint64_t flags)
{
    return (pte_leaf(phys | flags | PTE_PRESENT, false) & ~2ULL) | PTE_HUGE; // a block: bit 1 clear
}
static inline uint64_t pte_big_flags(uint64_t big) { return (big & ~(PTE_ADDR | PTE_HUGE)) | PTE_PRESENT; }

static inline void pte_sync(void) { __asm__ volatile("dsb ishst; isb" : : : "memory"); }

// another page where one was: the old entry must be gone everywhere before the new one is there
static inline void pte_replace(uint64_t *pte, uint64_t va, uint64_t e)
{
    *(volatile uint64_t *)pte = 0;
    __asm__ volatile("dsb ishst; tlbi vaae1is, %0; dsb ish" : : "r"((va >> 12) & 0xFFFFFFFFFFFULL) : "memory");
    *(volatile uint64_t *)pte = e;
    pte_sync();
}
