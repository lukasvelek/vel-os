#include <stdint.h>
#include <stddef.h>
#include "mm/vmm.h"
#include "mm/pmm.h"

// defined in linker.ld
extern char __text_start[], __rodata_start[], __data_start[], __kernel_end[];

static uint64_t kernel_pml4;    // physical address

// return the next-level table, creating it if needed
static uint64_t *next_table(uint64_t *table, size_t index, uint64_t flags)
{
    if (!(table[index] & PTE_PRESENT))
        table[index] = pmm_alloc() | PTE_PRESENT | PTE_WRITE;
    
    table[index] |= flags & PTE_USER;      // user pages need the user bit at every level

    return PHYS_TO_VIRT(table[index] & PTE_ADDR);
}

void vmm_map(uint64_t virt, uint64_t phys, uint64_t flags)
{
    uint64_t *pml4 = PHYS_TO_VIRT(kernel_pml4);
    uint64_t *pdpt = next_table(pml4, (virt >> 39) & 0x1FF, flags);
    uint64_t *pd   = next_table(pdpt, (virt >> 30) & 0x1FF, flags);
    uint64_t *pt   = next_table(pd,   (virt >> 21) & 0x1FF, flags);

    pt[(virt >> 12) & 0x1FF] = (phys & PTE_ADDR) | flags | PTE_PRESENT;

    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
}

static void map_range(uint64_t virt, uint64_t phys, uint64_t size, uint64_t flags)
{
    for (uint64_t off = 0; off < size; off += PAGE_SIZE)
        vmm_map(virt + off, phys + off, flags);
}

void vmm_init(struct limine_memmap_response *memmap, struct limine_executable_address_response *exec)
{
    kernel_pml4 = pmm_alloc();

    // kernel image, each part with only the permissions it needs
    uint64_t vbase = exec->virtual_base;
    uint64_t pbase = exec->physical_base;

    uint64_t text = (uint64_t)__text_start, rodata = (uint64_t)__rodata_start;
    uint64_t data = (uint64_t)__data_start, end = ALIGN_UP((uint64_t)__kernel_end, PAGE_SIZE);

    map_range(vbase,  pbase,                  text - vbase,  PTE_WRITE | PTE_NX); // limine requests
    map_range(text,   text - vbase + pbase,   rodata - text, 0);                  // code: read + execute
    map_range(rodata, rodata - vbase + pbase, data - rodata, PTE_NX);             // read only
    map_range(data,   data - vbase + pbase,   end - data,    PTE_WRITE | PTE_NX); // data + bss

    // higher half direct map: the same regions limine maps there, at the same offset
    // shortcut: 4 KiB pages only; use 2 MiB pages if boot gets slow with lots of RAM
    for (uint64_t i = 0; i < memmap->entry_count; i++)
    {
        struct limine_memmap_entry *e = memmap->entries[i];

        if (e->type == LIMINE_MEMMAP_RESERVED || e->type == LIMINE_MEMMAP_BAD_MEMORY)
            continue;

        uint64_t base = ALIGN_DOWN(e->base, PAGE_SIZE);
        uint64_t top = ALIGN_UP(e->base + e->length, PAGE_SIZE);
        uint64_t flags = PTE_WRITE | PTE_NX;

        if (e->type == LIMINE_MEMMAP_FRAMEBUFFER)
            flags |= PTE_PAT | PTE_PWT;  // PAT entry 5 = write-combining in limine's PAT layout

        map_range(base + hhdm_offset, base, top - base, flags);
    }

    __asm__ volatile ("mov %0, %%cr3" : : "r"(kernel_pml4) : "memory");
}