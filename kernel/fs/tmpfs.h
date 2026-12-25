#pragma once
#include <stdint.h>
#include "fs/vfs.h"

// tmpfs (M45c): an empty filesystem in memory; its root directory gets permission bits mode
struct vnode *tmpfs_new(uint32_t mode);
uint64_t tmpfs_pages(void); // what the files of every tmpfs hold
// fcntl's F_ADD_SEALS on such a file, for good (add 0: F_GET_SEALS): the seals it has now, or -errno
#define SEAL_SEAL   1 // no more seals
#define SEAL_SHRINK 2
#define SEAL_GROW   4
#define SEAL_WRITE  8 // -EBUSY while someone has it mapped for writing
int64_t tmpfs_seal(struct vnode *v, uint32_t add);
struct vnode *tmpfs_file(uint32_t uid, uint32_t gid); // an empty file without a name (memfd_create, M50c); gone at the last vfs_put
