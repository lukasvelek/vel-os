#include "fs/vfs.h"

// Set once at boot, before other cpus look up paths, so it needs no lock.
// Each filesystem locks its own state.
static struct vnode *root;

void vfs_mount_root(struct vnode *node)
{
    root = node;
}

// shortcut: no ".." and no mount points besides "/"; add them with chdir and a cwd (needed by the mlibc port, M12) and /dev (M13)
struct vnode *vfs_lookup(const char *path)
{
    if (root == NULL || path[0] != '/')
        return NULL;

    struct vnode *node = root;

    while (*path)
    {
        while (*path == '/')
            path++;

        size_t len = 0;
        while (path[len] && path[len] != '/')
            len++;

        if (len == 0 || (len == 1 && path[0] == '.'))
        {
            path += len;
            continue;
        }

        if (node->type != VFS_DIR || node->ops->lookup == NULL)
            return NULL;

        node = node->ops->lookup(node, path, len);
        if (node == NULL)
            return NULL;

        path += len;
    }

    return node;
}

int64_t vfs_read(struct vnode *node, uint64_t offset, void *buf, uint64_t len)
{
    if (node->type != VFS_FILE || node->ops->read == NULL)
        return -1;

    return node->ops->read(node, offset, buf, len);
}

int vfs_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out)
{
    if (dir->type != VFS_DIR || dir->ops->readdir == NULL)
        return -1;

    return dir->ops->readdir(dir, index, out);
}
