#pragma once
#include <stdint.h>
#include <stdbool.h>

// A process's user memory: the areas it may use (ELF segments, heap, stack, mmap) with
// their permissions. Pages inside an area are allocated on first touch (demand-zero);
// touching anything outside one is a segfault. Only the process's own thread uses this.
struct vm_area {
    uint64_t start, end;   // page aligned, [start, end)
    uint32_t prot;         // PROT_* (syscall.h)
    struct vm_area *next;  // sorted by address, never overlapping
};

struct uspace {
    struct vm_area *areas;
    uint32_t count;
    uint64_t brk_start, brk; // the heap brk() grows: [brk_start, brk)
    uint64_t mmap_top;       // mmap looks for room below this
};

// Nothing is mapped at or above this: the top user page stays unmapped, so a user rip or
// rsp is never close to the non-canonical hole.
#define USER_LIMIT 0x7fffffff0000ULL
#define USER_PROGRAM_LIMIT (1ULL << 32) // programs load below 4 GiB; brk grows up to here, mmap above

enum fault_result { FAULT_OK, FAULT_SEGV, FAULT_OOM };

int uspace_add(struct uspace *us, uint64_t start, uint64_t end, uint32_t prot); // 0 or -ENOMEM
// ASLR for a new program that ends at program_end: puts the brk heap and the mmap area at random places
void uspace_layout(struct uspace *us, uint64_t program_end);
void uspace_free(struct uspace *us); // the area list; the pages go with the address space
void uspace_copy(struct uspace *dst, const struct uspace *src); // for fork

// A user-mode access to addr in the current address space failed: maps a zero page or
// copies a copy-on-write page if the area allows the access.
enum fault_result uspace_fault(struct uspace *us, uint64_t addr, bool write, bool exec);

// For system calls: true if the current process may read (write) [addr, addr + len).
// Faults the pages in first, so the kernel can then access them directly.
bool user_readable(uint64_t addr, uint64_t len);
bool user_writable(uint64_t addr, uint64_t len);

struct vnode;
// mmap: anonymous memory (file and shared NULL), a copy of file from offset (page aligned; the caller
// checked the file may be read), or with MAP_SHARED the physical pages in shared (at least len
// bytes of them; mapped at once, PTE_SHARED). Returns the address or -errno.
int64_t uspace_mmap(struct uspace *us, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags,
                    struct vnode *file, uint64_t offset, const uint64_t *shared);
int64_t uspace_munmap(struct uspace *us, uint64_t addr, uint64_t len);
// changes the protection of mapped pages in the current address space; -ENOMEM if any page isn't mapped
int64_t uspace_mprotect(struct uspace *us, uint64_t addr, uint64_t len, uint64_t prot);
// the highest free range of len bytes (page aligned) in the mmap area, or 0
uint64_t uspace_find_gap(struct uspace *us, uint64_t len);
uint64_t uspace_brk(struct uspace *us, uint64_t addr); // returns the (new) break
