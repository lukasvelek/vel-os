#pragma once
#include "fs/vfs.h"
#include "drivers/block.h"

// FAT32 on a block device (the ESP): files and directories, read and write, long file names.
// Returns the root directory to mount, or NULL if dev holds no FAT32. Needs the scheduler.
struct vnode *fat_mount(struct block_dev *dev);
