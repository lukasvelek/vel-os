#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "core/sched.h"

// A process's user memory: the areas it may use (ELF segments, heap, stack, mmap) with
// their permissions. Pages inside an area are allocated on first touch (demand-zero);
// touching anything outside one is a segfault. lock serializes the process's threads (M26b).
struct vnode;
struct vm_area {
    uint64_t start, end;   // page aligned, [start, end)
    uint32_t prot;         // PROT_* (syscall.h)
    // a mapped file (M26c), with a reference: its page cache pages, offset at start; NULL: anonymous
    struct vnode *file;
    uint64_t offset;
    bool shared;           // MAP_SHARED: writes reach the file
    bool read_only_file;   // shared, from an fd open read-only: mprotect may not add PROT_WRITE
    bool locked;           // mlock (M65): never goes to swap
    struct vm_area *next;  // sorted by address, never overlapping
};

struct uspace {
    struct mutex lock;       // guards everything here and the user page tables' entries
    struct vm_area *areas;
    uint32_t count;
    uint64_t brk_start, brk; // the heap brk() grows: [brk_start, brk)
    uint64_t mmap_bottom, mmap_top; // mmap looks for room between these; brk ends at the first
    uint64_t max[2];         // RLIMIT_AS in bytes, soft and hard
    bool lock_future;        // mlockall(MCL_FUTURE): new areas are locked
    bool linux_abi;          // its program makes Linux's system calls (M50a)
    bool compat;             // and is a 32-bit one (M50b): everything lies below 4 GiB
    char exe[256];           // the program's path (VFS_PATH_MAX)
    uint64_t start_sp;       // where its stack began: argc, argv, envp, auxv; 0: not told (process_auxv)
    uint64_t resident;       // pages mapped, about (faulted in, less unmapped): picks the OOM victim. Changed by add_resident
    struct group *group;     // the process's (M60a), which counts them too
};

// Nothing is mapped at or above this: the top user page stays unmapped, so a user rip or
// rsp is never close to the non-canonical hole.
#define USER_LIMIT 0x7fffffff0000ULL
#define USER_LIMIT32 0xFFFFE000ULL // the same for a 32-bit program
#define USER_PROGRAM_LIMIT (1ULL << 32) // programs load below 4 GiB; brk grows up to here, mmap above

enum fault_result { FAULT_OK, FAULT_SEGV, FAULT_OOM, FAULT_BUS, FAULT_LIMIT }; // FAULT_BUS: a file mapping past the end of its file; FAULT_LIMIT: its group's memory limit ends the process

int uspace_add(struct uspace *us, uint64_t start, uint64_t end, uint32_t prot);
// a private mapping of file from offset (page aligned), filled from the page cache on first touch
int uspace_add_file(struct uspace *us, uint64_t start, uint64_t end, uint32_t prot, struct vnode *file, uint64_t offset); // 0 or -ENOMEM
// ASLR for a new program that ends at program_end: puts the brk heap and the mmap area at random places
void uspace_layout(struct uspace *us, uint64_t program_end);
void uspace_free(struct uspace *us); // the area list; the pages go with the address space
// exit and execve: writes MAP_SHARED changes back to their files, then unmaps everything
void uspace_unmap_all(struct uspace *us);
void uspace_copy(struct uspace *dst, struct uspace *src); // for fork

// A user-mode access to addr in the current address space failed: maps a zero page or
// copies a copy-on-write page if the area allows the access.
enum fault_result uspace_fault(struct uspace *us, uint64_t addr, bool write, bool exec);
bool uspace_mapped(struct uspace *us, uint64_t addr); // something is mapped at addr, whatever its protection

// ptrace and /proc/PID/mem (M62): copies len bytes at addr of the current address space, whose memory map is us, to or
// from kernel memory; -> how many (fewer at the first page that can't be reached), or -EIO. Writing ignores the pages'
// protection (breakpoints in code) but never reaches a file or shared memory: a private page is copied first.
int64_t uspace_access(struct uspace *us, uint64_t addr, void *buf, uint64_t len, bool write);
size_t uspace_format_maps(struct uspace *us, char *buf, size_t size); // /proc/PID/maps; the length it needs

// where addr is, for a backtrace: "path+0xoffset" in the file mapped there (its file offset), else "0xaddr"
int64_t uspace_program(struct uspace *us, char *out, size_t size); // the path of the program itself, as execve got it; length
void uspace_where(struct uspace *us, uint64_t addr, char *out, size_t size);

bool uspace_swap_in(struct uspace *us); // swapoff: every page of the current address space, us, comes back; false: no memory

// For system calls: true if the current process may read (write) [addr, addr + len).
// Faults the pages in first, so the kernel can then access them directly; they stay in memory until the thread's next
// system call (M65).
bool user_readable(uint64_t addr, uint64_t len);
bool user_writable(uint64_t addr, uint64_t len);

// mmap: anonymous memory (file and shared NULL), file from offset (page aligned; the caller checked
// the access mode: its page cache pages, private copy-on-write or MAP_SHARED), or with MAP_SHARED
// the physical pages in shared (at least len bytes of them; mapped at once, PTE_SHARED). Returns
// the address or -errno.
// file_writable: the fd was open for writing (a shared writable mapping needs it)
int64_t uspace_mmap(struct uspace *us, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags,
                    struct vnode *file, uint64_t offset, bool file_writable, const uint64_t *shared);
int64_t uspace_munmap(struct uspace *us, uint64_t addr, uint64_t len);
// what was written to MAP_SHARED mappings of files goes to the files now
int64_t uspace_discard(struct uspace *us, uint64_t addr, uint64_t len); // madvise(MADV_DONTNEED): private pages go, and read as new ones do
int64_t uspace_msync(struct uspace *us, uint64_t addr, uint64_t len);
// unmaps the whole area that starts at addr (shmdt); -EINVAL if none starts there
int64_t uspace_unmap_area(struct uspace *us, uint64_t addr);
// changes the protection of mapped pages in the current address space; -ENOMEM if any page isn't mapped
int64_t uspace_mprotect(struct uspace *us, uint64_t addr, uint64_t len, uint64_t prot);
// mlock, munlock (on false): brings the range in and keeps it out of swap, at most limit bytes of the process at once;
// -ENOMEM if a page isn't mapped or can't be had, or the limit is passed. A child of fork starts with nothing locked.
int64_t uspace_mlock(struct uspace *us, uint64_t addr, uint64_t len, bool on, uint64_t limit);
int64_t uspace_mlockall(struct uspace *us, uint64_t flags, uint64_t limit); // MCL_CURRENT 1, MCL_FUTURE 2; 0: munlockall
// the highest free range of len bytes (page aligned) in the mmap area, or 0
uint64_t uspace_find_gap(struct uspace *us, uint64_t len);
uint64_t uspace_brk(struct uspace *us, uint64_t addr); // returns the (new) break
