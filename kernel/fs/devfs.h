#pragma once
#include <stdint.h>
#include "fs/vfs.h"
#include "fs/file.h"

// /dev: null, zero, tty (the console), fb0 (the boot framebuffer's bytes) and mouse (USB mice).

struct vnode *devfs_init(void *fb, uint64_t fb_size); // the /dev directory, to mount
struct file *devfs_open(struct vnode *dev);           // dev: a VFS_DEV node from devfs
uint32_t devfs_stat_type(struct vnode *dev);          // SYS_STAT_TTY or SYS_STAT_CHR
