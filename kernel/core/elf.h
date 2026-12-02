#pragma once
#include <stdint.h>
#include <stddef.h>

struct uspace;

// Maps the PT_LOAD segments of a static x86_64 ELF executable into the address space pml4,
// below limit, and adds them to us. 0 with *entry and *end (the page after the last segment)
// set; -ENOEXEC if the file is not one we can run, -ENOMEM if memory ran out. On failure
// some pages may already be mapped: the caller frees the whole address space and us.
int elf_load(uint64_t pml4, const void *image, size_t size, uint64_t limit, struct uspace *us,
             uint64_t *entry, uint64_t *end);
