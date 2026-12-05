#pragma once
#include <stdint.h>
#include "fs/file.h"

#define SHM_MAX (64ULL << 20)

// SYS_SHM: an open file of size bytes (rounded up to pages) of zeroed memory that every
// mmap(MAP_SHARED) of it shares, across fork and exec. NULL and -errno in *err on failure.
struct file *shm_create(uint64_t size, int64_t *err);
const uint64_t *shm_pages(struct file *f, uint64_t *npages); // f: from shm_create
