// tmpfs (M45c): a filesystem in memory for /tmp and /run, gone at shutdown. Files keep their
// bytes in whole pages (from the user pool: a full tmpfs fails with ENOSPC, it doesn't starve the
// kernel); directories are lists of names. A node lives while it has a name or a reference.
#include <stdint.h>
#include <stdbool.h>
#include "fs/tmpfs.h"
#include "core/group.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "drivers/rtc.h"
#include "fs/pcache.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"

#define SEALABLE (1u << 31) // in vnode.seals: made by tmpfs_file

struct tnode;

struct tdirent {
    struct tdirent *next;
    uint64_t pos;               // readdir's index: entries keep theirs while others come and go (rm -rf)
    struct tnode *node;
    size_t len;
    char name[];
};

struct tnode {
    struct vnode vn;
    struct tnode *parent;       // a directory's, for ".." checks; NULL at the root
    struct tdirent *entries;    // a directory's, newest first
    uint64_t next_pos;          // a directory's: the next entry's pos
    uint64_t *pages;            // a file's (physical; 0: a hole, reads as zeros) or a link's target
    uint64_t npages;
    struct group *group;        // whose memory the pages are (M60a): of whoever made the file; a reference
};

// shortcut: one lock for every tmpfs, held while copying to or from the caller's buffer: a write from a
// mapping of a tmpfs file that is not in memory yet would wait for itself; copy through the kernel if a program does that
static struct mutex lock = MUTEX_INIT;
static const struct vnode_ops ops;
static uint64_t next_ino = 2;

static int64_t now(void)
{
    return (int64_t)(rtc_realtime_ns() / 1000000000);
}

static struct tnode *node_new(uint32_t dev, uint32_t type, uint32_t mode, uint32_t uid, uint32_t gid)
{
    struct tnode *n = kmalloc(sizeof(*n));
    *n = (struct tnode){ 0 };
    int64_t t = now();
    n->vn = (struct vnode){ .type = type, .mode = mode & 07777, .uid = uid, .gid = gid, .dev = dev,
                            .nlink = type == VFS_DIR ? 2 : 1, .ino = __atomic_fetch_add(&next_ino, 1, __ATOMIC_RELAXED),
                            .refs = 1, .atime = t, .mtime = t, .ctime = t, .ops = &ops };
    n->group = thread_current_process() != NULL ? group_ref(thread_current_process()->group) : NULL;
    return n;
}

static uint64_t held; // pages of every file

uint64_t tmpfs_pages(void)
{
    return __atomic_load_n(&held, __ATOMIC_RELAXED);
}

// drops pages at or past `from`
static void drop_pages(struct tnode *n, uint64_t from)
{
    for (uint64_t i = from; i < n->npages; i++)
        if (n->pages[i] != 0)
        {
            pmm_free(n->pages[i]);
            __atomic_sub_fetch(&held, 1, __ATOMIC_RELAXED);
            group_memory(n->group, -1);
        }
    if (from < n->npages)
        n->npages = from;
}

static void node_free(struct tnode *n)
{
    drop_pages(n, 0);
    kfree(n->pages);
    pcache_free(&n->vn);
    group_put(n->group);
    kfree(n);
}

// lock held: one reference less, freed when it has neither references nor names
static void put_locked(struct tnode *n)
{
    if (__atomic_sub_fetch(&n->vn.refs, 1, __ATOMIC_ACQ_REL) == 0 && n->vn.nlink == 0) // vfs_ref counts without the lock
        node_free(n);
}

static struct tdirent **find(struct tnode *dir, const char *name, size_t len)
{
    struct tdirent **e = &dir->entries;
    while (*e != NULL && ((*e)->len != len || memcmp((*e)->name, name, len) != 0))
        e = &(*e)->next;
    return e;
}

static int add_entry(struct tnode *dir, const char *name, size_t len, struct tnode *n)
{
    struct tdirent *e = kmalloc(sizeof(*e) + len);
    e->node = n;
    e->len = len;
    memcpy(e->name, name, len);
    e->pos = dir->next_pos++;
    e->next = dir->entries;
    dir->entries = e;
    dir->vn.mtime = dir->vn.ctime = now();
    return 0;
}

// the page holding byte off, made if missing (write); 0 if out of memory
static uint64_t page_at(struct tnode *n, uint64_t index)
{
    if (index >= n->npages)
    {
        uint64_t want = index + 1 > n->npages * 2 ? index + 1 : n->npages * 2;
        uint64_t *p = kmalloc(want * sizeof(*p));
        memset(p, 0, want * sizeof(*p));
        if (n->pages != NULL)
            memcpy(p, n->pages, n->npages * sizeof(*p));
        kfree(n->pages);
        n->pages = p;
        n->npages = want;
    }
    if (n->pages[index] == 0 && group_memory_full(n->group, 1) == NULL && (n->pages[index] = pmm_alloc_user()) != 0) // zeroed
    {
        __atomic_add_fetch(&held, 1, __ATOMIC_RELAXED);
        group_memory(n->group, 1);
    }
    return n->pages[index];
}

static int64_t t_read(struct vnode *vn, uint64_t offset, void *buf, uint64_t len)
{
    struct tnode *n = (struct tnode *)vn;
    mutex_lock(&lock);
    uint64_t got = offset >= vn->size ? 0 : vn->size - offset < len ? vn->size - offset : len;
    for (uint64_t done = 0; done < got;)
    {
        uint64_t at = offset + done, in = at % PAGE_SIZE;
        uint64_t k = PAGE_SIZE - in < got - done ? PAGE_SIZE - in : got - done;
        uint64_t phys = at / PAGE_SIZE < n->npages ? n->pages[at / PAGE_SIZE] : 0;
        if (phys != 0)
            memcpy((uint8_t *)buf + done, (uint8_t *)PHYS_TO_VIRT(phys) + in, k); // buf may be the user's: checked
        else
            memset((uint8_t *)buf + done, 0, k);
        done += k;
    }
    vn->atime = now();
    mutex_unlock(&lock);
    return (int64_t)got;
}

static int64_t t_write(struct vnode *vn, uint64_t offset, const void *buf, uint64_t len)
{
    struct tnode *n = (struct tnode *)vn;
    if (offset + len < offset)
        return -EFBIG;
    mutex_lock(&lock);
    if ((vn->seals & SEAL_WRITE) || ((vn->seals & SEAL_GROW) && offset + len > vn->size))
    {
        mutex_unlock(&lock);
        return -EPERM;
    }
    uint64_t done = 0;
    while (done < len)
    {
        uint64_t at = offset + done, in = at % PAGE_SIZE;
        uint64_t k = PAGE_SIZE - in < len - done ? PAGE_SIZE - in : len - done;
        uint64_t phys = page_at(n, at / PAGE_SIZE);
        if (phys == 0)
            break;
        memcpy((uint8_t *)PHYS_TO_VIRT(phys) + in, (const uint8_t *)buf + done, k);
        done += k;
    }
    if (offset + done > vn->size)
        vn->size = offset + done;
    if (done > 0)
        vn->mtime = vn->ctime = now();
    mutex_unlock(&lock);
    return done > 0 || len == 0 ? (int64_t)done : -ENOSPC;
}

static int t_truncate(struct vnode *vn, uint64_t size)
{
    struct tnode *n = (struct tnode *)vn;
    mutex_lock(&lock);
    if ((size < vn->size && (vn->seals & SEAL_SHRINK)) || (size > vn->size && (vn->seals & SEAL_GROW)))
    {
        mutex_unlock(&lock);
        return -EPERM;
    }
    drop_pages(n, ALIGN_UP(size, PAGE_SIZE) / PAGE_SIZE);
    if (size % PAGE_SIZE != 0 && size / PAGE_SIZE < n->npages && n->pages[size / PAGE_SIZE] != 0)
        memset((uint8_t *)PHYS_TO_VIRT(n->pages[size / PAGE_SIZE]) + size % PAGE_SIZE, 0, PAGE_SIZE - size % PAGE_SIZE);
    vn->size = size;
    vn->mtime = vn->ctime = now();
    mutex_unlock(&lock);
    return 0;
}

static struct vnode *t_lookup(struct vnode *dir, const char *name, size_t len)
{
    mutex_lock(&lock);
    struct tdirent *e = *find((struct tnode *)dir, name, len);
    struct vnode *v = NULL;
    if (e != NULL)
    {
        v = &e->node->vn;
        vfs_ref(v);
    }
    mutex_unlock(&lock);
    return v;
}

static int t_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out)
{
    mutex_lock(&lock);
    struct tdirent *e = NULL; // the oldest entry at index or after (the list is newest first)
    for (struct tdirent *d = ((struct tnode *)dir)->entries; d != NULL && d->pos >= index; d = d->next)
        e = d;
    if (e != NULL)
    {
        memcpy(out->name, e->name, e->len);
        out->name[e->len] = '\0';
        out->type = e->node->vn.type;
        out->next = e->pos + 1;
    }
    mutex_unlock(&lock);
    return e != NULL ? 0 : -1;
}

static int make(struct vnode *dir_vn, const char *name, size_t len, uint32_t type, uint32_t mode, uint32_t uid,
                uint32_t gid, const char *target, size_t tlen, struct vnode **out)
{
    struct tnode *dir = (struct tnode *)dir_vn;
    mutex_lock(&lock);
    int err = dir->vn.nlink == 0 ? -ENOENT : *find(dir, name, len) != NULL ? -EEXIST : 0;
    struct tnode *n = NULL;
    if (err == 0)
    {
        n = node_new(dir->vn.dev, type, mode, uid, gid);
        n->parent = type == VFS_DIR ? dir : NULL;
        if (type == VFS_DIR)
            dir->vn.nlink++;
        if (target != NULL)
        {
            n->pages = kmalloc(tlen + 1);
            memcpy(n->pages, target, tlen);
            n->vn.size = tlen;
        }
        add_entry(dir, name, len, n);
        if (out != NULL)
            *out = &n->vn; // the reference node_new gave it
        else
            n->vn.refs = 0;
    }
    mutex_unlock(&lock);
    return err;
}

static int t_create(struct vnode *dir, const char *name, size_t len, uint32_t type, uint32_t mode, uint32_t uid,
                    uint32_t gid, struct vnode **out)
{
    if (type != VFS_FILE && type != VFS_DIR && type != VFS_SOCK)
        return -EINVAL;
    return make(dir, name, len, type, mode, uid, gid, NULL, 0, out);
}

static int t_symlink(struct vnode *dir, const char *name, size_t len, const char *target, size_t tlen,
                     uint32_t uid, uint32_t gid)
{
    return make(dir, name, len, VFS_LINK, 0777, uid, gid, target, tlen, NULL);
}

static int64_t t_readlink(struct vnode *vn, char *buf, uint64_t size)
{
    mutex_lock(&lock);
    uint64_t len = vn->size < size ? vn->size : size;
    memcpy(buf, ((struct tnode *)vn)->pages, len);
    mutex_unlock(&lock);
    return (int64_t)len;
}

// lock held: takes the entry e (in dir) away; the node goes when nothing else holds it
static void remove_entry(struct tnode *dir, struct tdirent **e)
{
    struct tdirent *gone = *e;
    struct tnode *n = gone->node;
    *e = gone->next;
    kfree(gone);
    if (n->vn.type == VFS_DIR)
    {
        n->vn.nlink = 0;
        dir->vn.nlink--;
    }
    else
        n->vn.nlink--;
    n->vn.ctime = dir->vn.mtime = dir->vn.ctime = now();
    if (n->vn.nlink == 0 && n->vn.refs == 0)
        node_free(n);
}

static int t_unlink(struct vnode *dir_vn, const char *name, size_t len, bool want_dir)
{
    struct tnode *dir = (struct tnode *)dir_vn;
    mutex_lock(&lock);
    struct tdirent **e = find(dir, name, len);
    int err = *e == NULL ? -ENOENT : 0;
    if (err == 0)
    {
        struct tnode *n = (*e)->node;
        if (want_dir)
            err = n->vn.type != VFS_DIR ? -ENOTDIR : n->entries != NULL ? -ENOTEMPTY : 0;
        else if (n->vn.type == VFS_DIR)
            err = -EISDIR;
    }
    if (err == 0)
        remove_entry(dir, e);
    mutex_unlock(&lock);
    return err;
}

static int t_link(struct vnode *dir_vn, const char *name, size_t len, struct vnode *vn)
{
    struct tnode *dir = (struct tnode *)dir_vn;
    mutex_lock(&lock);
    int err = dir->vn.nlink == 0 || vn->nlink == 0 ? -ENOENT : *find(dir, name, len) != NULL ? -EEXIST : 0;
    if (err == 0)
    {
        vn->nlink++;
        vn->ctime = now();
        add_entry(dir, name, len, (struct tnode *)vn);
    }
    mutex_unlock(&lock);
    return err;
}

static int t_rename(struct vnode *odir_vn, const char *oname, size_t olen, struct vnode *ndir_vn,
                    const char *nname, size_t nlen)
{
    struct tnode *odir = (struct tnode *)odir_vn, *ndir = (struct tnode *)ndir_vn;
    mutex_lock(&lock);
    struct tdirent **from = find(odir, oname, olen), **to = find(ndir, nname, nlen);
    int err = *from == NULL ? -ENOENT : ndir->vn.nlink == 0 ? -ENOENT : 0;
    if (err == 0 && *to != NULL && (*to)->node->vn.type == VFS_DIR && (*to)->node->entries != NULL)
        err = -ENOTEMPTY;
    if (err == 0 && *to != NULL && (*to)->node == (*from)->node)
    {
        mutex_unlock(&lock);
        return 0; // two names of one file: nothing to do
    }
    if (err == 0)
    {
        struct tnode *n = (*from)->node;
        vfs_ref(&n->vn); // kept while its old entry goes
        if (*to != NULL)
            remove_entry(ndir, to);
        struct tdirent *e = *find(odir, oname, olen); // removing may have moved the list
        *find(odir, oname, olen) = e->next;
        kfree(e);
        add_entry(ndir, nname, nlen, n);
        if (n->vn.type == VFS_DIR && odir != ndir)
        {
            odir->vn.nlink--;
            ndir->vn.nlink++;
            n->parent = ndir;
        }
        odir->vn.mtime = odir->vn.ctime = n->vn.ctime = now();
        __atomic_fetch_sub(&n->vn.refs, 1, __ATOMIC_RELAXED);
    }
    mutex_unlock(&lock);
    return err;
}

static void t_put(struct vnode *vn)
{
    mutex_lock(&lock);
    put_locked((struct tnode *)vn);
    mutex_unlock(&lock);
}

static int t_setattr(struct vnode *vn, uint32_t mode, uint32_t uid, uint32_t gid)
{
    mutex_lock(&lock);
    vn->mode = mode & 07777;
    vn->uid = uid;
    vn->gid = gid;
    vn->ctime = now();
    mutex_unlock(&lock);
    return 0;
}

static void t_space(struct vnode *node, struct vfs_space *out) // as large as the memory that is free
{
    (void)node;
    *out = (struct vfs_space){ PAGE_SIZE, pmm_usable_pages(), pmm_free_pages(), pmm_usable_pages(), pmm_free_pages() };
}

static const struct vnode_ops ops = { .space = t_space, .read = t_read, .write = t_write, .truncate = t_truncate, .lookup = t_lookup,
                                      .readdir = t_readdir, .create = t_create, .unlink = t_unlink, .put = t_put,
                                      .setattr = t_setattr, .rename = t_rename, .link = t_link,
                                      .symlink = t_symlink, .readlink = t_readlink };

struct vnode *tmpfs_file(uint32_t uid, uint32_t gid)
{
    struct tnode *n = node_new(0, VFS_FILE, 0600, uid, gid);
    n->vn.nlink = 0;
    n->vn.seals = SEALABLE;
    return &n->vn;
}

int64_t tmpfs_seal(struct vnode *v, uint32_t add)
{
    if (!(v->seals & SEALABLE) || (add & ~(uint32_t)(SEAL_SEAL | SEAL_SHRINK | SEAL_GROW | SEAL_WRITE)))
        return -EINVAL;
    mutex_lock(&lock);
    uint32_t old = v->seals;
    int64_t r = 0;
    if (add != 0 && (old & SEAL_SEAL))
        r = -EPERM;
    else
    {
        // mmap counts itself among the writers, then looks at the seals: one of the two sees the other
        __atomic_store_n(&v->seals, old | add, __ATOMIC_SEQ_CST);
        if ((add & SEAL_WRITE) && __atomic_load_n(&v->writers, __ATOMIC_SEQ_CST) > 0)
        {
            __atomic_store_n(&v->seals, old, __ATOMIC_SEQ_CST);
            r = -EBUSY;
        }
        else
            r = v->seals & ~SEALABLE;
    }
    mutex_unlock(&lock);
    return r;
}

struct vnode *tmpfs_new(uint32_t mode)
{
    struct tnode *root = node_new(vfs_new_dev(), VFS_DIR, mode, 0, 0);
    return &root->vn;
}
