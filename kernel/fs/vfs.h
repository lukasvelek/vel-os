#pragma once
#include <stdint.h>
#include <stddef.h>

#define VFS_FILE 1
#define VFS_DIR  2
#define VFS_DEV  3 // a device in devfs; open it with devfs_open

#define VFS_NAME_MAX 255

struct vnode;

struct vfs_dirent {
    char name[VFS_NAME_MAX + 1];
    uint32_t type;
};

// What a filesystem implements. Unused entries may be NULL (e.g. read on a directory).
struct vnode_ops {
    // bytes read, 0 at or past the end, -1 on error
    int64_t (*read)(struct vnode *node, uint64_t offset, void *buf, uint64_t len);
    // child called name[0..len) of dir, or NULL
    struct vnode *(*lookup)(struct vnode *dir, const char *name, size_t len);
    // fills out with the index-th entry of dir; 0 on success, -1 past the last entry
    int (*readdir)(struct vnode *dir, uint64_t index, struct vfs_dirent *out);
    // the whole file, already in memory (the initrd); NULL when it has to be read
    const void *(*data)(struct vnode *node);
};

// shortcut: vnodes are never freed (fine for the in-memory initrd); add refcounts with ext2 (M15)
struct vnode {
    uint32_t type;
    uint64_t size;
    const struct vnode_ops *ops;
};

void vfs_mount_root(struct vnode *root);
void vfs_mount(const char *path, struct vnode *root); // boot only, after vfs_mount_root; path must be a directory

// absolute path ("/bin/hello"); NULL if it does not exist
struct vnode *vfs_lookup(const char *path);
int64_t vfs_read(struct vnode *node, uint64_t offset, void *buf, uint64_t len);
int vfs_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out);
