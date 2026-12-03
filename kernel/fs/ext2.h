#pragma once
#include "fs/vfs.h"
#include "drivers/block.h"

// ext2 (revisions 0 and 1) on a block device: files and directories, read and write.
// Returns the root directory to mount, or NULL if dev holds no ext2 we can use (the reason
// is printed only when it looks like ext2). Needs the scheduler (it sleeps on disk I/O).
struct vnode *ext2_mount(struct block_dev *dev);
