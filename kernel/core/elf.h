#pragma once
#include <stdint.h>
#include <stddef.h>

struct uspace;

struct elf_info {
    uint64_t entry;       // the entry point, load bias added
    uint64_t end;         // the page after the last segment
    uint64_t phdr, phnum; // the program headers in user memory (AT_PHDR); phdr 0 if no segment holds them
};

// Checks that image is an x86_64 executable (ET_EXEC) or position-independent one (ET_DYN: PIE or
// ld.so) we can load. 0 with *span (ET_DYN: bytes from its address 0 to the end of its last
// segment; ET_EXEC: 0) and *interp (its PT_INTERP path, a string inside image, or NULL), or -ENOEXEC.
int elf_check(const void *image, size_t size, uint64_t *span, const char **interp);

// Maps the PT_LOAD segments of image into the address space pml4, an ET_DYN file at base (ignored
// for ET_EXEC), below limit, and adds them to us. 0 with info set; -ENOEXEC if the file is not one
// we can run, -ENOMEM if memory ran out. On failure some pages may already be mapped: the caller
// frees the whole address space and us.
int elf_load(uint64_t pml4, const void *image, size_t size, uint64_t base, uint64_t limit, struct uspace *us,
             struct elf_info *info);
