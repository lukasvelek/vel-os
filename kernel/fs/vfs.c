#include "fs/vfs.h"
#include "fs/inotify.h"
#include "fs/pcache.h"
#include "fs/ext2.h"
#include "fs/fuse.h"
#include "fs/fat.h"
#include "fs/exfat.h"
#include "fs/overlay.h"
#include "core/spinlock.h"
#include "mm/heap.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "drivers/block.h"
#include "drivers/mirror.h"
#include "drivers/rtc.h"

// The root is set once at boot, before other cpus look up paths, so it needs no lock.
// Each filesystem locks its own state.
static struct vnode *root;

#define MOUNTS_MAX 128 // a container takes about eight
static struct mount { struct vnode *on, *root; const char *path, *source, *type; } mounts[MOUNTS_MAX];
static int mount_count;
static spinlock_t mounts_lock = SPINLOCK_INIT; // both (M59a: disks are mounted and unmounted while running)
static struct mutex mounting = MUTEX_INIT;     // one mount or unmount at a time
static const char *root_source, *root_type;

void vfs_mount_root(struct vnode *node, const char *source, const char *type)
{
    root = node;
    root_source = source;
    root_type = type;
}

static bool mount_add(struct vnode *on, struct vnode *fs_root, const char *path, const char *source, const char *type)
{
    uint64_t flags = spin_lock_irqsave(&mounts_lock);
    bool ok = mount_count < MOUNTS_MAX;
    if (ok)
        mounts[mount_count++] = (struct mount){ on, fs_root, path, source, type };
    spin_unlock_irqrestore(&mounts_lock, flags);
    return ok;
}

static bool is_mount_root(struct vnode *node)
{
    uint64_t flags = spin_lock_irqsave(&mounts_lock);
    bool found = node == root;
    for (int i = 0; i < mount_count && !found; i++)
        found = mounts[i].root == node;
    spin_unlock_irqrestore(&mounts_lock, flags);
    return found;
}

void vfs_mount(const char *path, struct vnode *fs_root, const char *source, const char *type)
{
    struct vnode *on = vfs_lookup(path); // its reference keeps it (and so the mount) in place
    if (on == NULL || on->type != VFS_DIR || !mount_add(on, fs_root, path, source, type))
        panic("vfs: cannot mount on %s", path);
}

int vfs_mount_dev(const char *source, const char *path)
{
    const char *name = strncmp(source, "/dev/", 5) == 0 ? source + 5 : source;
    struct block_dev *d = block_find(name);
    if (d == NULL)
        return -ENODEV;
    mutex_lock(&mounting);
    struct vnode *on = vfs_lookup(path), *fs = NULL;
    int err = on == NULL ? -ENOENT : on->type != VFS_DIR ? -ENOTDIR : block_mounted(d) || is_mount_root(on) ? -EBUSY : 0;
    const char *type = "ext2";
    if (err == 0)
    {
        block_set_mounted(d, true); // from here on nobody writes to the device itself
        if ((fs = ext2_mount(d)) == NULL && (type = "vfat", fs = fat_mount(d)) == NULL && (type = "exfat", fs = exfat_mount(d)) == NULL)
            err = -EINVAL; // no filesystem we know
    }
    if (err == 0)
    {
        char *copy = kmalloc(strlen(path) + 1);
        memcpy(copy, path, strlen(path) + 1);
        if (!mount_add(on, fs, copy, d->name, type))
        {
            fs->ops->release(fs);
            kfree(copy);
            err = -ENOSPC;
        }
    }
    if (err < 0 && on != NULL)
        vfs_put(on);
    if (err < 0 && err != -EBUSY && on != NULL && on->type == VFS_DIR)
        block_set_mounted(d, false);
    mutex_unlock(&mounting);
    return err;
}

int vfs_umount(const char *path)
{
    mutex_lock(&mounting);
    int i = mount_count - 1; // only a holder of mounting changes the table
    while (i >= 0 && strcmp(mounts[i].path, path) != 0)
        i--;
    struct mount m = i >= 0 ? mounts[i] : (struct mount){ 0 };
    struct block_dev *d = i >= 0 ? block_find(m.source) : NULL;
    bool bind = i >= 0 && strcmp(m.type, "bind") == 0, overlay = i >= 0 && (strcmp(m.type, "overlay") == 0 || strncmp(m.type, "fuse", 4) == 0);
    // only disks, and what vfs_bind and vfs_overlay put there: /dev, /proc and the like stay. Out of the table first, so that no lookup enters it any more.
    // shortcut: for the moment until a busy one is back in the table, paths under it lead to the directory it covers
    int err = i < 0 ? -EINVAL : !bind && !overlay && (m.root->ops->release == NULL || d == NULL) ? -EBUSY : 0;
    uint64_t flags = spin_lock_irqsave(&mounts_lock);
    if (err == 0)
    {
        memmove(&mounts[i], &mounts[i + 1], (size_t)(mount_count - i - 1) * sizeof(mounts[0]));
        mount_count--;
    }
    spin_unlock_irqrestore(&mounts_lock, flags);
    if (err == 0 && bind)
        vfs_put(m.root); // files open under it stay open
    else if (err == 0 && !m.root->ops->release(m.root)) // files open in it, or a working directory
    {
        mount_add(m.on, m.root, m.path, m.source, m.type);
        err = -EBUSY;
    }
    if (err == 0)
    {
        vfs_put(m.on);
        if (!bind && !overlay)
        {
            block_sync();
            block_set_mounted(d, false);
        }
        else
            kfree((char *)m.path);
        // shortcut: a disk's m.path stays allocated: a mount made at boot has a constant there
    }
    mutex_unlock(&mounting);
    return err;
}

// node, whose reference is taken over, on path
static int mount_node(struct vnode *node, const char *path, const char *type)
{
    mutex_lock(&mounting);
    struct vnode *on = vfs_lookup(path);
    int err = on == NULL ? -ENOENT : (on->type == VFS_DIR) != (node->type == VFS_DIR) ? (on->type == VFS_DIR ? -EISDIR : -ENOTDIR) : on == node ? -EINVAL : 0;
    char *copy = err == 0 ? kmalloc(strlen(path) + 1) : NULL;
    if (err == 0)
        memcpy(copy, path, strlen(path) + 1);
    if (err == 0 && !mount_add(on, node, copy, type, type))
        err = -ENOSPC;
    if (err < 0)
    {
        kfree(copy);
        if (on != NULL)
            vfs_put(on);
    }
    mutex_unlock(&mounting);
    return err;
}

int vfs_bind(const char *source, const char *path)
{
    struct vnode *v = vfs_lookup(source);
    if (v == NULL)
        return -ENOENT;
    int err = mount_node(v, path, "bind");
    if (err < 0)
        vfs_put(v);
    return err;
}

int vfs_mount_fuse(struct vnode *fs, const char *path, const char *type)
{
    return mount_node(fs, path, type);
}

bool vfs_mount_mine(const char *path)
{
    bool mine = false;
    uint64_t flags = spin_lock_irqsave(&mounts_lock);
    for (int i = 0; i < mount_count; i++)
        mine |= strcmp(mounts[i].path, path) == 0 && fuse_mine(mounts[i].root);
    spin_unlock_irqrestore(&mounts_lock, flags);
    return mine;
}

int vfs_overlay(char *layers, const char *path, bool rdonly)
{
    // from the base up, each layer over all below it; only the last may be written to
    struct vnode *below = NULL;
    int err = 0;
    for (char *end = layers + strlen(layers); err == 0 && end != NULL;)
    {
        *end = '\0';
        char *colon = strrchr(layers, ':');
        struct vnode *v = vfs_lookup(colon != NULL ? colon + 1 : layers);
        if (v == NULL || v->type != VFS_DIR)
        {
            err = v == NULL ? -ENOENT : -ENOTDIR;
            if (v != NULL)
                vfs_put(v);
        }
        else
            below = below == NULL ? v : overlay_new(v, below, rdonly || colon != NULL);
        end = colon;
    }
    if (err == 0 && (below->ops->release == NULL || below->ops->real == NULL))
        err = -EINVAL; // one layer: there is nothing to lay it over
    if (err == 0)
        err = mount_node(below, path, "overlay");
    if (err < 0 && below != NULL && (below->ops->real == NULL || !below->ops->release(below)))
        vfs_put(below);
    return err;
}

size_t vfs_format_mounts(char *buf, size_t size)
{
    // as Linux's: source, mount point, type, options, and two fields fstab has (dump, fsck pass)
    const char *inside = thread_current_process() != NULL ? thread_current_process()->root : "";
    size_t len = strlen(inside);
    uint64_t flags = spin_lock_irqsave(&mounts_lock);
    size_t n = ksnprintf(buf, size, "%s / %s rw 0 0\n", len > 0 ? "overlay" : root_source, len > 0 ? "overlay" : root_type);
    for (int i = 0; i < mount_count; i++)
    {
        // a container sees what is mounted in its own tree
        const char *path = mounts[i].path;
        if (strncmp(path, inside, len) != 0 || (path[len] != '/' && path[len] != '\0' && len > 0))
            continue;
        if (path[len] != '\0') // its root is said above
            n += ksnprintf(buf + (n < size ? n : size), n < size ? size - n : 0, "%s %s %s rw 0 0\n", mounts[i].source, path + len, mounts[i].type);
    }
    spin_unlock_irqrestore(&mounts_lock, flags);
    return n;
}

void vfs_unmount_all(void)
{
    for (int i = mount_count - 1; i >= 0; i--)
        if (mounts[i].root->ops->unmount != NULL && strcmp(mounts[i].type, "bind") != 0)
            mounts[i].root->ops->unmount(mounts[i].root);
    if (root != NULL && root->ops->unmount != NULL)
        root->ops->unmount(root);
    block_sync(); // the block cache writes back (M26c): what the unmounts wrote, and all before
    mirror_settle();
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
    uint64_t flags = spin_lock_irqsave(&mounts_lock);
    bool found = false;
    for (int i = 0; i < mount_count && !found; i++)
        found = mounts[i].on == node;
    spin_unlock_irqrestore(&mounts_lock, flags);
    return found;
}

// what a lookup sees at node: the root of whatever is mounted there, or node itself.
// Takes over node's reference.
static struct vnode *covering(struct vnode *node)
{
    struct vnode *top = NULL;
    uint64_t flags = spin_lock_irqsave(&mounts_lock);
    for (int i = 0; i < mount_count && top == NULL; i++)
        if (mounts[i].on == node)
        {
            top = mounts[i].root;
            vfs_ref(top); // under the lock: vfs_umount sees it
        }
    spin_unlock_irqrestore(&mounts_lock, flags);
    if (top == NULL)
        return node;
    vfs_put(node);
    return top;
}

uint32_t vfs_new_dev(void)
{
    static uint32_t next = 1;
    return __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED);
}

bool vfs_permitted_as(struct vnode *node, uint32_t want, uint32_t uid, uint32_t gid)
{
    if (fuse_trusts(node)) // its program says no itself
        return !(want & VFS_X) || node->type == VFS_DIR || (node->mode & 0111);
    if (uid == 0) // root may do anything but run a file that nobody may run
        return !(want & VFS_X) || node->type == VFS_DIR || (node->mode & 0111);

    // the group bits count for the file's group as the gid asked about or one of the caller's supplementary groups
    bool group = gid == node->gid || cred_in_group(current_cred(), node->gid);
    uint32_t bits = uid == node->uid ? node->mode >> 6 : group ? node->mode >> 3 : node->mode;
    return (bits & want) == want;
}

bool vfs_permitted(struct vnode *node, uint32_t want)
{
    if ((want & VFS_W) && thread_current_process() != NULL && thread_current_process()->root_rdonly)
        return false; // M38b: a read-only root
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

#define LINKS_MAX 16 // symlinks followed in one lookup (ELOOP beyond, as missing)

// Paths are canonical (vfs_abspath), so ".." never reaches a filesystem. A symlink on the way
// (and at the end, with follow) makes a new path, the link's directory + its target + what was
// left, and the walk starts again from the root.
bool vfs_linux_shared(const char *path)
{
    static const char *const real[] = { "/proc", "/dev", "/sys", "/tmp", "/run", "/home", "/root", "/mnt", "/media" };
    for (size_t i = 0; i < sizeof(real) / sizeof(real[0]); i++)
    {
        size_t n = strlen(real[i]);
        if (strncmp(path, real[i], n) == 0 && (path[n] == '/' || path[n] == '\0'))
            return true;
    }
    return false;
}

// ---- directories closed to a process (M54c) ----

static struct mutex rules_lock = MUTEX_INIT; // adding; lookups read the counts, which only grow

struct pathrules *pathrules_copy(const struct pathrules *r)
{
    if (r == NULL)
        return NULL;
    struct pathrules *n = kmalloc(sizeof(*n));
    mutex_lock(&rules_lock);
    *n = *r;
    mutex_unlock(&rules_lock);
    for (uint32_t i = 0; i < n->nclosed; i++)
        vfs_ref(n->closed[i]);
    for (uint32_t i = 0; i < n->nopen; i++)
        vfs_ref(n->open[i]);
    return n;
}

void pathrules_free(struct pathrules *r)
{
    for (uint32_t i = 0; r != NULL && i < r->nclosed; i++)
        vfs_put(r->closed[i]);
    for (uint32_t i = 0; r != NULL && i < r->nopen; i++)
        vfs_put(r->open[i]);
    kfree(r);
}

static bool in_rules(struct vnode *const *list, uint32_t n, const struct vnode *v)
{
    for (uint32_t i = 0; i < n; i++)
        if (list[i] == v || (list[i]->ino == v->ino && list[i]->dev == v->dev && v->ino != 0))
            return true;
    return false;
}

int pathrules_add(struct pathrules *r, struct vnode *v)
{
    int err = 0;
    mutex_lock(&rules_lock);
    if (!in_rules(r->open, r->nopen, v))
    {
        if (r->nopen == PATHS_OPEN)
            err = -ENOSPC;
        else
        {
            vfs_ref(v);
            r->open[r->nopen] = v;
            __atomic_store_n(&r->nopen, r->nopen + 1, __ATOMIC_RELEASE);
        }
    }
    mutex_unlock(&rules_lock);
    return err;
}

// whether what is at v and below is closed, if what is above it is (shut); to a change, what may only be looked at is closed too,
// also where nothing above it is
static bool closed_at(const struct pathrules *r, const struct vnode *v, bool shut, bool change)
{
    uint32_t from = change ? r->nread : 0, n = __atomic_load_n(&r->nopen, __ATOMIC_ACQUIRE);
    return shut ? !in_rules(r->open + from, n - from, v) : in_rules(r->closed, r->nclosed, v) || (change && in_rules(r->open, from, v));
}

static struct vnode *lookup(const char *path, bool follow, bool change)
{
    if (root == NULL || path[0] != '/')
        return NULL;

    char *buf = NULL; // for following links: the new path, the link's directory, its target + the rest
    int links = 0;
    bool in_tree = false; // under LINUX_ROOT, or where it leads to
    const struct process *me = thread_current_process();
    const struct pathrules *rules = me != NULL ? me->paths : NULL;
    bool shut;
    // Links stay inside the process's root (chroot, M38b). jail: how much of path is that root, 0 for a path outside it, which
    // comes from the kernel or a directory opened before; an absolute link on such a one leads into the root
    const size_t root_len = me != NULL ? strlen(me->root) : 0;
    size_t jail = strncmp(path, root_len > 0 ? me->root : "", root_len) == 0 && (path[root_len] == '/' || path[root_len] == '\0') ? root_len : 0;
restart:;
    shut = false;
    const char *start = path;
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
            kfree(buf);
            return NULL;
        }

        struct vnode *next = node->ops->lookup(node, path, len);
        vfs_put(node);
        if (next == NULL)
            break;
        node = covering(next);
        if (rules != NULL)
            shut = closed_at(rules, node, shut, change);
        const char *name = path;
        path += len;

        while (*path == '/')
            path++;
        if (node->type == VFS_LINK && (follow || *path))
        {
            if (buf == NULL)
                buf = kmalloc(3 * VFS_PATH_MAX);
            char *next_path = buf, *dir = buf + VFS_PATH_MAX, *rest = buf + 2 * VFS_PATH_MAX;
            int64_t n = links < LINKS_MAX && node->ops->readlink != NULL
                      ? node->ops->readlink(node, rest, VFS_PATH_MAX - 1) : -1;
            vfs_put(node);
            node = NULL;
            size_t dlen = (size_t)(name - start), rlen = strlen(path);
            if (n <= 0 || (uint64_t)n + 1 + rlen + 1 > VFS_PATH_MAX)
                break;
            memmove(dir, start, dlen); // start may point into next_path, which is about to change
            dir[dlen] = '\0';
            rest[n] = '/';
            memmove(rest + n + 1, path, rlen + 1);
            // the root is reached through a link itself: what follows it stays below where that leads
            const bool to_root = jail > 0 && dlen + len <= jail;
            const size_t in_root = to_root && strcmp(start + jail, "/") != 0 ? strlen(start + jail) : 0;
            const size_t at = to_root ? 0 : jail;
            const size_t tree = sizeof(LINUX_ROOT) - 1;
            bool below = strncmp(dir + at, LINUX_ROOT "/", tree + 1) == 0;
            bool is_tree = dlen + len - at == tree && strncmp(start + at, LINUX_ROOT, tree) == 0; // the tree is elsewhere, on a disk of its own
            if (rest[0] != '/')
                in_tree |= below || is_tree;
            else if ((in_tree || below) && !vfs_linux_shared(rest) && strlen(rest) + tree < VFS_PATH_MAX)
            {
                memmove(rest + tree, rest, strlen(rest) + 1);
                memcpy(rest, LINUX_ROOT, tree);
                in_tree = false; // the path says it
            }
            else
                in_tree = is_tree;
            const bool into_root = jail == 0 && root_len > 0 && rest[0] == '/';
            if (vfs_abspath(dir + at, rest, next_path) < 0)
                break;
            const size_t total = strlen(next_path), add = into_root ? root_len : at;
            if (total + add >= VFS_PATH_MAX || (to_root && total <= in_root))
                break;
            memmove(next_path + add, next_path, total + 1);
            memcpy(next_path, into_root ? me->root : dir, add);
            jail = into_root ? root_len : to_root ? total - in_root : jail;
            path = next_path;
            links++;
            goto restart;
        }
    }
    if (*path != '\0')
        node = NULL; // the walk broke off: nothing found
    kfree(buf);
    if (shut && node != NULL) // on the way to something open it may be passed, but not found itself
    {
        vfs_put(node);
        node = NULL;
    }
    return node;
}

struct vnode *vfs_lookup(const char *path)
{
    return lookup(path, true, false);
}

struct vnode *vfs_lookup_link(const char *path)
{
    return lookup(path, false, false);
}

bool vfs_changeable(const char *path)
{
    if (thread_current_process() == NULL || thread_current_process()->paths == NULL)
        return true;
    struct vnode *v = lookup(path, true, true);
    if (v != NULL)
        vfs_put(v);
    return v != NULL;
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

    *dir = lookup(parent, true, true);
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
    struct vnode *there = vfs_permitted(dir, VFS_X) && dir->ops->lookup != NULL ? dir->ops->lookup(dir, name, len) : NULL;
    if (there != NULL) // said before EACCES and EROFS: mkdir -p of a path whose first directories aren't ours relies on it
    {
        vfs_put(there);
        err = -EEXIST;
    }
    else if (!vfs_permitted(dir, VFS_W | VFS_X))
        err = -EACCES;
    else if (dir->ops->create == NULL)
        err = -EROFS;
    else
        err = dir->ops->create(dir, name, len, type, mode & 07777, c->euid, c->egid, &node);
    vfs_put(dir);
    if (err < 0)
        return err;
    inotify_path(path, IN_CREATE, 0);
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
    if (err == 0)
        inotify_path(path, IN_DELETE | (dir_wanted ? IN_ISDIR : 0), 0);
    return err;
}

int vfs_link(const char *old_path, const char *new_path)
{
    struct vnode *node = vfs_lookup_link(old_path), *dir;
    const char *name;
    size_t len;
    if (node == NULL)
        return -ENOENT;
    int err = lookup_parent(new_path, &dir, &name, &len);
    if (err < 0)
    {
        vfs_put(node);
        return err == -EINVAL ? -EEXIST : err;
    }

    struct vnode *there = dir->ops->lookup(dir, name, len);
    if (there != NULL)
    {
        err = -EEXIST;
        vfs_put(there);
    }
    else if (!vfs_changeable(old_path))
        err = -EROFS; // it could be changed under the new name
    else if (node->type == VFS_DIR)
        err = -EPERM; // a directory has one name (and its "..")
    else if (!vfs_permitted(dir, VFS_W | VFS_X))
        err = -EACCES;
    else if (dir->dev != node->dev)
        err = -EXDEV;
    else
        err = dir->ops->link != NULL ? dir->ops->link(dir, name, len, node) : -EPERM;
    vfs_put(dir);
    vfs_put(node);
    if (err == 0)
        inotify_path(new_path, IN_CREATE, 0);
    return err;
}

int vfs_symlink(const char *target, const char *path)
{
    struct vnode *dir;
    const char *name;
    size_t len, tlen = strlen(target);
    if (tlen == 0)
        return -ENOENT;
    if (tlen >= VFS_PATH_MAX)
        return -ENAMETOOLONG;
    int err = lookup_parent(path, &dir, &name, &len);
    if (err < 0)
        return err == -EINVAL ? -EEXIST : err;

    struct vnode *there = dir->ops->lookup(dir, name, len);
    const struct cred *c = current_cred();
    if (there != NULL)
    {
        err = -EEXIST;
        vfs_put(there);
    }
    else if (!vfs_permitted(dir, VFS_W | VFS_X))
        err = -EACCES;
    else
        err = dir->ops->symlink != NULL ? dir->ops->symlink(dir, name, len, target, tlen, c->euid, c->egid) : -EPERM;
    vfs_put(dir);
    if (err == 0)
        inotify_path(path, IN_CREATE, 0);
    return err;
}

int64_t vfs_readlink(const char *path, char *buf, uint64_t size)
{
    struct vnode *node = vfs_lookup_link(path);
    if (node == NULL)
        return -ENOENT;
    int64_t n = node->type != VFS_LINK || node->ops->readlink == NULL ? -EINVAL : node->ops->readlink(node, buf, size);
    vfs_put(node);
    return n;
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
    if (err == 0 && target != node)
    {
        uint32_t cookie = inotify_cookie();
        inotify_path(old_path, IN_MOVED_FROM, cookie);
        inotify_path(new_path, IN_MOVED_TO, cookie);
    }
    return err;
}

int64_t vfs_getxattr(struct vnode *v, const char *name, void *buf, uint64_t size)
{
    if (v->ops->getxattr == NULL)
        return -EOPNOTSUPP;
    if (name != NULL && strncmp(name, "user.", 5) == 0 && !vfs_permitted(v, VFS_R))
        return -EACCES;
    if (name != NULL && strncmp(name, "trusted.", 8) == 0 && current_cred()->euid != 0)
        return -ENODATA;
    return v->ops->getxattr(v, name, buf, size);
}

int64_t vfs_setxattr(struct vnode *v, const char *path, const char *name, const void *buf, uint64_t size, uint32_t flags)
{
    if ((thread_current_process() != NULL && thread_current_process()->root_rdonly) || (path != NULL && !vfs_changeable(path)))
        return -EROFS;
    if (v->ops->setxattr == NULL)
        return -EOPNOTSUPP;
    bool user = strncmp(name, "user.", 5) == 0;
    if (user ? v->type != VFS_FILE && v->type != VFS_DIR : current_cred()->euid != 0)
        return -EPERM;
    if (user && !vfs_permitted(v, VFS_W))
        return -EACCES;
    int64_t err = v->ops->setxattr(v, name, buf, size, flags);
    if (err == 0 && path != NULL)
        inotify_path(path, IN_ATTRIB, 0);
    return err;
}

int vfs_chmod(const char *path, uint32_t mode)
{
    if (thread_current_process() != NULL && thread_current_process()->root_rdonly)
        return -EROFS;
    struct vnode *v = vfs_lookup(path);
    if (v == NULL)
        return -ENOENT;
    if (!vfs_changeable(path))
    {
        vfs_put(v);
        return -EROFS;
    }

    uint32_t euid = current_cred()->euid;
    int err = (euid != 0 && euid != v->uid) || v->ops->setattr == NULL ? -EPERM
            : v->ops->setattr(v, mode & 07777, v->uid, v->gid);
    vfs_put(v);
    if (err == 0)
        inotify_path(path, IN_ATTRIB, 0);
    return err;
}

int vfs_chown(const char *path, uint32_t uid, uint32_t gid)
{
    if (thread_current_process() != NULL && thread_current_process()->root_rdonly)
        return -EROFS;
    struct vnode *v = vfs_lookup(path);
    if (v == NULL)
        return -ENOENT;
    if (!vfs_changeable(path))
    {
        vfs_put(v);
        return -EROFS;
    }

    // as on Linux, a new owner drops setuid and setgid: they were granted by the old one
    uint32_t mode = v->type == VFS_DIR ? v->mode : v->mode & ~(uint32_t)(VFS_SETUID | VFS_SETGID);
    uid = uid != UINT32_MAX ? uid : v->uid;
    gid = gid != UINT32_MAX ? gid : v->gid;
    // root may do anything; an owner may give the file to a group they are in, and "change" nothing (what copying a file does)
    const struct cred *cred = current_cred();
    bool may = cred->euid == 0 || (cred->euid == v->uid && uid == v->uid && (gid == v->gid || gid == cred->egid));
    for (uint32_t i = 0; i < cred->ngroups && cred->euid == v->uid && uid == v->uid; i++)
        may |= cred->groups[i] == gid;
    int err = !may || v->ops->setattr == NULL ? -EPERM : v->ops->setattr(v, mode, uid, gid);
    vfs_put(v);
    if (err == 0)
        inotify_path(path, IN_ATTRIB, 0);
    return err;
}

int vfs_utimens(const char *path, int64_t atime, int64_t mtime)
{
    if (thread_current_process() != NULL && thread_current_process()->root_rdonly)
        return -EROFS;
    struct vnode *v = vfs_lookup(path);
    if (v == NULL)
        return -ENOENT;
    if (!vfs_changeable(path))
    {
        vfs_put(v);
        return -EROFS;
    }
    uint32_t euid = current_cred()->euid;
    int64_t t = (int64_t)(rtc_realtime_ns() / 1000000000);
    atime = atime == SYS_UTIME_OMIT ? v->atime : atime == SYS_UTIME_NOW ? t : atime;
    mtime = mtime == SYS_UTIME_OMIT ? v->mtime : mtime == SYS_UTIME_NOW ? t : mtime;
    int err = euid != 0 && euid != v->uid ? -EPERM : 0;
    if (err == 0 && v->ops->settimes)
        err = v->ops->settimes(v, atime, mtime);
    else if (err == 0)
        v->atime = atime, v->mtime = mtime;
    vfs_put(v);
    if (err == 0)
        inotify_path(path, IN_ATTRIB, 0);
    return err;
}

int64_t vfs_read(struct vnode *node, uint64_t offset, void *buf, uint64_t len)
{
    if (node->type == VFS_DIR)
        return -EISDIR;
    if (node->type != VFS_FILE || node->ops->read == NULL)
        return -EINVAL;

    int64_t n = node->ops->read(node, offset, buf, len);
    if (n > 0)
        pcache_overlay(node, offset, buf, (uint64_t)n); // what mappings changed (M26c)
    return n;
}

// One change of a file's bytes or size at a time, so an append finds the end where it left it. A file's mutex is
// picked by its vnode's address; two files that share one only wait for each other.
#define WRITING 64
static struct mutex writing[WRITING] = { [0 ... WRITING - 1] = MUTEX_INIT };

static struct mutex *writing_lock(struct vnode *node)
{
    struct mutex *own = fuse_write_lock(node);
    return own != NULL ? own : &writing[(uintptr_t)node / 64 % WRITING];
}

static int64_t write_locked(struct vnode *node, uint64_t offset, const void *buf, uint64_t len)
{
    if (node->type == VFS_DIR)
        return -EISDIR;
    if (node->type != VFS_FILE)
        return -EINVAL;
    if (node->ops->write == NULL)
        return -EROFS;
    if (offset + len < offset)
        return -EFBIG;

    int64_t n = node->ops->write(node, offset, buf, len);
    if (n > 0)
        pcache_update(node, offset, buf, (uint64_t)n); // so mappings see it (M26c)
    return n;
}

int64_t vfs_write(struct vnode *node, uint64_t offset, const void *buf, uint64_t len)
{
    struct mutex *m = writing_lock(node);
    mutex_lock(m);
    int64_t n = write_locked(node, offset, buf, len);
    mutex_unlock(m);
    return n;
}

int64_t vfs_append(struct vnode *node, const void *buf, uint64_t len, uint64_t *at)
{
    struct mutex *m = writing_lock(node);
    mutex_lock(m);
    *at = node->size;
    int64_t n = write_locked(node, *at, buf, len);
    mutex_unlock(m);
    return n;
}

int vfs_truncate(struct vnode *node, uint64_t size)
{
    if (node->type == VFS_DIR)
        return -EISDIR;
    if (node->type != VFS_FILE)
        return -EINVAL;
    struct mutex *m = writing_lock(node);
    mutex_lock(m);
    int err = node->ops->truncate != NULL ? node->ops->truncate(node, size) : -EROFS;
    if (err == 0)
        pcache_truncate(node, size);
    mutex_unlock(m);
    return err;
}

int vfs_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out)
{
    if (dir->type != VFS_DIR || dir->ops->readdir == NULL)
        return -1;

    out->next = index + 1;
    return dir->ops->readdir(dir, index, out);
}
