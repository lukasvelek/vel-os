#include <stdint.h>
#include <stddef.h>
#include "mm/vmm.h"
#include "mm/swap.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include "arch/cpu.h"
#include "arch/smp.h"
#include "core/spinlock.h"
#include "core/kprintf.h"
#include "core/process.h"

// defined in linker.ld
extern char __text_start[], __rodata_start[], __data_start[], __kernel_end[];

static uint64_t kernel_pml4;    // physical address

// Guards all page tables (the kernel half is shared by every address space).
static spinlock_t vmm_lock = SPINLOCK_INIT_LEVEL(LOCK_VMM);

static uint64_t tables_made;    // by next_table, under vmm_lock
static uint64_t kernel_tables;  // those of the kernel half, which are never freed

// return the next-level table, creating it if needed; a 2 MiB page there (the direct map) becomes
// a table of 512 small pages with the same mapping, so part of it can be mapped differently
static uint64_t *next_table(uint64_t *table, size_t index, uint64_t flags)
{
    if (!(table[index] & PTE_PRESENT))
    {
        table[index] = pmm_alloc() | PTE_TABLE;
        tables_made++;
    }
    else if (table[index] & PTE_HUGE)
    {
        uint64_t big = table[index], small = pmm_alloc();
        tables_made++;
        uint64_t *t = PHYS_TO_VIRT(small);
        uint64_t keep = pte_big_flags(big);
        for (int i = 0; i < 512; i++)
            t[i] = pte_leaf(((big & PTE_ADDR & ~0x1FFFFFULL) + (uint64_t)i * PAGE_SIZE) | keep, false);
        table[index] = small | PTE_TABLE; // the same pages: no TLB flush needed
    }
    
    table[index] |= flags & PTE_USER;      // user pages need the user bit at every level

    return PHYS_TO_VIRT(table[index] & PTE_ADDR);
}

uint64_t vmm_kernel_tables(void)
{
    return __atomic_load_n(&kernel_tables, __ATOMIC_RELAXED);
}

void vmm_map(uint64_t virt, uint64_t phys, uint64_t flags)
{
    vmm_map_in(kernel_pml4, virt, phys, flags);
}

void vmm_map_in(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags)
{
    // W^X in the kernel half: no kernel page is both writable and executable
    kassert(virt < USER_END || !(flags & PTE_WRITE) || (flags & PTE_NX));
    uint64_t irq = spin_lock_irqsave(&vmm_lock);

    uint64_t *pml4 = PHYS_TO_VIRT(pml4_phys), made = tables_made;
    uint64_t *pdpt = next_table(pml4, (virt >> 39) & 0x1FF, flags);
    uint64_t *pd   = next_table(pdpt, (virt >> 30) & 0x1FF, flags);
    uint64_t *pt   = next_table(pd,   (virt >> 21) & 0x1FF, flags);
    if (virt >= USER_END)
        kernel_tables += tables_made - made;

    uint64_t *pte = &pt[(virt >> 12) & 0x1FF];
    uint64_t old = *pte;
    *pte = pte_leaf((phys & PTE_ADDR) | flags | PTE_PRESENT, virt < USER_END);

    if ((old & PTE_PRESENT) && old != *pte)
        smp_tlb_shootdown(virt);   // a remap: other cpus may still use the old entry
    else
        invlpg(virt);

    spin_unlock_irqrestore(&vmm_lock, irq);
}

uint64_t vmm_unmap(uint64_t virt)
{
    uint64_t irq = spin_lock_irqsave(&vmm_lock);
    uint64_t *table = PHYS_TO_VIRT(kernel_pml4);
    uint64_t phys = 0;

    for (int shift = 39; ; shift -= 9)
    {
        uint64_t *entry = &table[(virt >> shift) & 0x1FF];

        if (!(*entry & PTE_PRESENT))
            break;

        if (shift == 12 || (*entry & PTE_HUGE)) // a 2 MiB page: only the direct map has them, never unmapped here
        {
            kassert(shift == 12);
            phys = *entry & PTE_ADDR;
            *entry = 0;
            smp_tlb_shootdown(virt);
            break;
        }

        table = PHYS_TO_VIRT(*entry & PTE_ADDR);
    }

    spin_unlock_irqrestore(&vmm_lock, irq);
    return phys;
}

static void map_range(uint64_t virt, uint64_t phys, uint64_t size, uint64_t flags)
{
    for (uint64_t off = 0; off < size; off += PAGE_SIZE)
        vmm_map(virt + off, phys + off, flags);
}

// the direct map at boot: 2 MiB pages where a region allows, small ones at its ends (M45b)
static void map_range_big(uint64_t virt, uint64_t phys, uint64_t size, uint64_t flags)
{
    const uint64_t big = 0x200000;
    uint64_t off = 0;
    for (; off < size && (virt + off) % big != 0; off += PAGE_SIZE)
        vmm_map(virt + off, phys + off, flags);
    for (; size - off >= big && (phys + off) % big == 0; off += big)
    {
        uint64_t *pml4 = PHYS_TO_VIRT(kernel_pml4);
        uint64_t *pdpt = next_table(pml4, ((virt + off) >> 39) & 0x1FF, flags);
        uint64_t *pd = next_table(pdpt, ((virt + off) >> 30) & 0x1FF, flags);
        kassert(!(pd[((virt + off) >> 21) & 0x1FF] & PTE_PRESENT)); // regions don't overlap
        pd[((virt + off) >> 21) & 0x1FF] = pte_big(phys + off, flags);
    }
    map_range(virt + off, phys + off, size - off, flags);
}

static uint64_t image_offset;

uint64_t vmm_symbol_phys(const void *symbol)
{
    return (uint64_t)symbol + image_offset;
}

void vmm_init(struct limine_memmap_response *memmap, struct limine_executable_address_response *exec)
{
    kernel_pml4 = pmm_alloc();

    // kernel image, each part with only the permissions it needs
    uint64_t vbase = exec->virtual_base;
    uint64_t pbase = exec->physical_base;
    image_offset = pbase - vbase;

    uint64_t text = (uint64_t)__text_start, rodata = (uint64_t)__rodata_start;
    uint64_t data = (uint64_t)__data_start, end = ALIGN_UP((uint64_t)__kernel_end, PAGE_SIZE);

    map_range(vbase,  pbase,                  text - vbase,  PTE_WRITE | PTE_NX); // limine requests
    map_range(text,   text - vbase + pbase,   rodata - text, 0);                  // code: read + execute
    map_range(rodata, rodata - vbase + pbase, data - rodata, PTE_NX);             // read only
    map_range(data,   data - vbase + pbase,   end - data,    PTE_WRITE | PTE_NX); // data + bss

    // higher half direct map: the same regions limine maps there, at the same offset
    // (the framebuffer in small pages: its write-combining PAT bit sits elsewhere in a 2 MiB entry)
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

        if (e->type == LIMINE_MEMMAP_FRAMEBUFFER)
            map_range(base + hhdm_offset, base, top - base, flags);
        else
            map_range_big(base + hhdm_offset, base, top - base, flags);
    }

    // Give every kernel-half PML4 slot a table now. Address spaces copy these slots,
    // so kernel mappings added later (e.g. heap growth) show up in all of them.
    uint64_t *pml4 = PHYS_TO_VIRT(kernel_pml4);
    for (int i = KERNEL_ROOT_FIRST; i < 512; i++)
        if (!(pml4[i] & PTE_PRESENT))
            pml4[i] = pmm_alloc() | PTE_TABLE;

    page_table_load_kernel(kernel_pml4);
}

// for physical memory the hhdm skipped (mmio, firmware tables); never executable
void *vmm_map_phys(uint64_t phys, uint64_t len, uint64_t flags)
{
    uint64_t base = ALIGN_DOWN(phys, PAGE_SIZE);
    
    map_range(base + hhdm_offset, base, ALIGN_UP(phys + len, PAGE_SIZE) - base, flags | PTE_NX);

    return PHYS_TO_VIRT(phys);
}

uint64_t vmm_kernel_pml4(void)
{
    return kernel_pml4;
}

uint64_t vmm_new_address_space(void)
{
    uint64_t pml4_phys = pmm_alloc();
    uint64_t *pml4 = PHYS_TO_VIRT(pml4_phys);
    uint64_t *kernel = PHYS_TO_VIRT(kernel_pml4);

    for (int i = KERNEL_ROOT_FIRST; KERNEL_ROOT_SHARED && i < 512; i++)
        pml4[i] = kernel[i];

    return pml4_phys;
}

// level 2 = PDPT, 1 = PD, 0 = PT. Drops this address space's reference to each mapped page:
// pages shared with another process (after fork) stay until the last one lets go.
static void free_table(uint64_t table_phys, int level)
{
    uint64_t *table = PHYS_TO_VIRT(table_phys);

    for (int i = 0; i < 512; i++)
    {
        if (!(table[i] & PTE_PRESENT))
        {
            if (level == 0 && (table[i] & PTE_SWAP))
                swap_slot_put((table[i] & PTE_ADDR) >> 12);
            continue;
        }

        if (level > 0)
            free_table(table[i] & PTE_ADDR, level - 1);
        else
            pmm_free(table[i] & PTE_ADDR);
    }

    pmm_free(table_phys);
}

void vmm_free_address_space(uint64_t pml4_phys)
{
    uint64_t *pml4 = PHYS_TO_VIRT(pml4_phys);

    for (int i = 0; i < 256; i++) // user half only; the kernel half is shared
        if (pml4[i] & PTE_PRESENT)
            free_table(pml4[i] & PTE_ADDR, 2);

    pmm_free(pml4_phys);
}

void vmm_ref_address_space(uint64_t pml4_phys)
{
    pmm_ref(pml4_phys);
}

void vmm_put_address_space(uint64_t pml4_phys)
{
    // the PML4's page reference count counts the threads using it
    if (!pmm_put_unless_last(pml4_phys))
        vmm_free_address_space(pml4_phys);
}

static uint64_t current_pml4(void)
{
    return page_table_current() & PTE_ADDR;
}

// true if another thread of the current process may run on another cpu, with this address
// space's entries in its TLB
static bool shared_address_space(void)
{
    struct process *p = thread_current_process();
    // in another process's address space (process_visit), whose threads run elsewhere
    return p != NULL && (__atomic_load_n(&p->nthreads, __ATOMIC_RELAXED) > 1 || p->pml4 != current_pml4());
}

// Copies one level of user page tables. Leaf pages are shared, not copied: writable ones
// become read-only + PTE_COW in both address spaces, and the first write copies them.
// Returns 0 when out of memory (what it built so far is freed again).
static uint64_t fork_table(uint64_t *src, int level)
{
    uint64_t dst_phys = pmm_alloc_user();
    if (dst_phys == 0)
        return 0;
    uint64_t *dst = PHYS_TO_VIRT(dst_phys);

    for (int i = 0; i < 512; i++)
    {
        uint64_t e = src[i];

        if (!(e & PTE_PRESENT) && !(level == 0 && (e & PTE_SWAP)))
            continue;

        if (level > 0)
        {
            uint64_t child = fork_table(PHYS_TO_VIRT(e & PTE_ADDR), level - 1);
            if (child == 0)
            {
                free_table(dst_phys, level);
                return 0;
            }
            dst[i] = child | (e & ~PTE_ADDR);
            continue;
        }

        if ((e & PTE_WRITE) && !(e & PTE_SHARED))
            e = e & PTE_PRESENT ? pte_leaf((e & ~PTE_WRITE) | PTE_COW, true) : (e & ~PTE_WRITE) | PTE_COW;
        src[i] = e;
        dst[i] = e;
        if (e & PTE_PRESENT)
            pmm_ref(e & PTE_ADDR);
        else
            swap_slot_ref((e & PTE_ADDR) >> 12);
    }

    return dst_phys;
}

uint64_t vmm_fork_address_space(void)
{
    uint64_t cr3 = current_pml4();
    uint64_t irq = spin_lock_irqsave(&vmm_lock);
    uint64_t *src = PHYS_TO_VIRT(cr3);
    uint64_t child = vmm_new_address_space();
    uint64_t *dst = PHYS_TO_VIRT(child);

    for (int i = 0; i < 256 && child != 0; i++)
    {
        if (!(src[i] & PTE_PRESENT))
            continue;
        uint64_t table = fork_table(PHYS_TO_VIRT(src[i] & PTE_ADDR), 2);
        if (table == 0)
        {
            spin_unlock_irqrestore(&vmm_lock, irq);
            vmm_free_address_space(child);
            irq = spin_lock_irqsave(&vmm_lock);
            child = 0;
            break;
        }
        dst[i] = table | (src[i] & ~PTE_ADDR);
    }

    // Our own pages just lost their write bit: flush them here, and on every cpu if another
    // thread of ours may run there (other cpus flushed them when they switched cr3 away from us)
    if (shared_address_space())
        smp_tlb_shootdown(SMP_TLB_ALL);
    else
        page_table_load(cr3);

    spin_unlock_irqrestore(&vmm_lock, irq);
    return child;
}

// the leaf entry for va in the current address space, if every level above is present and user
static uint64_t *user_leaf(uint64_t va)
{
    uint64_t *table = PHYS_TO_VIRT(current_pml4());

    for (int shift = 39; shift > 12; shift -= 9)
    {
        uint64_t entry = table[(va >> shift) & 0x1FF];

        if ((entry & (PTE_PRESENT | PTE_USER)) != (PTE_PRESENT | PTE_USER))
            return NULL;

        table = PHYS_TO_VIRT(entry & PTE_ADDR);
    }

    return &table[(va >> 12) & 0x1FF];
}

uint64_t vmm_user_entry(uint64_t va)
{
    if (va >= USER_END)
        return 0;
    uint64_t irq = spin_lock_irqsave(&vmm_lock);
    uint64_t *pte = user_leaf(va);
    uint64_t e = pte != NULL ? *pte : 0;
    spin_unlock_irqrestore(&vmm_lock, irq);
    return e;
}

bool vmm_user_touched(uint64_t va)
{
    uint64_t irq = spin_lock_irqsave(&vmm_lock);
    uint64_t *pte = va < USER_END ? user_leaf(va) : NULL;
    bool ok = pte != NULL && (*pte & PTE_PRESENT) && !(*pte & PTE_ACCESSED);
    if (ok)
    {
        *pte |= PTE_ACCESSED;
        pte_sync();
    }
    spin_unlock_irqrestore(&vmm_lock, irq);
    return ok;
}

int vmm_user_cow(uint64_t va)
{
    int result = 0;
    va = ALIGN_DOWN(va, PAGE_SIZE);
    uint64_t irq = spin_lock_irqsave(&vmm_lock);

    uint64_t *pte = va < USER_END ? user_leaf(va) : NULL;
    if (pte != NULL && (*pte & PTE_PRESENT) && (*pte & PTE_COW))
    {
        uint64_t old = *pte & PTE_ADDR;
        uint64_t flags = (*pte & ~PTE_ADDR & ~PTE_COW) | PTE_WRITE;
        result = 1;

        if (pmm_refcount(old) == 1)
        {
            *pte = pte_leaf(old | flags, true); // everyone else already copied it: the page is ours
        }
        else
        {
            uint64_t copy = pmm_alloc_user();
            if (copy == 0)
            {
                result = -1;
            }
            else
            {
                memcpy(PHYS_TO_VIRT(copy), PHYS_TO_VIRT(old), PAGE_SIZE);
                pte_replace(pte, va, pte_leaf(copy | flags, true));
                pmm_free(old);
            }
        }
        if (shared_address_space())
            smp_tlb_shootdown(va);
        else
            invlpg(va);
    }

    spin_unlock_irqrestore(&vmm_lock, irq);
    return result;
}

bool vmm_user_unshare(uint64_t va)
{
    uint64_t copy = pmm_alloc_user();
    if (copy == 0)
        return false;
    va = ALIGN_DOWN(va, PAGE_SIZE);
    uint64_t irq = spin_lock_irqsave(&vmm_lock);
    uint64_t *pte = va < USER_END ? user_leaf(va) : NULL;
    bool ok = pte != NULL && (*pte & PTE_PRESENT) && !(*pte & PTE_SHARED), used = false;
    if (ok && pmm_refcount(*pte & PTE_ADDR) != 1)
    {
        uint64_t old = *pte & PTE_ADDR;
        memcpy(PHYS_TO_VIRT(copy), PHYS_TO_VIRT(old), PAGE_SIZE);
        pte_replace(pte, va, copy | (*pte & ~PTE_ADDR)); // as protected as before
        smp_tlb_shootdown(SMP_TLB_ALL); // threads of the process may run on other cpus
        pmm_free(old);
        used = true;
    }
    spin_unlock_irqrestore(&vmm_lock, irq);
    if (!used)
        pmm_free(copy);
    return ok;
}

bool vmm_user_map_zero(uint64_t va, uint64_t flags)
{
    uint64_t page = pmm_alloc_user();
    if (page == 0)
        return false;
    vmm_map_in(current_pml4(), ALIGN_DOWN(va, PAGE_SIZE), page, flags | PTE_USER);
    return true;
}

void vmm_user_map(uint64_t va, uint64_t phys, uint64_t flags)
{
    pmm_ref(phys);
    vmm_map_in(current_pml4(), ALIGN_DOWN(va, PAGE_SIZE), phys, flags | PTE_USER);
}

// calls leaf(pte, va, arg) for each present leaf entry in [start, end) under table (level 3 =
// PML4), skipping empty tables
static void walk_level(uint64_t *table, int level, uint64_t base, uint64_t start, uint64_t end,
                       void (*leaf)(uint64_t *, uint64_t, uint64_t), uint64_t arg, uint64_t want)
{
    uint64_t span = 1ULL << (12 + 9 * level);

    for (int i = 0; i < 512; i++)
    {
        uint64_t lo = base + i * span, hi = lo + span;
        if (hi <= start || lo >= end || !(table[i] & (level > 0 ? PTE_PRESENT : want)))
            continue;

        if (level > 0)
            walk_level(PHYS_TO_VIRT(table[i] & PTE_ADDR), level - 1, lo, start, end, leaf, arg, want);
        else
            leaf(&table[i], lo, arg);
    }
}

// calls leaf for each leaf entry with a bit of want in [start, end) of the current address space's
// user half. Holding vmm_lock.
static void walk_user_locked(uint64_t start, uint64_t end, void (*leaf)(uint64_t *, uint64_t, uint64_t),
                             uint64_t arg, uint64_t want)
{
    if (end > USER_END)
        end = USER_END;
    uint64_t *pml4 = PHYS_TO_VIRT(current_pml4());
    for (int i = 0; i < 256; i++) // shortcut: emptied page tables stay until the process exits
    {
        uint64_t lo = (uint64_t)i << 39, hi = lo + (1ULL << 39);
        if (hi > start && lo < end && (pml4[i] & PTE_PRESENT))
            walk_level(PHYS_TO_VIRT(pml4[i] & PTE_ADDR), 2, lo, start, end, leaf, arg, want);
    }
}

static uint64_t unmapped; // pages unmap_leaf took away in this vmm_user_unmap (vmm_lock held)

static void unmap_leaf(uint64_t *pte, uint64_t va, uint64_t shared)
{
    unmapped++;
    if (!(*pte & PTE_PRESENT)) { // in swap
        swap_slot_put((*pte & PTE_ADDR) >> 12);
        *pte = 0;
        return;
    }
    invlpg(va);
    if (shared) { // another cpu may still use the page: freed after the shootdown
        *pte = (*pte & ~PTE_PRESENT) | PTE_DOOMED;
        return;
    }
    pmm_free(*pte & PTE_ADDR);
    *pte = 0;
}

static void free_doomed_leaf(uint64_t *pte, uint64_t va, uint64_t arg)
{
    (void)va, (void)arg;
    pmm_free(*pte & PTE_ADDR);
    *pte = 0;
}

uint64_t vmm_user_unmap(uint64_t start, uint64_t end)
{
    bool shared = shared_address_space();
    uint64_t irq = spin_lock_irqsave(&vmm_lock);
    unmapped = 0;
    walk_user_locked(start, end, unmap_leaf, shared, PTE_PRESENT | PTE_SWAP);
    if (shared) {
        smp_tlb_shootdown(SMP_TLB_ALL);
        walk_user_locked(start, end, free_doomed_leaf, 0, PTE_DOOMED);
    }
    uint64_t n = unmapped;
    spin_unlock_irqrestore(&vmm_lock, irq);
    return n;
}

static void protect_leaf(uint64_t *pte, uint64_t va, uint64_t flags)
{
    uint64_t keep = *pte & (PTE_WRITE | PTE_COW);
    uint64_t e = *pte & ~(PTE_USER | PTE_WRITE | PTE_COW | PTE_NX);
    // writable again: the page may be shared since a fork, so the first write goes through vmm_user_cow
    if (flags & PTE_WRITE)
        e |= *pte & PTE_SHARED ? PTE_WRITE : keep != 0 ? keep : PTE_COW;
    e |= flags & (PTE_USER | PTE_NX);
    *pte = e & PTE_PRESENT ? pte_leaf(e, true) : e;
    invlpg(va);
}

void vmm_user_protect(uint64_t start, uint64_t end, uint64_t flags)
{
    uint64_t irq = spin_lock_irqsave(&vmm_lock);
    walk_user_locked(start, end, protect_leaf, flags, PTE_PRESENT | PTE_SWAP);
    if (shared_address_space())
        smp_tlb_shootdown(SMP_TLB_ALL);
    spin_unlock_irqrestore(&vmm_lock, irq);
}

// ---- swap (M65) ----

struct take {
    const struct vmm_pin *pins;
    int npins;
    struct vmm_swapped *out;
    uint32_t n, max;
};

static void take_leaf(uint64_t *pte, uint64_t va, uint64_t arg)
{
    struct take *t = (struct take *)arg;
    uint64_t e = *pte;
    if (t->n == t->max || !(e & PTE_USER) || (e & PTE_SHARED))
        return;
    if (e & PTE_ACCESSED) // in use lately. The TLBs keep their copies: at worst a page in use goes out and comes back
    {
        *pte = e & ~PTE_ACCESSED;
        return;
    }
    if (pmm_refcount(e & PTE_ADDR) != 1) // shared since a fork, or the page cache's. shortcut: such pages stay
        return;
    for (int i = 0; i < t->npins; i++)
        if (va < t->pins[i].end && va + PAGE_SIZE > t->pins[i].start)
            return;
    uint64_t slot = swap_slot_new();
    if (slot == 0)
    {
        t->max = t->n; // full
        return;
    }
    t->out[t->n++] = (struct vmm_swapped){ va, e & PTE_ADDR, slot, e };
    *pte = slot << 12 | PTE_SWAP | (e & (PTE_USER | PTE_WRITE | PTE_COW | PTE_NX));
}

uint32_t vmm_swap_take(uint64_t start, uint64_t end, const struct vmm_pin *pins, int npins, struct vmm_swapped *out, uint32_t max)
{
    struct take t = { pins, npins, out, 0, max };
    uint64_t irq = spin_lock_irqsave(&vmm_lock);
    walk_user_locked(start, end, take_leaf, (uint64_t)&t, PTE_PRESENT);
    if (t.n > 0)
        smp_tlb_shootdown(SMP_TLB_ALL); // from here on nobody writes to the pages
    spin_unlock_irqrestore(&vmm_lock, irq);
    return t.n;
}

void vmm_swap_undo(const struct vmm_swapped *s)
{
    uint64_t irq = spin_lock_irqsave(&vmm_lock);
    *user_leaf(s->va) = s->entry;
    spin_unlock_irqrestore(&vmm_lock, irq);
    swap_slot_put(s->slot);
}

bool vmm_swap_in(uint64_t va)
{
    va = ALIGN_DOWN(va, PAGE_SIZE);
    uint64_t e = vmm_user_entry(va), slot = (e & PTE_ADDR) >> 12, page = pmm_alloc_user();
    if (page == 0)
        return false;
    if (!swap_read(slot, page))
    {
        pmm_free(page);
        return false;
    }
    uint64_t irq = spin_lock_irqsave(&vmm_lock);
    // a fork's other half has the slot too: each reads its own copy, writable once the first write asks for it (PTE_COW)
    *user_leaf(va) = pte_leaf(page | (e & ~PTE_ADDR & ~PTE_SWAP) | PTE_PRESENT | PTE_ACCESSED, true);
    pte_sync();
    spin_unlock_irqrestore(&vmm_lock, irq);
    swap_slot_put(slot);
    return true;
}

static void find_leaf(uint64_t *pte, uint64_t va, uint64_t arg)
{
    if (!(*pte & PTE_PRESENT) && va < *(uint64_t *)arg)
        *(uint64_t *)arg = va;
}

uint64_t vmm_swap_find(uint64_t start, uint64_t end)
{
    uint64_t irq = spin_lock_irqsave(&vmm_lock);
    walk_user_locked(start, end, find_leaf, (uint64_t)&end, PTE_SWAP);
    spin_unlock_irqrestore(&vmm_lock, irq);
    return end;
}
