#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "fs/file.h"
#include "fs/vfs.h"

// FUSE (M58a): a filesystem that a program implements. It opens /dev/fuse, mounts it (SYS_FUSE_MOUNT; Linux programs: mount
// with type "fuse"), then reads requests and writes answers there, as on Linux (protocol 7.31).
struct file *fuse_open(void);          // /dev/fuse
bool is_fuse(struct file *f);
// f's filesystem on the directory path. type: "fuse" or "fuse.NAME"; flags: SYS_FUSE_*. A user may mount on their own
// directories, and nobody else sees into it then
int fuse_mount(struct file *f, const char *path, const char *type, uint32_t flags);
bool fuse_mine(const struct vnode *root); // mounted by the current user
bool fuse_trusts(const struct vnode *v); // the program behind it decides who may do what, not the mode bits
struct mutex *fuse_write_lock(struct vnode *v); // NULL: not in a FUSE filesystem
