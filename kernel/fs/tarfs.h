#pragma once
#include <stdint.h>
#include "fs/vfs.h"

// Builds a read-only directory tree over a USTAR archive in memory (the initrd).
// File contents are not copied: the archive must stay mapped. Returns the root directory.
struct vnode *tarfs_mount(const void *archive, uint64_t size);
