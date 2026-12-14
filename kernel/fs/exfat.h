#pragma once
#include "fs/vfs.h"
#include "drivers/block.h"

// exFAT on a block device (USB sticks, SD cards): files and directories, read and write.
// Returns the root directory to mount, or NULL if dev holds no exFAT. Needs the scheduler.
struct vnode *exfat_mount(struct block_dev *dev);
