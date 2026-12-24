#include <stdint.h>
#include <stdbool.h>
#include "core/spinlock.h"
#include "core/kprintf.h"
#include "lib/string.h"
#include "mm/pmm.h"

uint64_t hhdm_offset;

static spinlock_t pmm_lock = SPINLOCK_INIT_LEVEL(LOCK_PMM);
static uint8_t *bitmap;         // 1 bit per page, 1 = used
static uint16_t *refs;          // references to each used page (fork shares pages copy-on-write)
static uint64_t total_pages;    // pages covered by the bitmap
static uint64_t free_pages;
static uint64_t usable_pages;   // free at boot, before the bitmap took its share (/proc/meminfo)
static uint64_t next_hint;      // where the next search starts

static void set_used(uint64_t page) { bitmap[page / 8] |= (uint8_t)(1 << (page % 8)); }
static void set_free(uint64_t page) { bitmap[page / 8] &= (uint8_t)~(1 << (page % 8)); }
static bool is_used(uint64_t page) { return bitmap[page / 8] & (1 << (page % 8)); }

void pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm)
{
    hhdm_offset = hhdm;

    // the bitmap only needs to reach the end of the highest usable region
    uint64_t top = 0;
    for (uint64_t i = 0; i < memmap->entry_count; i++)
    {
        struct limine_memmap_entry *e = memmap->entries[i];

        if (e->type == LIMINE_MEMMAP_USABLE && e->base + e->length > top)
            top = e->base + e->length;
    }

    total_pages = top / PAGE_SIZE;
    uint64_t bitmap_size = ALIGN_UP((total_pages + 7) / 8, 8);
    uint64_t meta_size = bitmap_size + total_pages * sizeof(uint16_t); // bitmap, then refs

    // store both at the start of the first usable region that fits them
    for (uint64_t i = 0; i < memmap->entry_count; i++)
    {
        struct limine_memmap_entry *e = memmap->entries[i];

        if (e->type == LIMINE_MEMMAP_USABLE && e->length >= meta_size)
        {
            bitmap = PHYS_TO_VIRT(e->base);
            refs = (uint16_t *)(bitmap + bitmap_size);
            break;
        }
    }

    if(bitmap == NULL)
        panic("pmm: no usable region big enough for the bitmap and reference counts");

    // start with everything used, then free the usable regions
    // bootloader-reclaimable memory stays used until pmm_reclaim (it holds our stack and limine's responses)
    memset(bitmap, 0xFF, bitmap_size);
    memset(refs, 0, total_pages * sizeof(uint16_t));
    for (uint64_t i = 0; i < memmap->entry_count; i++)
    {
        struct limine_memmap_entry *e = memmap->entries[i];

        if (e->type != LIMINE_MEMMAP_USABLE)
            continue;
        
        for (uint64_t p = e->base; p < e->base + e->length; p += PAGE_SIZE)
        {
            set_free(p / PAGE_SIZE);
            free_pages++;
            usable_pages++;
        }
    }

    // the pages holding the bitmap and refs are in use
    uint64_t bitmap_phys = (uint64_t)bitmap - hhdm_offset;
    for (uint64_t p = bitmap_phys; p < bitmap_phys + meta_size; p += PAGE_SIZE)
    {
        set_used(p / PAGE_SIZE);
        free_pages--;
    }

    // never hand out physical page 0, so 0 can't be confused with "no page"
    if (total_pages > 0 && !is_used(0))
    {
        set_used(0);
        free_pages--;
    }
}

uint64_t pmm_alloc(void)
{
    uint64_t flags = spin_lock_irqsave(&pmm_lock);

    for (uint64_t i = 0; i < total_pages; i++)
    {
        uint64_t page = (next_hint + i) % total_pages;

        if (!is_used(page))
        {
            set_used(page);
            refs[page] = 1;
            free_pages--;
            next_hint = page + 1;

            uint64_t phys = page * PAGE_SIZE;
            spin_unlock_irqrestore(&pmm_lock, flags);
            memset(PHYS_TO_VIRT(phys), 0, PAGE_SIZE); // page is ours now, no lock needed
            
            return phys;
        }
    }

    panic("pmm: out of physical memory");
}

uint64_t pmm_alloc_run(uint64_t pages)
{
    uint64_t flags = spin_lock_irqsave(&pmm_lock), start = 0, found = 0;
    for (uint64_t page = 0; page < total_pages && found < pages; page++)
        if (is_used(page))
            found = 0;
        else if (found++ == 0)
            start = page;
    if (found == pages)
        for (uint64_t page = start; page < start + pages; page++, free_pages--)
        {
            set_used(page);
            refs[page] = 1;
        }
    spin_unlock_irqrestore(&pmm_lock, flags);
    if (found < pages)
        return 0;
    memset(PHYS_TO_VIRT(start * PAGE_SIZE), 0, pages * PAGE_SIZE);
    return start * PAGE_SIZE;
}

void pmm_free(uint64_t phys)
{
    uint64_t page = phys / PAGE_SIZE;

    kassert(phys % PAGE_SIZE == 0);
    kassert(page < total_pages);
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    kassert(is_used(page) && refs[page] > 0); // catches double frees

    if (--refs[page] > 0)
    {
        spin_unlock_irqrestore(&pmm_lock, flags);
        return;
    }

    set_free(page);
    free_pages++;
    spin_unlock_irqrestore(&pmm_lock, flags);
}

uint64_t pmm_free_pages(void)
{
    return free_pages;
}

uint64_t pmm_usable_pages(void)
{
    return usable_pages;
}
void pmm_ref(uint64_t phys)
{
    uint64_t page = phys / PAGE_SIZE;

    kassert(page < total_pages);
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    kassert(is_used(page) && refs[page] > 0 && refs[page] < UINT16_MAX);
    refs[page]++;
    spin_unlock_irqrestore(&pmm_lock, flags);
}

bool pmm_put_unless_last(uint64_t phys)
{
    uint64_t page = phys / PAGE_SIZE;

    kassert(page < total_pages);
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    kassert(is_used(page) && refs[page] > 0);
    bool dropped = refs[page] > 1;
    if (dropped)
        refs[page]--;
    spin_unlock_irqrestore(&pmm_lock, flags);
    return dropped;
}

uint32_t pmm_refcount(uint64_t phys)
{
    uint64_t page = phys / PAGE_SIZE;

    kassert(page < total_pages);
    return __atomic_load_n(&refs[page], __ATOMIC_RELAXED);
}

#define USER_RESERVE_PAGES 2048 // 8 MiB

uint64_t pmm_alloc_user(void)
{
    if (__atomic_load_n(&free_pages, __ATOMIC_RELAXED) <= USER_RESERVE_PAGES)
        return 0;
    return pmm_alloc(); // shortcut: two cpus can both pass the check; the reserve absorbs that
}

// Frees what Limine used (its page tables, responses, the EFI boot services' memory) once the
// kernel has copied what it needs (M45b). keep: addresses in memory still in use, the boot stacks:
// 64 KiB on either side of each stays, which covers a stack of Limine's size wherever it points.
// shortcut: ACPI tables that firmware put in boot services memory would be freed too (UEFI says
// they don't go there); keep the ranges uACPI maps if a machine shows otherwise
void pmm_reclaim(struct limine_memmap_response *memmap, const uint64_t *keep, uint32_t nkeep)
{
    // the map itself is in that memory: read it all before freeing any of it
    struct { uint64_t base, top; } ranges[128];
    uint32_t n = 0;
    for (uint64_t i = 0; i < memmap->entry_count && n < 128; i++)
        if (memmap->entries[i]->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE)
        {
            ranges[n].base = ALIGN_UP(memmap->entries[i]->base, PAGE_SIZE);
            ranges[n].top = ALIGN_DOWN(memmap->entries[i]->base + memmap->entries[i]->length, PAGE_SIZE);
            n++;
        }

    uint64_t freed = 0;
    uint64_t flags = spin_lock_irqsave(&pmm_lock);
    for (uint32_t r = 0; r < n; r++)
        for (uint64_t p = ranges[r].base; p < ranges[r].top; p += PAGE_SIZE)
        {
            bool kept = p / PAGE_SIZE >= total_pages || !is_used(p / PAGE_SIZE) || p == 0;
            for (uint32_t k = 0; k < nkeep && !kept; k++)
                kept = p + PAGE_SIZE + 0x10000 > keep[k] && p < keep[k] + 0x10000;
            if (kept)
                continue;
            set_free(p / PAGE_SIZE);
            refs[p / PAGE_SIZE] = 0;
            free_pages++;
            usable_pages++;
            freed++;
        }
    spin_unlock_irqrestore(&pmm_lock, flags);
    kprintf("pmm: reclaimed %lu KiB from the bootloader\n", freed * (PAGE_SIZE / 1024));
}
