#include "fs/vfs.h"
#include "core/kprintf.h"
#include "core/syscall.h"
#include "lib/string.h"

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
    struct vnode *on = vfs_lookup(path); // its reference keeps it (and so the mount) in place
    if (on == NULL || on->type != VFS_DIR || mount_count == MOUNTS_MAX)
        panic("vfs: cannot mount on %s", path);
    mounts[mount_count].on = on;
    mounts[mount_count].root = fs_root;
    mount_count++;
}

void vfs_unmount_all(void)
{
    for (int i = mount_count - 1; i >= 0; i--)
        if (mounts[i].root->ops->unmount != NULL)
            mounts[i].root->ops->unmount(mounts[i].root);
    if (root != NULL && root->ops->unmount != NULL)
        root->ops->unmount(root);
}

void vfs_ref(struct vnode *node)
{
    __atomic_fetch_add(&node->refs, 1, __ATOMIC_RELAXED);
}

void vfs_put(struct vnode *node)
{
    if (node->ops->put != NULL)
        node->ops->put(node);
}

static bool is_mount_point(struct vnode *node)
{
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].on == node)
            return true;
    return false;
}

// what a lookup sees at node: the root of whatever is mounted there, or node itself.
// Takes over node's reference.
static struct vnode *covering(struct vnode *node)
{
    for (int i = 0; i < mount_count; i++)
    {
        if (mounts[i].on == node)
        {
            vfs_put(node); // not the last reference: the mount holds one
            vfs_ref(mounts[i].root);
            return mounts[i].root;
        }
    }
    return node;
}

// shortcut: ".." is whatever the filesystem says, so it does not climb out of a mount; fine
// without a working directory, fix with chdir
struct vnode *vfs_lookup(const char *path)
{
    if (root == NULL || path[0] != '/')
        return NULL;

    struct vnode *node = root;
    vfs_ref(node);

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
        {
            vfs_put(node);
            return NULL;
        }

        struct vnode *next = node->ops->lookup(node, path, len);
        vfs_put(node);
        if (next == NULL)
            return NULL;
        node = covering(next);

        path += len;
    }

    return node;
}

// The directory that holds path's last component, with a reference, and that component in
// *name / *len. -ENOENT, -ENOTDIR, or -EINVAL for "/", "." and "..".
static int lookup_parent(const char *path, struct vnode **dir, const char **name, size_t *len)
{
    size_t end = strlen(path);
    while (end > 1 && path[end - 1] == '/')
        end--; // "a/b/" names b
    size_t start = end;
    while (start > 0 && path[start - 1] != '/')
        start--;

    *name = path + start;
    *len = end - start;
    if (path[0] != '/' || *len == 0 || (*len == 1 && (*name)[0] == '.')
        || (*len == 2 && (*name)[0] == '.' && (*name)[1] == '.'))
        return -EINVAL;
    if (*len > VFS_NAME_MAX)
        return -ENAMETOOLONG;

    char parent[VFS_PATH_MAX];
    if (start >= sizeof(parent))
        return -ENAMETOOLONG;
    memcpy(parent, path, start);
    parent[start] = '\0';

    *dir = vfs_lookup(parent);
    if (*dir == NULL)
        return -ENOENT;
    if ((*dir)->type != VFS_DIR)
    {
        vfs_put(*dir);
        return -ENOTDIR;
    }
    return 0;
}

int vfs_create(const char *path, uint32_t type, struct vnode **out)
{
    struct vnode *dir, *node;
    const char *name;
    size_t len;

    int err = lookup_parent(path, &dir, &name, &len);
    if (err == -EINVAL)
        return -EEXIST; // "/" and "." always exist
    if (err < 0)
        return err;

    err = dir->ops->create != NULL ? dir->ops->create(dir, name, len, type, &node) : -EROFS;
    vfs_put(dir);
    if (err < 0)
        return err;
    if (out != NULL)
        *out = node;
    else
        vfs_put(node);
    return 0;
}

int vfs_unlink(const char *path, bool dir_wanted)
{
    struct vnode *dir;
    const char *name;
    size_t len;

    int err = lookup_parent(path, &dir, &name, &len);
    if (err == -EINVAL)
        return dir_wanted ? -EBUSY : -EISDIR; // "/", "." or ".."
    if (err < 0)
        return err;

    struct vnode *node = dir->ops->lookup(dir, name, len);
    if (node == NULL)
        err = -ENOENT;
    else if (is_mount_point(node))
        err = -EBUSY;
    else
        err = dir->ops->unlink != NULL ? dir->ops->unlink(dir, name, len, dir_wanted) : -EROFS;

    if (node != NULL)
        vfs_put(node);
    vfs_put(dir);
    return err;
}

int64_t vfs_read(struct vnode *node, uint64_t offset, void *buf, uint64_t len)
{
    if (node->type == VFS_DIR)
        return -EISDIR;
    if (node->type != VFS_FILE || node->ops->read == NULL)
        return -EINVAL;

    return node->ops->read(node, offset, buf, len);
}

int64_t vfs_write(struct vnode *node, uint64_t offset, const void *buf, uint64_t len)
{
    if (node->type == VFS_DIR)
        return -EISDIR;
    if (node->type != VFS_FILE)
        return -EINVAL;
    if (node->ops->write == NULL)
        return -EROFS;
    if (offset + len < offset)
        return -EFBIG;

    return node->ops->write(node, offset, buf, len);
}

int vfs_truncate(struct vnode *node, uint64_t size)
{
    if (node->type == VFS_DIR)
        return -EISDIR;
    if (node->type != VFS_FILE)
        return -EINVAL;
    return node->ops->truncate != NULL ? node->ops->truncate(node, size) : -EROFS;
}

int vfs_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out)
{
    if (dir->type != VFS_DIR || dir->ops->readdir == NULL)
        return -1;

    return dir->ops->readdir(dir, index, out);
}
