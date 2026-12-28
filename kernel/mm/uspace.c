#include <stdint.h>
#include <stdbool.h>
#include "drivers/timer.h"
#include "core/group.h"
#include "mm/uspace.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/swap.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/syscall.h"
#include "arch/cpu.h"
#include "fs/pcache.h"
#include "fs/tmpfs.h"
#include "fs/vfs.h"
#include "lib/string.h"

// per process, so mmap can't eat the kernel heap (1 MiB at most); GTK 4 with Mesa and LLVM needs over 1024
// shortcut: the areas are a list, walked by every page fault; make it a tree if a program with thousands of them is slow
#define AREAS_MAX   16384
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

// [start, end) must not overlap an existing area. An anonymous one extends the anonymous area just
// below if it has the same prot. A file area takes a new reference to file.
// an area's reference to its file; one that can write to it counts as a writer (sealing, tmpfs_seal)
static void file_hold(struct vm_area *a)
{
    if (a->file == NULL)
        return;
    vfs_ref(a->file);
    if (a->shared && !a->read_only_file)
        __atomic_add_fetch(&a->file->writers, 1, __ATOMIC_SEQ_CST);
}

static void file_drop(struct vm_area *a)
{
    if (a->file == NULL)
        return;
    if (a->shared && !a->read_only_file)
        __atomic_sub_fetch(&a->file->writers, 1, __ATOMIC_SEQ_CST);
    vfs_put(a->file);
}

static int add_area(struct uspace *us, uint64_t start, uint64_t end, uint32_t prot,
                    struct vnode *file, uint64_t offset, bool shared)
{
    struct vm_area **link = &us->areas;
    while (*link != NULL && (*link)->end <= start)
    {
        struct vm_area *a = *link;
        if (a->end == start && a->prot == prot && a->file == NULL && file == NULL && !a->shared && !shared
            && a->locked == us->lock_future)
        {
            a->end = end;
            return 0;
        }
        link = &a->next;
    }

    if (us->count >= AREAS_MAX)
        return -ENOMEM;
    struct vm_area *a = kmalloc(sizeof(*a));
    *a = (struct vm_area){ .start = start, .end = end, .prot = prot, .file = file, .offset = offset,
                           .shared = shared, .locked = us->lock_future, .next = *link };
    file_hold(a);
    *link = a;
    us->count++;
    return 0;
}

int uspace_add(struct uspace *us, uint64_t start, uint64_t end, uint32_t prot)
{
    return add_area(us, start, end, prot, NULL, 0, false);
}

static void free_area(struct uspace *us, struct vm_area *a)
{
    file_drop(a);
    kfree(a);
    us->count--;
}

// splits the area holding addr in two at addr, if addr is inside one; -ENOMEM if no room
static int split_at(struct uspace *us, uint64_t addr)
{
    struct vm_area *a = find(us, addr);
    if (a == NULL || a->start == addr)
        return 0;
    if (us->count >= AREAS_MAX)
        return -ENOMEM;
    struct vm_area *tail = kmalloc(sizeof(*tail));
    *tail = *a;
    tail->start = addr;
    tail->offset += addr - a->start;
    file_hold(tail);
    a->end = addr;
    a->next = tail;
    us->count++;
    return 0;
}

// takes [start, end) out of the area list, splitting areas; the caller unmaps the pages
static int remove_range(struct uspace *us, uint64_t start, uint64_t end)
{
    int err = split_at(us, start);
    if (err == 0)
        err = split_at(us, end);
    if (err < 0)
        return err;
    for (struct vm_area **link = &us->areas; *link != NULL;)
    {
        struct vm_area *a = *link;
        if (a->start >= start && a->end <= end)
        {
            *link = a->next;
            free_area(us, a);
        }
        else
            link = &a->next;
    }
    return 0;
}

// a MAP_SHARED area's pages in [start, end) that were written go back to the file; the first error, or 0
static int64_t write_back(struct uspace *us, uint64_t start, uint64_t end)
{
    int64_t err = 0;
    for (struct vm_area *a = us->areas; a != NULL && a->start < end; a = a->next)
    {
        if (a->file == NULL || !a->shared || a->end <= start)
            continue;
        uint64_t lo = a->start > start ? a->start : start, hi = a->end < end ? a->end : end;
        for (uint64_t va = lo; va < hi; va += PAGE_SIZE)
        {
            uint64_t e = vmm_user_entry(va), off = a->offset + (va - a->start), size = a->file->size;
            if ((e & PTE_PRESENT) && (e & PTE_DIRTY) && off < size)
            {
                int64_t n = a->file->ops->write(a->file, off, PHYS_TO_VIRT(e & PTE_ADDR), size - off < PAGE_SIZE ? size - off : PAGE_SIZE);
                if (n < 0 && err == 0)
                    err = n;
            }
        }
    }
    return err;
}

void uspace_layout(struct uspace *us, uint64_t program_end)
{
    // the heap starts up to 256 MiB past the program, mmap's top moves down by up to 1 TiB
    // (32-bit programs: both by up to 16 MiB; mmap from 1 GiB up to below the stack, whose own 8 MiB of randomness end there)
    uint64_t heap = program_end + (random_u64() % (us->compat ? 4096 : 65536)) * PAGE_SIZE;
    us->mmap_bottom = us->compat ? 1ULL << 30 : MMAP_BOTTOM;
    us->brk_start = us->brk = heap <= us->mmap_bottom ? heap : program_end;
    us->mmap_top = us->compat ? 0xFE000000ULL - (random_u64() % 4096) * PAGE_SIZE : MMAP_TOP - (random_u64() % (1ULL << 28)) * PAGE_SIZE;
}

void uspace_free(struct uspace *us)
{
    while (us->areas != NULL)
    {
        struct vm_area *a = us->areas;
        us->areas = a->next;
        free_area(us, a);
    }
}

static void add_resident(struct uspace *us, int64_t n)
{
    us->resident += (uint64_t)n;
    group_memory(us->group, n);
}

void uspace_copy(struct uspace *dst, struct uspace *src)
{
    mutex_lock(&src->lock);
    *dst = (struct uspace){ .lock = MUTEX_INIT, .brk_start = src->brk_start, .brk = src->brk, .mmap_bottom = src->mmap_bottom, .mmap_top = src->mmap_top, .compat = src->compat, .start_sp = src->start_sp,
                            .count = src->count, .group = src->group, .linux_abi = src->linux_abi, .max = { src->max[0], src->max[1] } };
    add_resident(dst, (int64_t)src->resident);
    memcpy(dst->exe, src->exe, sizeof(dst->exe));
    struct vm_area **link = &dst->areas;
    for (struct vm_area *a = src->areas; a != NULL; a = a->next)
    {
        *link = kmalloc(sizeof(**link));
        **link = *a;
        (*link)->locked = false;
        file_hold(*link);
        link = &(*link)->next;
    }
    *link = NULL;
    mutex_unlock(&src->lock);
}

static enum fault_result fault_locked(struct uspace *us, uint64_t addr, bool write, bool exec)
{
    uint64_t e = vmm_user_entry(addr);
    // another thread got here first, or this cpu's TLB had the entry from before a change
    if ((e & PTE_PRESENT) && (e & PTE_USER) && (!write || (e & PTE_WRITE)) && (!exec || !(e & PTE_NX)))
    {
        invlpg(ALIGN_DOWN(addr, PAGE_SIZE));
        return FAULT_OK;
    }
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
    if (e & PTE_SWAP)
        return vmm_swap_in(addr) ? FAULT_OK : FAULT_OOM; // shortcut: a failing swap disk looks like no memory
    if (group_memory_full(us->group, 1) != NULL)
        return FAULT_LIMIT;
    if (a->file == NULL)
    {
        if (!vmm_user_map_zero(addr, pte_flags(a->prot)))
            return FAULT_OOM;
        add_resident(us, 1);
        return FAULT_OK;
    }

    // the file's page from the page cache: shared, or copy-on-write for a private mapping (a
    // write faults again and copies it). Past the end of the file there is none: SIGBUS, as on Linux
    uint64_t va = ALIGN_DOWN(addr, PAGE_SIZE), off = a->offset + (va - a->start);
    if (off >= ALIGN_UP(a->file->size, PAGE_SIZE))
        return FAULT_BUS;
    int64_t phys = pcache_get(a->file, off / PAGE_SIZE);
    if (phys < 0)
        return phys == -ENOMEM ? FAULT_OOM : FAULT_SEGV;
    uint64_t flags = pte_flags(a->prot);
    flags = a->shared ? flags | PTE_SHARED : (flags & PTE_WRITE ? (flags & ~PTE_WRITE) | PTE_COW : flags);
    vmm_user_map(va, (uint64_t)phys, flags);
    pmm_free((uint64_t)phys); // the mapping holds its own reference now
    add_resident(us, 1);
    return FAULT_OK;
}

enum fault_result uspace_fault(struct uspace *us, uint64_t addr, bool write, bool exec)
{
    if (addr >= USER_LIMIT)
        return FAULT_SEGV;
    mutex_lock(&us->lock);
    enum fault_result r = fault_locked(us, addr, write, exec);
    mutex_unlock(&us->lock);
    // over its group's limit: the biggest process of the group ends, and this one goes on in its place unless that is the one
    struct group *full;
    for (int tries = 0; r == FAULT_LIMIT && tries < 500; tries++)
    {
        if ((full = group_memory_full(us->group, 1)) != NULL && process_group_oom(full))
            break;
        if (full != NULL)
            timer_sleep_ms(10);
        mutex_lock(&us->lock);
        r = fault_locked(us, addr, write, exec);
        mutex_unlock(&us->lock);
    }
    while (r == FAULT_OOM && swap_wait()) // others' idle pages went out meanwhile
    {
        mutex_lock(&us->lock);
        r = fault_locked(us, addr, write, exec);
        mutex_unlock(&us->lock);
    }
    return r;
}

bool uspace_mapped(struct uspace *us, uint64_t addr)
{
    mutex_lock(&us->lock);
    bool mapped = find(us, addr) != NULL;
    mutex_unlock(&us->lock);
    return mapped;
}

int64_t uspace_program(struct uspace *us, char *out, size_t size)
{
    mutex_lock(&us->lock);
    int64_t n = us->exe[0] != '\0' ? (int64_t)ksnprintf(out, size, "%s", us->exe) : -ENOENT;
    mutex_unlock(&us->lock);
    return n < (int64_t)size ? n : -ENAMETOOLONG;
}

void uspace_where(struct uspace *us, uint64_t addr, char *out, size_t size)
{
    mutex_lock(&us->lock);
    struct vm_area *a = find(us, addr);
    const char *path = a != NULL && a->file != NULL ? pcache_path(a->file) : NULL;
    if (path != NULL)
        ksnprintf(out, size, "%s+0x%lx", path, a->offset + (addr - a->start));
    else
        ksnprintf(out, size, "0x%lx", addr);
    mutex_unlock(&us->lock);
}

int64_t uspace_access(struct uspace *us, uint64_t addr, void *buf, uint64_t len, bool write)
{
    uint64_t done = 0;
    while (done < len && addr + done < USER_LIMIT)
    {
        uint64_t va = addr + done, page = ALIGN_DOWN(va, PAGE_SIZE), in = va - page;
        uint64_t n = PAGE_SIZE - in < len - done ? PAGE_SIZE - in : len - done;
        mutex_lock(&us->lock);
        struct vm_area *a = find(us, va);
        bool ok = a != NULL && !(write && a->shared);
        uint64_t e = ok ? vmm_user_entry(page) : 0;
        if (ok && !(e & PTE_PRESENT))
        {
            ok = fault_locked(us, page, false, false) == FAULT_OK;
            e = ok ? vmm_user_entry(page) : 0;
        }
        ok = ok && (e & PTE_PRESENT) && !(write && (e & PTE_SHARED));
        if (ok && write && !(e & PTE_WRITE))
        {
            ok = vmm_user_unshare(page);
            e = vmm_user_entry(page);
        }
        if (ok) // through the direct map: the page's own protection doesn't matter
        {
            uint8_t *at = (uint8_t *)PHYS_TO_VIRT(e & PTE_ADDR) + in;
            if (write)
                memcpy(at, (uint8_t *)buf + done, n);
            else
                memcpy((uint8_t *)buf + done, at, n);
        }
        mutex_unlock(&us->lock);
        if (!ok)
            break;
        done += n;
    }
    return done > 0 || len == 0 ? (int64_t)done : -EIO;
}

size_t uspace_format_maps(struct uspace *us, char *buf, size_t size)
{
    size_t n = 0;
    mutex_lock(&us->lock);
    for (struct vm_area *a = us->areas; a != NULL; a = a->next)
    {
        const char *path = a->file != NULL ? pcache_path(a->file) : NULL;
        n += ksnprintf(n < size ? buf + n : NULL, n < size ? size - n : 0, "%lx-%lx %c%c%c%c %lx %x:0 %lu %s\n", a->start, a->end,
                       a->prot & PROT_READ ? 'r' : '-', a->prot & PROT_WRITE ? 'w' : '-', a->prot & PROT_EXEC ? 'x' : '-',
                       a->shared ? 's' : 'p', a->offset, a->file != NULL ? a->file->dev : 0, a->file != NULL ? a->file->ino : 0,
                       path != NULL ? path : a->start == ALIGN_UP(us->brk_start, PAGE_SIZE) ? "[heap]" : "");
    }
    mutex_unlock(&us->lock);
    return n;
}

bool uspace_swap_in(struct uspace *us)
{
    bool ok = true;
    mutex_lock(&us->lock);
    for (struct vm_area *a = us->areas; a != NULL && ok; a = a->next)
        for (uint64_t va = a->start; ok && (va = vmm_swap_find(va, a->end)) < a->end; va += PAGE_SIZE)
            ok = vmm_swap_in(va);
    mutex_unlock(&us->lock);
    return ok;
}

// M65: [addr, end) stays in memory until this thread's next system call, since the kernel is about to touch it
static void pin(struct uspace *us, uint64_t addr, uint64_t end)
{
    struct thread_user *t = thread_user(thread_current());
    uint32_t n = t->npins;
    if (n > 0 && n <= THREAD_PINS && addr >= t->pins[n - 1].start && addr <= t->pins[n - 1].end) // strings, a byte or a page at a time
        t->pins[n - 1].end = end > t->pins[n - 1].end ? end : t->pins[n - 1].end;
    else
    {
        if (n < THREAD_PINS)
            t->pins[n].start = addr, t->pins[n].end = end;
        if (n <= THREAD_PINS)
            __atomic_store_n(&t->npins, n + 1, __ATOMIC_SEQ_CST); // one more than fit: all of the process stays
    }
    if (swap_active()) // a round that did not see the pin is over once we had the lock
    {
        mutex_lock(&us->lock);
        mutex_unlock(&us->lock);
    }
}

static bool user_access(uint64_t addr, uint64_t len, bool write)
{
    if (len == 0)
        return true;
    if (addr + len < addr || addr + len > USER_LIMIT)
        return false;

    struct uspace *us = &thread_current_process()->mem;
    pin(us, addr, addr + len);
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

// the highest free gap of len bytes in [mmap_bottom, mmap_top), or 0 (see uspace.h)
uint64_t uspace_find_gap(struct uspace *us, uint64_t len)
{
    uint64_t best = 0, prev_end = us->mmap_bottom, top = us->mmap_top;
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
    write_back(us, start, end); // munmap can't report an error: msync does
    int64_t err = remove_range(us, start, end);
    if (err == 0)
    {
        uint64_t n = vmm_user_unmap(start, end);
        add_resident(us, -(int64_t)(n < us->resident ? n : us->resident));
    }
    return err;
}

void uspace_unmap_all(struct uspace *us)
{
    mutex_lock(&us->lock);
    write_back(us, 0, USER_LIMIT);
    uspace_free(us);
    vmm_user_unmap(0, USER_LIMIT);
    add_resident(us, -(int64_t)us->resident);
    mutex_unlock(&us->lock);
}

// RLIMIT_AS: would mapping len bytes at addr (whatever is there now goes) pass the limit?
static bool over_limit(struct uspace *us, uint64_t addr, uint64_t len)
{
    if (us->max[0] == UINT64_MAX)
        return false;
    uint64_t used = len;
    for (struct vm_area *a = us->areas; a != NULL; a = a->next)
    {
        uint64_t from = a->start > addr ? a->start : addr, to = a->end < addr + len ? a->end : addr + len;
        used += a->end - a->start - (from < to ? to - from : 0);
    }
    return used > us->max[0];
}

static int64_t mmap_locked(struct uspace *us, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags,
                           struct vnode *file, uint64_t offset, bool file_writable, const uint64_t *shared)
{
    // flags that change nothing here: memory is never reserved up front anyway
    flags &= ~(uint64_t)(MAP_NORESERVE | MAP_POPULATE | MAP_STACK);
    uint64_t kind = flags & (MAP_SHARED | MAP_PRIVATE);
    if (len == 0 || len > USER_LIMIT || (prot & ~(uint64_t)(PROT_READ | PROT_WRITE | PROT_EXEC))
        || (flags & ~(uint64_t)(MAP_FIXED | MAP_ANONYMOUS | MAP_SHARED | MAP_PRIVATE)) != 0
        || (shared != NULL ? kind != MAP_SHARED
            : file == NULL ? kind != MAP_PRIVATE : kind == 0 || kind == (MAP_SHARED | MAP_PRIVATE)))
        return -EINVAL; // shared anonymous memory comes here as SYS_SHM pages (sys_mmap)
    len = ALIGN_UP(len, PAGE_SIZE);

    if (file != NULL && kind == MAP_SHARED && (prot & PROT_WRITE) && !file_writable)
        return -EACCES;
    if (flags & MAP_FIXED)
    {
        if (addr % PAGE_SIZE != 0 || addr < PAGE_SIZE || addr > USER_LIMIT - len)
            return -EINVAL;
        if (over_limit(us, addr, len))
            return -ENOMEM;
        int64_t err = unmap(us, addr, addr + len);
        if (err < 0)
            return err;
    }
    else
    {
        // the address asked for, if it is free (Go keeps its heap where the addresses say something), else any
        bool free = addr != 0 && addr % PAGE_SIZE == 0 && addr >= us->brk && addr < USER_LIMIT && len <= USER_LIMIT - addr;
        for (struct vm_area *a = us->areas; a != NULL && free; a = a->next)
            free = a->end <= addr || a->start >= addr + len;
        if (!free)
            addr = uspace_find_gap(us, len);
        if (addr == 0 || over_limit(us, addr, len))
            return -ENOMEM;
    }

    int err = add_area(us, addr, addr + len, prot, file, offset, kind == MAP_SHARED && (file != NULL || shared != NULL));
    if (err < 0)
        return err;
    bool sealed = file != NULL && kind == MAP_SHARED && (__atomic_load_n(&file->seals, __ATOMIC_SEQ_CST) & SEAL_WRITE);
    if (sealed && (prot & PROT_WRITE))
    {
        unmap(us, addr, addr + len);
        return -EPERM;
    }
    if (file != NULL && kind == MAP_SHARED && (!file_writable || sealed))
    {
        find(us, addr)->read_only_file = true;
        __atomic_sub_fetch(&file->writers, 1, __ATOMIC_SEQ_CST);
    }
    if (shared != NULL) // all at once: the area doesn't remember them
    {
        for (uint64_t off = 0; off < len; off += PAGE_SIZE)
            vmm_user_map(addr + off, shared[off / PAGE_SIZE], pte_flags(prot) | PTE_SHARED);
        add_resident(us, (int64_t)(len / PAGE_SIZE));
        return (int64_t)addr;
    }
    return (int64_t)addr; // a file's pages come from the page cache on first touch
}
int64_t uspace_mmap(struct uspace *us, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags,
                    struct vnode *file, uint64_t offset, bool file_writable, const uint64_t *shared)
{
    mutex_lock(&us->lock);
    int64_t r = mmap_locked(us, addr, len, prot, flags, file, offset, file_writable, shared);
    mutex_unlock(&us->lock);
    return r;
}

int64_t uspace_munmap(struct uspace *us, uint64_t addr, uint64_t len)
{
    if (addr % PAGE_SIZE != 0 || len == 0 || addr >= USER_LIMIT || len > USER_LIMIT - addr)
        return -EINVAL;
    mutex_lock(&us->lock);
    int64_t r = unmap(us, addr, addr + ALIGN_UP(len, PAGE_SIZE));
    mutex_unlock(&us->lock);
    return r;
}

int64_t uspace_discard(struct uspace *us, uint64_t addr, uint64_t len)
{
    if (addr % PAGE_SIZE != 0 || addr >= USER_LIMIT || len > USER_LIMIT - addr)
        return -EINVAL;
    uint64_t end = addr + ALIGN_UP(len, PAGE_SIZE);
    int64_t err = 0;
    mutex_lock(&us->lock);
    for (struct vm_area *a = us->areas; a != NULL && a->start < end && err == 0; a = a->next)
    {
        uint64_t from = a->start > addr ? a->start : addr, to = a->end < end ? a->end : end;
        if (from >= to || (a->shared && a->file == NULL)) // the only trace of shared memory is its pages here
            continue;
        if (a->locked)
            err = -EINVAL;
        else if (!a->shared)
        {
            uint64_t n = vmm_user_unmap(from, to);
            add_resident(us, -(int64_t)(n < us->resident ? n : us->resident));
        }
    }
    mutex_unlock(&us->lock);
    return err;
}

int64_t uspace_msync(struct uspace *us, uint64_t addr, uint64_t len)
{
    if (addr % PAGE_SIZE != 0 || addr >= USER_LIMIT || len > USER_LIMIT - addr)
        return -EINVAL;
    mutex_lock(&us->lock);
    int64_t r = write_back(us, addr, addr + ALIGN_UP(len, PAGE_SIZE));
    mutex_unlock(&us->lock);
    return r;
}

int64_t uspace_unmap_area(struct uspace *us, uint64_t addr)
{
    mutex_lock(&us->lock);
    struct vm_area *a = find(us, addr);
    int64_t r = a == NULL || a->start != addr ? -EINVAL : unmap(us, a->start, a->end);
    mutex_unlock(&us->lock);
    return r;
}

static int64_t mprotect_locked(struct uspace *us, uint64_t addr, uint64_t len, uint64_t prot)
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
    for (struct vm_area *a = us->areas; a != NULL && a->start < end; a = a->next)
        if (a->end > addr && a->read_only_file && (prot & PROT_WRITE))
            return -EACCES;
    if (split_at(us, addr) < 0 || split_at(us, end) < 0)
        return -ENOMEM;
    for (struct vm_area *a = us->areas; a != NULL && a->start < end; a = a->next)
        if (a->start >= addr)
            a->prot = (uint32_t)prot;
    uint64_t flags = pte_flags(prot);
    vmm_user_protect(addr, end, prot & (PROT_READ | PROT_WRITE | PROT_EXEC) ? flags : flags & ~PTE_USER);
    return 0;
}

int64_t uspace_mprotect(struct uspace *us, uint64_t addr, uint64_t len, uint64_t prot)
{
    mutex_lock(&us->lock);
    int64_t r = mprotect_locked(us, addr, len, prot);
    mutex_unlock(&us->lock);
    return r;
}

// under us->lock: marks [addr, end), all of it mapped, and counts against the limit
static int64_t set_locked(struct uspace *us, uint64_t addr, uint64_t end, bool on, uint64_t limit)
{
    uint64_t covered = addr, locked = 0;
    for (struct vm_area *a = us->areas; a != NULL; a = a->next)
    {
        if (a->start <= covered && a->end > covered)
            covered = a->end;
        uint64_t from = a->start > addr ? a->start : addr, to = a->end < end ? a->end : end;
        uint64_t inside = from < to ? to - from : 0;
        locked += a->locked ? a->end - a->start : inside;
    }
    if (covered < end || (on && locked > limit) || split_at(us, addr) < 0 || split_at(us, end) < 0)
        return -ENOMEM;
    for (struct vm_area *a = us->areas; a != NULL && a->start < end; a = a->next)
        if (a->start >= addr)
            a->locked = on;
    return 0;
}

// faults in what [addr, end) is allowed to have; writable private pages get their own copy now
static int64_t populate(struct uspace *us, uint64_t addr, uint64_t end)
{
    for (uint64_t va = addr; va < end; va += PAGE_SIZE)
    {
        mutex_lock(&us->lock);
        struct vm_area *a = us->areas;
        while (a != NULL && a->end <= va)
            a = a->next;
        uint64_t next = a == NULL ? end : a->start;
        bool read = a != NULL && (a->prot & PROT_READ), write = read && (a->prot & PROT_WRITE);
        uint64_t area_end = a != NULL ? a->end : end;
        mutex_unlock(&us->lock);
        if (next > va)
            va = next - PAGE_SIZE; // a hole (another thread's munmap, or between mlockall's areas)
        else if (!read)
            va = area_end - PAGE_SIZE;
        else if (uspace_fault(us, va, write, false) != FAULT_OK)
            return -ENOMEM;
    }
    return 0;
}

int64_t uspace_mlock(struct uspace *us, uint64_t addr, uint64_t len, bool on, uint64_t limit)
{
    if (addr >= USER_LIMIT || len > USER_LIMIT - addr)
        return len == 0 ? 0 : -ENOMEM;
    uint64_t start = ALIGN_DOWN(addr, PAGE_SIZE), end = ALIGN_UP(addr + len, PAGE_SIZE);
    if (len == 0)
        return 0;
    mutex_lock(&us->lock);
    int64_t err = set_locked(us, start, end, on, limit);
    mutex_unlock(&us->lock);
    return err < 0 || !on ? err : populate(us, start, end);
}

int64_t uspace_mlockall(struct uspace *us, uint64_t flags, uint64_t limit)
{
    if (flags > 3)
        return -EINVAL;
    mutex_lock(&us->lock);
    uint64_t total = 0, end = 0;
    for (struct vm_area *a = us->areas; a != NULL; a = a->next)
        total += a->end - a->start, end = a->end;
    if ((flags & 1) && total > limit)
    {
        mutex_unlock(&us->lock);
        return -ENOMEM;
    }
    us->lock_future = (flags & 2) != 0; // shortcut: future areas are not counted against the limit; when users share a machine that swaps
    for (struct vm_area *a = us->areas; a != NULL && (flags == 0 || (flags & 1)); a = a->next)
        a->locked = flags != 0;
    mutex_unlock(&us->lock);
    return flags & 1 ? populate(us, 0, end) : 0;
}

static uint64_t brk_locked(struct uspace *us, uint64_t addr)
{
    if (addr < us->brk_start || addr > us->mmap_bottom)
        return us->brk; // like Linux: an impossible request just reports the break

    uint64_t old_end = ALIGN_UP(us->brk, PAGE_SIZE), new_end = ALIGN_UP(addr, PAGE_SIZE);
    if (new_end > old_end)
    {
        for (struct vm_area *a = us->areas; a != NULL; a = a->next)
            if (a->start < new_end && a->end > old_end)
                return us->brk; // would run into another mapping
        if (over_limit(us, old_end, new_end - old_end) || uspace_add(us, old_end, new_end, PROT_READ | PROT_WRITE) < 0)
            return us->brk;
    }
    else if (new_end < old_end && unmap(us, new_end, old_end) < 0)
    {
        return us->brk;
    }

    us->brk = addr;
    return addr;
}

uint64_t uspace_brk(struct uspace *us, uint64_t addr)
{
    mutex_lock(&us->lock);
    uint64_t r = brk_locked(us, addr);
    mutex_unlock(&us->lock);
    return r;
}

int uspace_add_file(struct uspace *us, uint64_t start, uint64_t end, uint32_t prot, struct vnode *file, uint64_t offset)
{
    return add_area(us, start, end, prot, file, offset, false);
}
