#pragma once
#include <stdint.h>
#include "fs/vfs.h"
#include "fs/file.h"

// /dev: null, zero, tty (the console), fb0 (the boot framebuffer's bytes; while it is open the
// console doesn't draw), fbinfo (its width, height, pitch and bpp) and input (key and mouse
// events, input.h).

struct vnode *devfs_init(void *fb, uint32_t width, uint32_t height, uint32_t pitch, uint32_t bpp); // the /dev directory, to mount
struct file *devfs_open(struct vnode *dev);           // dev: a VFS_DEV node from devfs
uint32_t devfs_stat_type(struct vnode *dev);          // SYS_STAT_TTY or SYS_STAT_CHR
