#pragma once
#include <stdint.h>
#include "fs/vfs.h"

// An open file: what a file descriptor points at. Shared by fds after dup2 and fork.
struct file;

struct file_ops {
    // buf is a user pointer the caller already checked. -errno on failure.
    int64_t (*read)(struct file *f, void *buf, uint64_t len);
    int64_t (*write)(struct file *f, const void *buf, uint64_t len);
    void (*close)(struct file *f); // the last reference is gone; may be NULL
};

struct file {
    uint32_t refs;
    uint32_t type;      // SYS_STAT_* (syscall.h), for fstat
    const struct file_ops *ops;
    struct vnode *vnode; // for files and directories
    // shortcut: not locked; two processes using one shared file at once may read the same
    // bytes. Lock it when reads can sleep (ext2, M15).
    uint64_t offset;    // read position; the entry index for directories
    void *priv;         // the pipe, for pipe ends
};

struct file *file_alloc(const struct file_ops *ops, uint32_t type);
void file_ref(struct file *f);
void file_unref(struct file *f); // closes it when the last reference goes

struct file *file_open(const char *path, uint64_t flags, int64_t *err); // NULL and -errno in *err on failure
struct file *console_open(void);  // the keyboard (through the tty) and the screen
