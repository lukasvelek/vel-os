#include "fs/vfs.h"
#include "core/kprintf.h"
#include "core/process.h"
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

uint32_t vfs_new_dev(void)
{
    static uint32_t next = 1;
    return __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED);
}

bool vfs_permitted_as(struct vnode *node, uint32_t want, uint32_t uid, uint32_t gid)
{
    if (uid == 0) // root may do anything but run a file that nobody may run
        return !(want & VFS_X) || node->type == VFS_DIR || (node->mode & 0111);

    // shortcut: no supplementary groups, a user is only in their own group; add setgroups when /etc/group needs it
    uint32_t bits = uid == node->uid ? node->mode >> 6 : gid == node->gid ? node->mode >> 3 : node->mode;
    return (bits & want) == want;
}

bool vfs_permitted(struct vnode *node, uint32_t want)
{
    const struct cred *c = current_cred();
    return vfs_permitted_as(node, want, c->euid, c->egid);
}

int vfs_abspath(const char *cwd, const char *path, char out[VFS_PATH_MAX])
{
    if (path[0] == '\0')
        return -ENOENT;

    size_t n = 0; // out[0..n) is canonical: "" stands for "/"
    for (int part = path[0] == '/' ? 1 : 0; part < 2; part++)
    {
        const char *p = part == 0 ? cwd : path;
        while (*p)
        {
            while (*p == '/')
                p++;
            size_t len = 0;
            while (p[len] && p[len] != '/')
                len++;

            if (len == 2 && p[0] == '.' && p[1] == '.')
                while (n > 0 && out[--n] != '/') // drop the last name; "/.." is "/"
                    ;
            else if (len > 0 && !(len == 1 && p[0] == '.'))
            {
                if (n + 1 + len >= VFS_PATH_MAX)
                    return -ENAMETOOLONG;
                out[n++] = '/';
                memcpy(out + n, p, len);
                n += len;
            }
            p += len;
        }
    }
    if (n == 0)
        out[n++] = '/';
    out[n] = '\0';
    return 0;
}

// Paths are canonical (vfs_abspath), so ".." never reaches a filesystem.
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

        // shortcut: a directory we may not search reads as missing (ENOENT, not EACCES); return the error if a program needs it
        if (node->type != VFS_DIR || node->ops->lookup == NULL || !vfs_permitted(node, VFS_X))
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

// may the current process remove (or replace) node from dir? 0 or -errno
static int may_remove(struct vnode *dir, struct vnode *node)
{
    const struct cred *c = current_cred();
    if (!vfs_permitted(dir, VFS_W | VFS_X))
        return -EACCES;
    if ((dir->mode & VFS_STICKY) && c->euid != 0 && c->euid != node->uid && c->euid != dir->uid)
        return -EPERM; // sticky directory: only the file's owner (or the directory's) may remove it
    return is_mount_point(node) ? -EBUSY : 0;
}

int vfs_create(const char *path, uint32_t type, uint32_t mode, struct vnode **out)
{
    struct vnode *dir, *node;
    const char *name;
    size_t len;

    int err = lookup_parent(path, &dir, &name, &len);
    if (err == -EINVAL)
        return -EEXIST; // "/" and "." always exist
    if (err < 0)
        return err;

    const struct cred *c = current_cred();
    if (!vfs_permitted(dir, VFS_W | VFS_X))
        err = -EACCES;
    else if (dir->ops->create == NULL)
        err = -EROFS;
    else
        err = dir->ops->create(dir, name, len, type, mode & 07777, c->euid, c->egid, &node);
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
    else if ((err = may_remove(dir, node)) < 0)
        ;
    else
        err = dir->ops->unlink != NULL ? dir->ops->unlink(dir, name, len, dir_wanted) : -EROFS;

    if (node != NULL)
        vfs_put(node);
    vfs_put(dir);
    return err;
}

int vfs_rename(const char *old_path, const char *new_path)
{
    struct vnode *odir, *ndir, *node = NULL, *target = NULL;
    const char *oname, *nname;
    size_t olen, nlen;

    int err = lookup_parent(old_path, &odir, &oname, &olen);
    if (err < 0)
        return err == -EINVAL ? -EBUSY : err; // "/"
    err = lookup_parent(new_path, &ndir, &nname, &nlen);
    if (err < 0)
    {
        vfs_put(odir);
        return err == -EINVAL ? -EBUSY : err;
    }

    size_t old_len = strlen(old_path);
    node = odir->ops->lookup(odir, oname, olen);
    if (node != NULL)
        target = ndir->ops->lookup(ndir, nname, nlen);

    if (node == NULL)
        err = -ENOENT;
    else if (target == node)
        err = 0; // the same file: nothing to do (POSIX)
    else if ((err = may_remove(odir, node)) < 0 || (target != NULL && (err = may_remove(ndir, target)) < 0))
        ;
    else if (!vfs_permitted(ndir, VFS_W | VFS_X))
        err = -EACCES;
    else if (odir->dev != ndir->dev)
        err = -EXDEV;
    else if (target != NULL && node->type == VFS_DIR && target->type != VFS_DIR)
        err = -ENOTDIR;
    else if (target != NULL && node->type != VFS_DIR && target->type == VFS_DIR)
        err = -EISDIR;
    else if (node->type == VFS_DIR && strncmp(new_path, old_path, old_len) == 0 && new_path[old_len] == '/')
        err = -EINVAL; // into itself
    else
        err = odir->ops->rename != NULL ? odir->ops->rename(odir, oname, olen, ndir, nname, nlen) : -EPERM;

    if (target != NULL)
        vfs_put(target);
    if (node != NULL)
        vfs_put(node);
    vfs_put(ndir);
    vfs_put(odir);
    return err;
}

int vfs_chmod(const char *path, uint32_t mode)
{
    struct vnode *v = vfs_lookup(path);
    if (v == NULL)
        return -ENOENT;

    uint32_t euid = current_cred()->euid;
    int err = (euid != 0 && euid != v->uid) || v->ops->setattr == NULL ? -EPERM
            : v->ops->setattr(v, mode & 07777, v->uid, v->gid);
    vfs_put(v);
    return err;
}

int vfs_chown(const char *path, uint32_t uid, uint32_t gid)
{
    struct vnode *v = vfs_lookup(path);
    if (v == NULL)
        return -ENOENT;

    // as on Linux, a new owner drops setuid and setgid: they were granted by the old one
    uint32_t mode = v->type == VFS_DIR ? v->mode : v->mode & ~(uint32_t)(VFS_SETUID | VFS_SETGID);
    int err = current_cred()->euid != 0 || v->ops->setattr == NULL ? -EPERM
            : v->ops->setattr(v, mode, uid != UINT32_MAX ? uid : v->uid, gid != UINT32_MAX ? gid : v->gid);
    vfs_put(v);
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
