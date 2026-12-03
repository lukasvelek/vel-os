#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define VFS_FILE 1
#define VFS_DIR  2
#define VFS_DEV  3 // a device in devfs; open it with devfs_open

#define VFS_NAME_MAX 255
#define VFS_PATH_MAX 256 // with the NUL; what the syscalls copy in

struct vnode;

struct vfs_dirent {
    char name[VFS_NAME_MAX + 1];
    uint32_t type;
};

// What a filesystem implements. A NULL entry means "not supported": a read-only filesystem
// leaves the write half NULL and the VFS returns -EROFS. Errors are -errno.
struct vnode_ops {
    // bytes read, 0 at or past the end
    int64_t (*read)(struct vnode *node, uint64_t offset, void *buf, uint64_t len);
    // bytes written; writing past the end grows the file (a gap reads as zeros)
    int64_t (*write)(struct vnode *node, uint64_t offset, const void *buf, uint64_t len);
    int (*truncate)(struct vnode *node, uint64_t size);
    // child called name[0..len) of dir, with a reference; NULL if there is none
    struct vnode *(*lookup)(struct vnode *dir, const char *name, size_t len);
    // fills out with the index-th entry of dir ("." and ".." are not listed); -1 past the last
    int (*readdir)(struct vnode *dir, uint64_t index, struct vfs_dirent *out);
    // makes an empty file or directory (type) called name[0..len) in dir; *out gets it with a
    // reference. -EEXIST if the name is taken
    int (*create)(struct vnode *dir, const char *name, size_t len, uint32_t type, struct vnode **out);
    // removes name[0..len) from dir: a file (-EISDIR for a directory), or with is_dir an
    // empty directory (-ENOTDIR, -ENOTEMPTY). An open file lives on until its last put
    int (*unlink)(struct vnode *dir, const char *name, size_t len, bool is_dir);
    // drops a reference from lookup or create; NULL: the vnodes live forever (devfs)
    void (*put)(struct vnode *node);
    // on a mounted root at shutdown: marks the filesystem clean; it is read-only afterwards
    void (*unmount)(struct vnode *root);
};

struct vnode {
    uint32_t type;
    uint64_t size;  // bytes; kept up to date by the filesystem
    uint32_t refs;  // for the filesystem's put (atomic)
    const struct vnode_ops *ops;
};

// Boot only, before other cpus look up paths. The mounted roots keep a reference forever.
void vfs_mount_root(struct vnode *root);
void vfs_mount(const char *path, struct vnode *root); // path must be a directory
void vfs_unmount_all(void); // shutdown: every mounted filesystem, then the root

// Absolute paths ("/bin/hello"). Every vnode returned has a reference: vfs_put it when done.
struct vnode *vfs_lookup(const char *path); // NULL if it does not exist
void vfs_ref(struct vnode *node);
void vfs_put(struct vnode *node);
int vfs_create(const char *path, uint32_t type, struct vnode **out); // out may be NULL
int vfs_unlink(const char *path, bool dir); // dir: rmdir, otherwise unlink

int64_t vfs_read(struct vnode *node, uint64_t offset, void *buf, uint64_t len);
int64_t vfs_write(struct vnode *node, uint64_t offset, const void *buf, uint64_t len);
int vfs_truncate(struct vnode *node, uint64_t size);
int vfs_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out);
