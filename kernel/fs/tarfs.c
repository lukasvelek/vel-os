#include <stdint.h>
#include <stddef.h>
#include "fs/tarfs.h"
#include "core/kprintf.h"
#include "lib/string.h"
#include "mm/heap.h"

// The tree is built once at mount and never changes afterwards, so no lock is needed.

struct tarfs_node {
    struct vnode vn; // first, so a vnode * is a tarfs_node *
    char *name;
    size_t name_len;
    const uint8_t *data;
    struct tarfs_node *child, *next;
};

struct tar_header {
    char name[100];
    char mode[8], uid[8], gid[8];
    char size[12];
    char mtime[12];
    char checksum[8];
    char typeflag;
    char linkname[100];
    char magic[6];
    char version[2];
    char uname[32], gname[32];
    char devmajor[8], devminor[8];
    char prefix[155];
    char pad[12];
};

_Static_assert(sizeof(struct tar_header) == 512, "ustar header is one block");

static int64_t tarfs_read(struct vnode *node, uint64_t offset, void *buf, uint64_t len)
{
    struct tarfs_node *n = (struct tarfs_node *)node;

    if (offset >= node->size)
        return 0;
    if (len > node->size - offset)
        len = node->size - offset;

    memcpy(buf, n->data + offset, len);
    return len;
}

static struct vnode *tarfs_lookup(struct vnode *dir, const char *name, size_t len)
{
    for (struct tarfs_node *c = ((struct tarfs_node *)dir)->child; c; c = c->next)
        if (c->name_len == len && memcmp(c->name, name, len) == 0)
            return &c->vn;

    return NULL;
}

static int tarfs_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out)
{
    struct tarfs_node *c = ((struct tarfs_node *)dir)->child;

    while (c && index--)
        c = c->next;
    if (c == NULL)
        return -1;

    memcpy(out->name, c->name, c->name_len + 1);
    out->type = c->vn.type;
    return 0;
}

static const void *tarfs_data(struct vnode *node)
{
    return ((struct tarfs_node *)node)->data;
}

static const struct vnode_ops tarfs_ops = {
    .read = tarfs_read,
    .lookup = tarfs_lookup,
    .readdir = tarfs_readdir,
    .data = tarfs_data,
};

static struct tarfs_node *new_node(uint32_t type, const char *name, size_t len)
{
    struct tarfs_node *n = kmalloc(sizeof(*n));
    n->vn = (struct vnode){ .type = type, .size = 0, .ops = &tarfs_ops };
    n->name = kmalloc(len + 1);
    memcpy(n->name, name, len);
    n->name[len] = '\0';
    n->name_len = len;
    n->data = NULL;
    n->child = n->next = NULL;
    return n;
}

static uint64_t parse_octal(const char *s, size_t len)
{
    uint64_t v = 0;

    for (size_t i = 0; i < len && s[i] >= '0' && s[i] <= '7'; i++)
        v = v * 8 + (s[i] - '0');

    return v;
}

// finds or creates every directory on the way to path, and the last component as type
static struct tarfs_node *insert(struct tarfs_node *root, const char *path, uint32_t type)
{
    struct tarfs_node *dir = root;

    for (;;)
    {
        while (*path == '/')
            path++;

        size_t len = 0;
        while (path[len] && path[len] != '/')
            len++;

        const char *rest = path + len;
        while (*rest == '/')
            rest++;

        if (len == 0)
            return dir; // "./" or "/": the root itself
        if (len == 1 && path[0] == '.')
        {
            path = rest;
            continue;
        }

        uint32_t want = *rest ? VFS_DIR : type;
        struct tarfs_node *n = (struct tarfs_node *)tarfs_lookup(&dir->vn, path, len);

        if (n == NULL)
        {
            n = new_node(want, path, len);
            n->next = dir->child;
            dir->child = n;
        }
        else if (n->vn.type != want)
        {
            kprintf("initrd: '%s' is both a file and a directory, skipped\n", path);
            return NULL;
        }

        if (*rest == '\0')
            return n;

        dir = n;
        path = rest;
    }
}

struct vnode *tarfs_mount(const void *archive, uint64_t size)
{
    const uint8_t *base = archive;
    struct tarfs_node *root = new_node(VFS_DIR, "", 0);

    for (uint64_t off = 0; off + 512 <= size; )
    {
        const struct tar_header *h = (const struct tar_header *)(base + off);

        if (h->name[0] == '\0')
            break; // end-of-archive block

        if (memcmp(h->magic, "ustar", 5) != 0)
        {
            kprintf("initrd: bad header at offset %lu, stopped reading\n", off);
            break;
        }

        uint64_t file_size = parse_octal(h->size, sizeof(h->size));
        uint64_t data = off + 512;

        if (file_size > size - data)
        {
            kprintf("initrd: entry at offset %lu runs past the end, stopped reading\n", off);
            break;
        }

        // full path = prefix "/" name; neither field has to be NUL-terminated
        char path[sizeof(h->prefix) + 1 + sizeof(h->name) + 1];
        size_t plen = 0, nlen = 0;

        while (plen < sizeof(h->prefix) && h->prefix[plen])
            plen++;
        while (nlen < sizeof(h->name) && h->name[nlen])
            nlen++;

        memcpy(path, h->prefix, plen);
        path[plen] = '/';
        memcpy(path + plen + 1, h->name, nlen);
        path[plen + 1 + nlen] = '\0';

        switch (h->typeflag)
        {
            case '0': case '\0': case '7': // regular file (7: contiguous file, same thing here)
            {
                struct tarfs_node *n = insert(root, path, VFS_FILE);
                if (n)
                {
                    n->data = base + data;
                    n->vn.size = file_size;
                }
                break;
            }
            case '5':
                insert(root, path, VFS_DIR);
                break;
            default:
                // shortcut: links and device nodes are skipped; add symlinks when the VFS has them
                kprintf("initrd: '%s' has unsupported type '%c', skipped\n", path, h->typeflag);
                break;
        }

        off = data + (file_size + 511) / 512 * 512;
    }

    return &root->vn;
}
