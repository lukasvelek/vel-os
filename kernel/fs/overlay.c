#include "fs/overlay.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "fs/tmpfs.h"
#include "lib/string.h"
#include "mm/heap.h"

#define HIDE   ".wh."            // before a name: lower's is gone
#define OPAQUE ".wh..wh..opq"
#define PART   ".wh..wh..part"   // a file on its way up
#define COPY   (64 * 1024)

struct overlay {
    struct mutex lock;      // the nodes, and what is changed in upper. shortcut: held while a file is copied up
    struct onode *root, *nodes; // every one with a reference, the root apart
    uint32_t dev;
    bool rdonly;
};

struct onode {
    struct vnode vn;
    struct overlay *fs;
    struct vnode *upper, *lower; // references, or NULL (not both). lower stays after a copy up: pages of it may be mapped
    struct onode *parent;   // a reference: where a file only lower has is copied up to
    bool gone;              // removed while open
    struct onode *next;
    char name[];
};

static const struct vnode_ops ops;

static struct onode *of(struct vnode *v) { return (struct onode *)v; }

static struct vnode *real_of(struct vnode *v)
{
    struct vnode *up = __atomic_load_n(&of(v)->upper, __ATOMIC_ACQUIRE);
    return up != NULL ? up : of(v)->lower;
}

static struct vnode *child(struct vnode *dir, const char *name, size_t len)
{
    return dir != NULL && dir->ops->lookup != NULL ? dir->ops->lookup(dir, name, len) : NULL;
}

static bool has(struct vnode *dir, const char *name, size_t len)
{
    struct vnode *v = child(dir, name, len);
    if (v != NULL)
        vfs_put(v);
    return v != NULL;
}

static bool special(const char *name, size_t len) { return len >= 4 && memcmp(name, HIDE, 4) == 0; }

static size_t hide_name(char out[VFS_NAME_MAX + 5], const char *name, size_t len)
{
    memcpy(out, HIDE, 4);
    memcpy(out + 4, name, len);
    return len + 4;
}

// is what lower has under this name hidden by upper
static bool hidden(struct vnode *upper, const char *name, size_t len)
{
    char wh[VFS_NAME_MAX + 5];
    return upper != NULL && (has(upper, wh, hide_name(wh, name, len)) || has(upper, OPAQUE, sizeof(OPAQUE) - 1));
}

// what the filesystem keeps in the vnode itself
static void sync(struct onode *n)
{
    struct vnode *r = real_of(&n->vn), *v = &n->vn;
    v->size = r->size;
    v->mode = r->mode;
    v->uid = r->uid;
    v->gid = r->gid;
    v->nlink = r->nlink;
    v->atime = r->atime;
    v->mtime = r->mtime;
    v->ctime = r->ctime;
    v->ino = r->ino * 2 + (r == n->upper); // shortcut: a file copied up gets another number, as Linux's overlayfs did at first
}

static struct onode *node_new(struct overlay *fs, struct onode *parent, const char *name, size_t len, struct vnode *upper, struct vnode *lower)
{
    struct onode *n = kmalloc(sizeof(*n) + len + 1);
    *n = (struct onode){ .fs = fs, .upper = upper, .lower = lower, .parent = parent };
    memcpy(n->name, name, len);
    n->name[len] = '\0';
    n->vn = (struct vnode){ .type = (upper != NULL ? upper : lower)->type, .refs = 1, .dev = fs->dev, .ops = &ops };
    if (parent != NULL)
    {
        vfs_ref(&parent->vn);
        n->next = fs->nodes;
        fs->nodes = n;
    }
    sync(n);
    return n;
}

// lock held: dir's child with a reference, or NULL. One vnode for one file as long as somebody has it: mounts, sockets and
// record locks go by it. A file only lower has is told apart by its place, since each of its names is copied up alone
static struct onode *find(struct onode *dir, const char *name, size_t len)
{
    if (special(name, len) || dir->gone)
        return NULL;
    struct vnode *up = child(dir->upper, name, len), *low = NULL;
    if (up == NULL || up->type == VFS_DIR)
        low = hidden(dir->upper, name, len) ? NULL : child(dir->lower, name, len);
    if (up != NULL && low != NULL && low->type != VFS_DIR)
    {
        vfs_put(low);
        low = NULL;
    }
    if (up == NULL && low == NULL)
        return NULL;
    for (struct onode *n = dir->fs->nodes; n != NULL; n = n->next)
        if (up != NULL ? n->upper == up : n->upper == NULL && n->lower == low && n->parent == dir && strlen(n->name) == len && memcmp(n->name, name, len) == 0)
        {
            vfs_ref(&n->vn);
            if (up != NULL)
                vfs_put(up);
            if (low != NULL)
                vfs_put(low);
            sync(n);
            return n;
        }
    return node_new(dir->fs, dir, name, len, up, low);
}

static struct vnode *o_lookup(struct vnode *dir, const char *name, size_t len)
{
    struct overlay *fs = of(dir)->fs;
    mutex_lock(&fs->lock);
    struct onode *n = find(of(dir), name, len);
    mutex_unlock(&fs->lock);
    return n != NULL ? &n->vn : NULL;
}

// lock held
static void put_locked(struct onode *n)
{
    while (n != NULL && __atomic_sub_fetch(&n->vn.refs, 1, __ATOMIC_ACQ_REL) == 0 && n->parent != NULL)
    {
        struct onode *up = n->parent, **link = &n->fs->nodes;
        while (*link != n)
            link = &(*link)->next;
        *link = n->next;
        if (n->upper != NULL)
            vfs_put(n->upper);
        if (n->lower != NULL)
            vfs_put(n->lower);
        kfree(n);
        n = up;
    }
}

static void o_put(struct vnode *v)
{
    struct overlay *fs = of(v)->fs;
    mutex_lock(&fs->lock);
    put_locked(of(v));
    mutex_unlock(&fs->lock);
}

static bool o_release(struct vnode *root)
{
    struct overlay *fs = of(root)->fs;
    mutex_lock(&fs->lock);
    bool free = fs->nodes == NULL && __atomic_load_n(&root->refs, __ATOMIC_ACQUIRE) == 1;
    mutex_unlock(&fs->lock);
    if (!free)
        return false;
    struct vnode *low = of(root)->lower;
    vfs_put(of(root)->upper);
    if (low->ops == &ops && of(low)->parent == NULL) // the layers below, overlays made for this one alone
        o_release(low);
    else
        vfs_put(low);
    kfree(of(root));
    kfree(fs);
    return true;
}

static int64_t copy_data(struct vnode *from, struct vnode *to)
{
    char *buf = kmalloc(COPY);
    int64_t n, err = 0;
    for (uint64_t at = 0; err == 0 && (n = vfs_read(from, at, buf, COPY)) != 0; at += (uint64_t)n)
        if (n < 0 || (err = to->ops->write(to, at, buf, (uint64_t)n)) != n)
            err = n < 0 ? n : err < 0 ? err : -ENOSPC;
        else
            err = 0;
    kfree(buf);
    return err;
}

// lock held: n is in upper when this returns 0. data false: a file comes up empty, its bytes are about to go anyway
static int64_t copy_up(struct onode *n, bool data)
{
    if (n->fs->rdonly)
        return -EROFS;
    if (n->upper != NULL)
        return 0;
    struct vnode *low = n->lower, *up = NULL;
    int64_t err = 0;
    if (n->gone) // it has no name any more, but who has it open may still write
    {
        up = tmpfs_file(low->uid, low->gid);
        err = data ? copy_data(low, up) : 0;
    }
    else if ((err = copy_up(n->parent, true)) == 0)
    {
        struct vnode *dir = n->parent->upper;
        size_t len = strlen(n->name);
        if (low->type == VFS_LINK)
        {
            char target[VFS_PATH_MAX];
            int64_t t = low->ops->readlink(low, target, sizeof(target));
            err = t < 0 ? t : dir->ops->symlink == NULL ? -EPERM : dir->ops->symlink(dir, n->name, len, target, (size_t)t, low->uid, low->gid);
            if (err == 0 && (up = child(dir, n->name, len)) == NULL)
                err = -EIO;
        }
        else if (dir->ops->create == NULL)
            err = -EROFS;
        else if (low->type != VFS_FILE)
            err = dir->ops->create(dir, n->name, len, low->type, low->mode, low->uid, low->gid, &up);
        else
        {
            // under another name until it is whole
            const size_t part = sizeof(PART) - 1;
            dir->ops->unlink(dir, PART, part, false);
            err = dir->ops->create(dir, PART, part, VFS_FILE, low->mode, low->uid, low->gid, &up);
            if (err == 0 && data)
                err = copy_data(low, up);
            if (err == 0 && up->ops->settimes != NULL)
                err = up->ops->settimes(up, low->atime, low->mtime);
            // shortcut: extended attributes stay below; copy them when an image comes with some
            if (err == 0)
                err = dir->ops->rename(dir, PART, part, dir, n->name, len);
            if (err < 0 && up != NULL)
                dir->ops->unlink(dir, PART, part, false);
        }
    }
    if (err < 0)
    {
        if (up != NULL)
            vfs_put(up);
        return err;
    }
    __atomic_store_n(&n->upper, up, __ATOMIC_RELEASE);
    sync(n);
    return 0;
}

static int64_t copy_up_locking(struct vnode *v, bool data)
{
    struct overlay *fs = of(v)->fs;
    mutex_lock(&fs->lock);
    int64_t err = copy_up(of(v), data);
    mutex_unlock(&fs->lock);
    return err;
}

static int64_t o_read(struct vnode *v, uint64_t offset, void *buf, uint64_t len)
{
    struct vnode *r = real_of(v);
    return r->ops->read != NULL ? r->ops->read(r, offset, buf, len) : -EINVAL;
}

static int64_t o_write(struct vnode *v, uint64_t offset, const void *buf, uint64_t len)
{
    int64_t n = copy_up_locking(v, true);
    if (n < 0)
        return n;
    struct vnode *up = of(v)->upper;
    n = up->ops->write != NULL ? up->ops->write(up, offset, buf, len) : -EROFS;
    sync(of(v));
    return n;
}

static int o_truncate(struct vnode *v, uint64_t size)
{
    int64_t err = copy_up_locking(v, size != 0);
    if (err < 0)
        return (int)err;
    struct vnode *up = of(v)->upper;
    err = up->ops->truncate != NULL ? up->ops->truncate(up, size) : -EROFS;
    sync(of(v));
    return (int)err;
}

// upper's entries at even indexes, then lower's at odd ones
static int o_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out)
{
    struct onode *d = of(dir);
    if (d->upper == NULL && !(index & 1))
        index = 1;
    if (!(index & 1))
    {
        for (uint64_t i = index / 2; vfs_readdir(d->upper, i, out) == 0; i = out->next)
            if (!special(out->name, strlen(out->name)))
            {
                out->next = out->next * 2;
                return 0;
            }
        index = 1;
    }
    if (d->lower == NULL || (d->upper != NULL && has(d->upper, OPAQUE, sizeof(OPAQUE) - 1)))
        return -1;
    for (uint64_t i = index / 2; vfs_readdir(d->lower, i, out) == 0; i = out->next)
    {
        size_t len = strlen(out->name);
        if (!special(out->name, len) && !has(d->upper, out->name, len) && !hidden(d->upper, out->name, len))
        {
            out->next = out->next * 2 + 1;
            return 0;
        }
    }
    return -1;
}

static bool empty(struct onode *d)
{
    struct vfs_dirent *e = kmalloc(sizeof(*e));
    bool none = o_readdir(&d->vn, 0, e) != 0;
    kfree(e);
    return none;
}

// lock held, dir is up: an empty file called name in it
static int64_t mark(struct onode *dir, const char *name, size_t len)
{
    struct vnode *up = dir->upper, *made;
    int64_t err = up->ops->create != NULL ? up->ops->create(up, name, len, VFS_FILE, 0600, 0, 0, &made) : -EROFS;
    if (err == 0)
        vfs_put(made);
    return err == -EEXIST ? 0 : err;
}

// lock held, a name in dir is taken: dir is up, and what hid lower's file is no longer there. *covers: lower has one
static int64_t make_room(struct onode *dir, const char *name, size_t len, bool *covers)
{
    if (special(name, len) || len + 4 > VFS_NAME_MAX)
        return special(name, len) ? -EINVAL : -ENAMETOOLONG;
    if (dir->gone)
        return -ENOENT;
    int64_t err = copy_up(dir, true);
    *covers = has(dir->lower, name, len);
    return err;
}

static void unhide(struct onode *dir, const char *name, size_t len)
{
    char wh[VFS_NAME_MAX + 5];
    size_t n = hide_name(wh, name, len);
    if (has(dir->upper, wh, n))
        dir->upper->ops->unlink(dir->upper, wh, n, false);
}

static int o_create(struct vnode *dir, const char *name, size_t len, uint32_t type, uint32_t mode, uint32_t uid, uint32_t gid, struct vnode **out)
{
    struct onode *d = of(dir), *there;
    struct vnode *up = NULL;
    bool covers;
    mutex_lock(&d->fs->lock);
    int64_t err = make_room(d, name, len, &covers);
    if (err == 0 && (there = find(d, name, len)) != NULL)
    {
        put_locked(there);
        err = -EEXIST;
    }
    if (err == 0)
        err = d->upper->ops->create != NULL ? d->upper->ops->create(d->upper, name, len, type, mode, uid, gid, &up) : -EROFS;
    if (err == 0)
    {
        struct onode *n = node_new(d->fs, d, name, len, up, NULL);
        if (type == VFS_DIR && covers && (err = mark(n, OPAQUE, sizeof(OPAQUE) - 1)) < 0) // or lower's files would be in it
        {
            put_locked(n);
            d->upper->ops->unlink(d->upper, name, len, true);
        }
        else
        {
            unhide(d, name, len);
            *out = &n->vn;
        }
        sync(d);
    }
    mutex_unlock(&d->fs->lock);
    return (int)err;
}

// lock held: n, dir's child, goes from upper and is hidden in lower
static int64_t remove(struct onode *d, struct onode *n, const char *name, size_t len)
{
    int64_t err = copy_up(d, true);
    char wh[VFS_NAME_MAX + 5];
    size_t wlen = hide_name(wh, name, len);
    if (err == 0 && has(d->lower, name, len) && !hidden(d->upper, name, len))
        err = wlen > VFS_NAME_MAX ? -ENAMETOOLONG : mark(d, wh, wlen);
    if (err == 0 && n->upper != NULL)
    {
        struct vfs_dirent *e = n->vn.type == VFS_DIR ? kmalloc(sizeof(*e)) : NULL;
        while (e != NULL && vfs_readdir(n->upper, 0, e) == 0 && err == 0) // only marks are left in it
            err = n->upper->ops->unlink(n->upper, e->name, strlen(e->name), false);
        kfree(e);
        if (err == 0)
            err = d->upper->ops->unlink(d->upper, name, len, n->vn.type == VFS_DIR);
    }
    if (err == 0 && (n->upper == NULL || n->vn.type == VFS_DIR))
        n->gone = true;
    sync(n);
    sync(d);
    return err;
}

static int o_unlink(struct vnode *dir, const char *name, size_t len, bool want_dir)
{
    struct onode *d = of(dir);
    mutex_lock(&d->fs->lock);
    struct onode *n = find(d, name, len);
    int64_t err = d->fs->rdonly ? -EROFS : n == NULL ? -ENOENT : want_dir && n->vn.type != VFS_DIR ? -ENOTDIR
                : !want_dir && n->vn.type == VFS_DIR ? -EISDIR : want_dir && !empty(n) ? -ENOTEMPTY : remove(d, n, name, len);
    if (n != NULL)
        put_locked(n);
    mutex_unlock(&d->fs->lock);
    return (int)err;
}

static int o_rename(struct vnode *odir, const char *oname, size_t olen, struct vnode *ndir, const char *nname, size_t nlen)
{
    struct onode *od = of(odir), *nd = of(ndir);
    bool covers = false;
    mutex_lock(&od->fs->lock);
    struct onode *n = find(od, oname, olen), *t = find(nd, nname, nlen);
    // as Linux's overlayfs without redirects: a directory lower has can't move, mv copies it instead
    int64_t err = n == NULL ? -ENOENT : n->vn.type == VFS_DIR && n->lower != NULL ? -EXDEV
                : t != NULL && t->vn.type == VFS_DIR && !empty(t) ? -ENOTEMPTY : copy_up(n, true);
    if (err == 0)
        err = make_room(nd, nname, nlen, &covers);
    if (err == 0 && t != NULL && (t->vn.type == VFS_DIR || t->upper == NULL))
        err = remove(nd, t, nname, nlen);
    char wh[VFS_NAME_MAX + 5];
    size_t wlen = hide_name(wh, oname, olen);
    if (err == 0 && n->vn.type == VFS_DIR && covers)
        err = mark(n, OPAQUE, sizeof(OPAQUE) - 1);
    if (err == 0 && has(od->lower, oname, olen) && !hidden(od->upper, oname, olen))
        err = wlen > VFS_NAME_MAX ? -ENAMETOOLONG : mark(od, wh, wlen);
    if (err == 0)
        err = od->upper->ops->rename != NULL ? od->upper->ops->rename(od->upper, oname, olen, nd->upper, nname, nlen) : -EPERM;
    if (err == 0)
    {
        unhide(nd, nname, nlen);
        sync(n);
        sync(od);
        sync(nd);
    }
    if (t != NULL)
        put_locked(t);
    if (n != NULL)
        put_locked(n);
    mutex_unlock(&od->fs->lock);
    return (int)err;
}

static int o_link(struct vnode *dir, const char *name, size_t len, struct vnode *v)
{
    struct onode *d = of(dir);
    bool covers;
    mutex_lock(&d->fs->lock);
    int64_t err = of(v)->gone ? -ENOENT : copy_up(of(v), true);
    if (err == 0)
        err = make_room(d, name, len, &covers);
    if (err == 0)
        err = d->upper->ops->link != NULL ? d->upper->ops->link(d->upper, name, len, of(v)->upper) : -EPERM;
    if (err == 0)
        unhide(d, name, len);
    sync(of(v));
    mutex_unlock(&d->fs->lock);
    return (int)err;
}

static int o_symlink(struct vnode *dir, const char *name, size_t len, const char *target, size_t target_len, uint32_t uid, uint32_t gid)
{
    struct onode *d = of(dir);
    bool covers;
    mutex_lock(&d->fs->lock);
    int64_t err = make_room(d, name, len, &covers);
    if (err == 0)
        err = d->upper->ops->symlink != NULL ? d->upper->ops->symlink(d->upper, name, len, target, target_len, uid, gid) : -EPERM;
    if (err == 0)
        unhide(d, name, len);
    mutex_unlock(&d->fs->lock);
    return (int)err;
}

static int64_t o_readlink(struct vnode *v, char *buf, uint64_t size)
{
    struct vnode *r = real_of(v);
    return r->ops->readlink(r, buf, size);
}

static int o_setattr(struct vnode *v, uint32_t mode, uint32_t uid, uint32_t gid)
{
    int64_t err = copy_up_locking(v, true);
    if (err < 0)
        return (int)err;
    struct vnode *up = of(v)->upper;
    err = up->ops->setattr != NULL ? up->ops->setattr(up, mode, uid, gid) : -EPERM;
    sync(of(v));
    return (int)err;
}

static int o_settimes(struct vnode *v, int64_t atime, int64_t mtime)
{
    int64_t err = copy_up_locking(v, true);
    if (err < 0)
        return (int)err;
    struct vnode *up = of(v)->upper;
    if (up->ops->settimes != NULL)
        err = up->ops->settimes(up, atime, mtime);
    else
        up->atime = atime, up->mtime = mtime;
    sync(of(v));
    return (int)err;
}

static void o_space(struct vnode *v, struct vfs_space *out)
{
    struct vnode *r = of(v)->fs->root->upper;
    if (r->ops->space != NULL)
        r->ops->space(r, out);
    else
        *out = (struct vfs_space){ .block = 4096 };
}

static int64_t o_getxattr(struct vnode *v, const char *name, void *buf, uint64_t size)
{
    struct vnode *r = real_of(v);
    return r->ops->getxattr != NULL ? r->ops->getxattr(r, name, buf, size) : -EOPNOTSUPP;
}

static int64_t o_setxattr(struct vnode *v, const char *name, const void *buf, uint64_t size, uint32_t flags)
{
    int64_t err = copy_up_locking(v, true);
    struct vnode *up = of(v)->upper;
    return err < 0 ? err : up->ops->setxattr != NULL ? up->ops->setxattr(up, name, buf, size, flags) : -EOPNOTSUPP;
}

static const struct vnode_ops ops = {
    .read = o_read, .write = o_write, .truncate = o_truncate, .lookup = o_lookup, .readdir = o_readdir, .create = o_create,
    .unlink = o_unlink, .put = o_put, .release = o_release, .setattr = o_setattr, .settimes = o_settimes, .rename = o_rename,
    .link = o_link, .symlink = o_symlink, .readlink = o_readlink, .space = o_space, .getxattr = o_getxattr,
    .setxattr = o_setxattr, .real = real_of };

struct vnode *overlay_new(struct vnode *upper, struct vnode *lower, bool rdonly)
{
    struct overlay *fs = kmalloc(sizeof(*fs));
    *fs = (struct overlay){ .lock = MUTEX_INIT, .dev = vfs_new_dev(), .rdonly = rdonly };
    fs->root = node_new(fs, NULL, "", 0, upper, lower);
    return &fs->root->vn;
}
