#include <stdint.h>
#include <stdbool.h>
#include "mm/uspace.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "core/process.h"
#include "core/syscall.h"
#include "arch/x86_64/cpu.h"
#include "fs/vfs.h"

#define AREAS_MAX   1024                          // per process, so mmap can't eat the kernel heap
#define MMAP_TOP    (USER_LIMIT - (16ULL << 30))  // mmap stays 16 GiB below the stack
#define MMAP_BOTTOM USER_PROGRAM_LIMIT                // and above the program and its brk heap

static uint64_t pte_flags(uint32_t prot)
{
    uint64_t flags = PTE_USER;
    if (prot & PROT_WRITE)
        flags |= PTE_WRITE;
    if (!(prot & PROT_EXEC))
        flags |= PTE_NX;
    return flags;
}

static struct vm_area *find(struct uspace *us, uint64_t addr)
{
    for (struct vm_area *a = us->areas; a != NULL && a->start <= addr; a = a->next)
        if (addr < a->end)
            return a;
    return NULL;
}

// [start, end) must not overlap an existing area. Extends the area just below if it has the same prot.
int uspace_add(struct uspace *us, uint64_t start, uint64_t end, uint32_t prot)
{
    struct vm_area **link = &us->areas;
    while (*link != NULL && (*link)->end <= start)
    {
        struct vm_area *a = *link;
        if (a->end == start && a->prot == prot)
        {
            a->end = end;
            return 0;
        }
        link = &a->next;
    }

    if (us->count >= AREAS_MAX)
        return -ENOMEM;
    struct vm_area *a = kmalloc(sizeof(*a));
    *a = (struct vm_area){ .start = start, .end = end, .prot = prot, .next = *link };
    *link = a;
    us->count++;
    return 0;
}

// takes [start, end) out of the area list, splitting areas; the caller unmaps the pages
static int remove_range(struct uspace *us, uint64_t start, uint64_t end)
{
    for (struct vm_area **link = &us->areas; *link != NULL;)
    {
        struct vm_area *a = *link;
        if (a->end <= start || a->start >= end)
        {
            link = &a->next;
        }
        else if (a->start < start && a->end > end) // a hole in the middle: split in two
        {
            if (us->count >= AREAS_MAX)
                return -ENOMEM;
            struct vm_area *tail = kmalloc(sizeof(*tail));
            *tail = (struct vm_area){ .start = end, .end = a->end, .prot = a->prot, .next = a->next };
            a->end = start;
            a->next = tail;
            us->count++;
            return 0;
        }
        else if (a->start < start)
        {
            a->end = start;
            link = &a->next;
        }
        else if (a->end > end)
        {
            a->start = end;
            link = &a->next;
        }
        else
        {
            *link = a->next;
            kfree(a);
            us->count--;
        }
    }
    return 0;
}

void uspace_layout(struct uspace *us, uint64_t program_end)
{
    // the heap starts up to 256 MiB past the program, mmap's top moves down by up to 1 TiB
    uint64_t heap = program_end + (random_u64() % 65536) * PAGE_SIZE;
    us->brk_start = us->brk = heap <= MMAP_BOTTOM ? heap : program_end;
    us->mmap_top = MMAP_TOP - (random_u64() % (1ULL << 28)) * PAGE_SIZE;
}

void uspace_free(struct uspace *us)
{
    while (us->areas != NULL)
    {
        struct vm_area *a = us->areas;
        us->areas = a->next;
        kfree(a);
    }
    us->count = 0;
}

void uspace_copy(struct uspace *dst, const struct uspace *src)
{
    *dst = (struct uspace){ .brk_start = src->brk_start, .brk = src->brk, .mmap_top = src->mmap_top, .count = src->count };
    struct vm_area **link = &dst->areas;
    for (const struct vm_area *a = src->areas; a != NULL; a = a->next)
    {
        *link = kmalloc(sizeof(**link));
        **link = *a;
        link = &(*link)->next;
    }
    *link = NULL;
}

enum fault_result uspace_fault(struct uspace *us, uint64_t addr, bool write, bool exec)
{
    if (addr >= USER_LIMIT)
        return FAULT_SEGV;

    uint64_t e = vmm_user_entry(addr);
    if (e & PTE_PRESENT)
    {
        if (!write || exec)
            return FAULT_SEGV;
        int r = vmm_user_cow(addr);
        return r > 0 ? FAULT_OK : r < 0 ? FAULT_OOM : FAULT_SEGV;
    }

    struct vm_area *a = find(us, addr);
    if (a == NULL || !(a->prot & PROT_READ) || (write && !(a->prot & PROT_WRITE))
        || (exec && !(a->prot & PROT_EXEC)))
        return FAULT_SEGV;
    return vmm_user_map_zero(addr, pte_flags(a->prot)) ? FAULT_OK : FAULT_OOM;
}

static bool user_access(uint64_t addr, uint64_t len, bool write)
{
    if (len == 0)
        return true;
    if (addr + len < addr || addr + len > USER_LIMIT)
        return false;

    struct uspace *us = &thread_current_process()->mem;
    for (uint64_t page = ALIGN_DOWN(addr, PAGE_SIZE); page < addr + len; page += PAGE_SIZE)
    {
        uint64_t e = vmm_user_entry(page);
        if ((e & PTE_PRESENT) && (e & PTE_USER) && (!write || (e & PTE_WRITE)))
            continue;
        if (uspace_fault(us, page, write, false) != FAULT_OK)
            return false;
    }
    return true;
}

bool user_readable(uint64_t addr, uint64_t len)
{
    return user_access(addr, len, false);
}

bool user_writable(uint64_t addr, uint64_t len)
{
    return user_access(addr, len, true);
}

// the highest free gap of len bytes in [MMAP_BOTTOM, mmap_top), or 0 (see uspace.h)
uint64_t uspace_find_gap(struct uspace *us, uint64_t len)
{
    uint64_t best = 0, prev_end = MMAP_BOTTOM, top = us->mmap_top;
    for (struct vm_area *a = us->areas; ; a = a->next)
    {
        uint64_t gap_end = a == NULL || a->start > top ? top : a->start;
        if (gap_end > prev_end && gap_end - prev_end >= len)
            best = gap_end - len;
        if (a == NULL || a->start >= top)
            return best;
        if (a->end > prev_end)
            prev_end = a->end;
    }
}

static int64_t unmap(struct uspace *us, uint64_t start, uint64_t end)
{
    int64_t err = remove_range(us, start, end);
    if (err == 0)
        vmm_user_unmap(start, end);
    return err;
}

int64_t uspace_mmap(struct uspace *us, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags,
                    struct vnode *file, uint64_t offset, const uint64_t *shared)
{
    // flags that change nothing here: memory is never reserved up front anyway
    flags &= ~(uint64_t)(MAP_NORESERVE | MAP_POPULATE | MAP_STACK);
    uint64_t kind = flags & (MAP_SHARED | MAP_PRIVATE);
    if (len == 0 || len > USER_LIMIT || (prot & ~(uint64_t)(PROT_READ | PROT_WRITE | PROT_EXEC))
        || (flags & ~(uint64_t)(MAP_FIXED | MAP_ANONYMOUS | MAP_SHARED | MAP_PRIVATE)) != 0
        || (shared != NULL ? kind != MAP_SHARED
            : file == NULL ? kind != MAP_PRIVATE : kind == 0 || kind == (MAP_SHARED | MAP_PRIVATE)))
        return -EINVAL; // shortcut: no shared anonymous memory (it needs a page cache); SYS_SHM instead
    len = ALIGN_UP(len, PAGE_SIZE);

    if (flags & MAP_FIXED)
    {
        if (addr % PAGE_SIZE != 0 || addr < PAGE_SIZE || addr > USER_LIMIT - len)
            return -EINVAL;
        int64_t err = unmap(us, addr, addr + len);
        if (err < 0)
            return err;
    }
    else
    {
        addr = uspace_find_gap(us, len); // shortcut: ignores the address hint
        if (addr == 0)
            return -ENOMEM;
    }

    int err = uspace_add(us, addr, addr + len, prot);
    if (err < 0)
        return err;
    if (shared != NULL) // all at once: the area doesn't remember them
    {
        for (uint64_t off = 0; off < len; off += PAGE_SIZE)
            vmm_user_map(addr + off, shared[off / PAGE_SIZE], pte_flags(prot) | PTE_SHARED);
        return (int64_t)addr;
    }
    if (file == NULL)
        return (int64_t)addr;

    // shortcut: the file is read in now, page by page (a copy, so later writes to the file don't
    // show); map pages from a page cache on first touch once there is one
    for (uint64_t off = 0; off < len && offset + off < file->size; off += PAGE_SIZE)
    {
        uint64_t n = file->size - (offset + off) < PAGE_SIZE ? file->size - (offset + off) : PAGE_SIZE;
        if (!vmm_user_map_zero(addr + off, pte_flags(prot)))
        {
            unmap(us, addr, addr + len);
            return -ENOMEM;
        }
        void *page = PHYS_TO_VIRT(vmm_user_entry(addr + off) & PTE_ADDR);
        if (vfs_read(file, offset + off, page, n) < 0)
        {
            unmap(us, addr, addr + len);
            return -EIO;
        }
    }
    return (int64_t)addr;
}
int64_t uspace_munmap(struct uspace *us, uint64_t addr, uint64_t len)
{
    if (addr % PAGE_SIZE != 0 || len == 0 || addr >= USER_LIMIT || len > USER_LIMIT - addr)
        return -EINVAL;
    return unmap(us, addr, addr + ALIGN_UP(len, PAGE_SIZE));
}

int64_t uspace_mprotect(struct uspace *us, uint64_t addr, uint64_t len, uint64_t prot)
{
    if (addr % PAGE_SIZE != 0 || addr >= USER_LIMIT || len > USER_LIMIT - addr
        || (prot & ~(uint64_t)(PROT_READ | PROT_WRITE | PROT_EXEC)))
        return -EINVAL;
    uint64_t end = addr + ALIGN_UP(len, PAGE_SIZE);
    if (end == addr)
        return 0;

    // like Linux: every page must be mapped (ENOMEM otherwise)
    uint64_t covered = addr;
    for (struct vm_area *a = us->areas; a != NULL && a->start <= covered && covered < end; a = a->next)
        if (a->end > covered)
            covered = a->end;
    if (covered < end)
        return -ENOMEM;
    // a split and a new area at most: check first, so the range is never left out of the list
    if (us->count + 2 > AREAS_MAX)
        return -ENOMEM;

    remove_range(us, addr, end);
    uspace_add(us, addr, end, prot);
    uint64_t flags = pte_flags(prot);
    vmm_user_protect(addr, end, prot & (PROT_READ | PROT_WRITE | PROT_EXEC) ? flags : flags & ~PTE_USER);
    return 0;
}

uint64_t uspace_brk(struct uspace *us, uint64_t addr)
{
    if (addr < us->brk_start || addr > MMAP_BOTTOM)
        return us->brk; // like Linux: an impossible request just reports the break

    uint64_t old_end = ALIGN_UP(us->brk, PAGE_SIZE), new_end = ALIGN_UP(addr, PAGE_SIZE);
    if (new_end > old_end)
    {
        for (struct vm_area *a = us->areas; a != NULL; a = a->next)
            if (a->start < new_end && a->end > old_end)
                return us->brk; // would run into another mapping
        if (uspace_add(us, old_end, new_end, PROT_READ | PROT_WRITE) < 0)
            return us->brk;
    }
    else if (new_end < old_end && unmap(us, new_end, old_end) < 0)
    {
        return us->brk;
    }

    us->brk = addr;
    return addr;
}
