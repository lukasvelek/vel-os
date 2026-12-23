#pragma once
#include <stdint.h>
#include "fs/vfs.h"
#include "fs/file.h"

// /dev: null, zero, tty (the caller's controlling terminal, else the console), ptmx and pts/N
// (ptys, pty.h), fb0 (the boot framebuffer's bytes; while it is open the
// console doesn't draw), fbinfo (its width, height, pitch and bpp), input (key and mouse
// events, input.h) and dsp (sound, audio.h; ENXIO without a sound card).

struct vnode *devfs_init(void *fb, uint32_t width, uint32_t height, uint32_t pitch, uint32_t bpp); // the /dev directory, to mount
// dev: a VFS_DEV node from devfs; flags: open(2)'s. NULL and -errno in *err if it can't be opened
struct file *devfs_open(struct vnode *dev, uint64_t flags, int64_t *err);
int64_t devfs_disk_io(struct file *f, uint64_t offset, void *buf, uint64_t len, bool write); // pread and pwrite on a disk
uint32_t devfs_stat_type(struct vnode *dev);          // SYS_STAT_TTY or SYS_STAT_CHR
