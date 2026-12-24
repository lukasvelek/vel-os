#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

struct uspace;
struct vnode;

// How much of the start of a file elf_check and elf_load get (head): the program headers and the
// PT_INTERP path must lie in it.
#define ELF_HEAD_MAX (64 * 1024)

struct elf_info {
    uint64_t entry;       // the entry point, load bias added
    uint64_t end;         // the page after the last segment
    uint64_t phentsize;
    uint64_t phdr, phnum; // the program headers in user memory (AT_PHDR); phdr 0 if no segment holds them
};

bool elf_is_32bit(const void *head); // of a file elf_check accepts

// Checks that the file (size bytes, starting with head) is an x86_64 or i386 executable (ET_EXEC) or
// position-independent one (ET_DYN: PIE or ld.so) we can load. 0 with *span (ET_DYN: bytes from its
// address 0 to the end of its last segment; ET_EXEC: 0) and *interp (its PT_INTERP path, a string
// inside head, or NULL), or -ENOEXEC.
int elf_check(const void *head, size_t head_len, uint64_t size, uint64_t *span, const char **interp);

// Whether the program (checked by elf_check, which gave interp) makes Linux's system calls (M50a): its ld.so is glibc's or
// musl's, or, linked statically, it says so (a GNU ABI note or OS ABI).
// shortcut: a static program that says nothing (Go's) counts as Linux's only under /compat/linux
bool elf_is_linux(const void *head, size_t head_len, const char *interp);

// Reads the PT_LOAD segments of file (which starts with head) into the address space pml4, an ET_DYN
// file at base (ignored for ET_EXEC), below limit, and adds them to us. 0 with info set; -ENOEXEC if
// the file is not one we can run, -ENOMEM if memory ran out, -EIO. On failure some pages may already
// be mapped: the caller frees the whole address space and us.
int elf_load(uint64_t pml4, struct vnode *file, const void *head, size_t head_len, uint64_t base, uint64_t limit,
             struct uspace *us, struct elf_info *info);
