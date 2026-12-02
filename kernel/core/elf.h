#pragma once
#include <stdint.h>
#include <stddef.h>

// Maps the PT_LOAD segments of a static x86_64 ELF executable into the address space pml4,
// below limit. 0 and *entry set on success; -1 if the file is not one we can run. On failure
// some pages may already be mapped: the caller frees the whole address space.
int elf_load(uint64_t pml4, const void *image, size_t size, uint64_t limit, uint64_t *entry);
