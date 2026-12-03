#include "fs/vfs.h"
#include "core/kprintf.h"

// Set once at boot, before other cpus look up paths, so they need no lock.
// Each filesystem locks its own state.
static struct vnode *root;

#define MOUNTS_MAX 8
static struct { struct vnode *on, *root; } mounts[MOUNTS_MAX];
static int mount_count;

void vfs_mount_root(struct vnode *node)
{
    root = node;
}

void vfs_mount(const char *path, struct vnode *fs_root)
{
    struct vnode *on = vfs_lookup(path);
    if (on == NULL || on->type != VFS_DIR || mount_count == MOUNTS_MAX)
        panic("vfs: cannot mount on %s", path);
    mounts[mount_count].on = on;
    mounts[mount_count].root = fs_root;
    mount_count++;
}

// what a lookup sees at node: the root of whatever is mounted there, or node itself
static struct vnode *covering(struct vnode *node)
{
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].on == node)
            return mounts[i].root;
    return node;
}

// shortcut: no ".." and no current directory; add them with chdir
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
        node = covering(node);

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
