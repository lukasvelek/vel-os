// ext2: superblock at byte 1024, block groups (bitmaps + inode table), inodes with 12 direct
// block pointers and single, double and triple indirect blocks, directories as lists of
// variable-length entries.
//
// One mutex per filesystem guards all of it and is held across disk I/O. Writes go straight
// through the block cache to the disk, so the on-disk image is consistent whenever no call is
// running; unmount only records that it was shut down cleanly. Free counts are kept right in
// the group descriptors and the primary superblock (backups are left alone, as Linux does).
#include <stdint.h>
#include <stdbool.h>
#include "fs/ext2.h"
#include "fs/pcache.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "drivers/rtc.h"
#include "lib/string.h"
#include "mm/heap.h"

#define EXT2_MAGIC      0xEF53
#define ROOT_INO        2
#define STATE_VALID     1       // s_state: cleanly unmounted
#define S_IFMT          0xF000
#define S_IFREG         0x8000
#define S_IFDIR         0x4000
#define S_IFLNK         0xA000
#define S_IFSOCK        0xC000
#define INDEX_FL        0x1000  // i_flags: htree directory index, which we don't keep up to date
#define FT_REG          1       // directory entry file types
#define FT_DIR          2
#define FT_SOCK         6
#define FT_SYMLINK      7

#define INCOMPAT_FILETYPE 0x0002   // directory entries carry the file type
#define RO_COMPAT_KNOWN   0x0003   // sparse superblocks, large files: nothing to do for either

// superblock fields (byte offsets)
#define SB_INODES_COUNT  0
#define SB_BLOCKS_COUNT  4
#define SB_FREE_BLOCKS   12
#define SB_FREE_INODES   16
#define SB_FIRST_DATA    20
#define SB_LOG_BLOCK     24
#define SB_BLOCKS_PER_G  32
#define SB_INODES_PER_G  40
#define SB_MTIME         44
#define SB_WTIME         48
#define SB_MNT_COUNT     52
#define SB_MAGIC         56
#define SB_STATE         58
#define SB_REV           76
#define SB_FIRST_INO     84
#define SB_INODE_SIZE    88
#define SB_INCOMPAT      96
#define SB_RO_COMPAT     100

// group descriptor fields (32 bytes each)
#define GD_BLOCK_BITMAP  0
#define GD_INODE_BITMAP  4
#define GD_INODE_TABLE   8
#define GD_FREE_BLOCKS   12
#define GD_FREE_INODES   14
#define GD_USED_DIRS     16

struct ext2_inode {
    uint16_t mode, uid;
    uint32_t size, atime, ctime, mtime, dtime;
    uint16_t gid, links;
    uint32_t blocks;        // in 512-byte units, indirect blocks included
    uint32_t flags, osd1;
    uint32_t block[15];     // 12 direct, then single, double and triple indirect
    uint32_t generation, file_acl, size_high, faddr;
    uint8_t osd2[12];
};
_Static_assert(sizeof(struct ext2_inode) == 128, "the revision 0 inode");

struct ext2_node;

struct ext2_fs {
    struct block_dev *dev;
    struct mutex lock;
    uint32_t bs;                // block size, bytes
    uint32_t ppb;               // block pointers per block
    uint32_t groups, blocks_per_group, inodes_per_group, inode_size, first_ino;
    uint32_t blocks_count, first_data_block, free_blocks, free_inodes;
    uint64_t gdt;               // byte offset of the group descriptor table
    bool filetype;              // directory entries carry the type
    bool readonly;              // unknown read-only features, or unmounted
    uint16_t mount_state;       // s_state when mounted: written back at unmount
    uint8_t *zero;              // one block of zeros
    struct ext2_node *nodes;    // the vnodes in use
    uint32_t devno;             // st_dev (vfs_new_dev)
};

struct ext2_node {
    struct vnode vn;            // first, so a vnode * is an ext2_node *
    struct ext2_fs *fs;
    uint32_t ino;
    struct ext2_inode in;       // the first 128 bytes of the on-disk inode
    struct ext2_node *next;
};

static const struct vnode_ops ext2_ops;

static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v); wr16(p + 2, v >> 16); }

static uint32_t now(void)
{
    return (uint32_t)(rtc_realtime_ns() / 1000000000);
}

// ---- disk access (any byte range, through the block cache) ----

static int disk_rw(struct ext2_fs *fs, uint64_t off, void *buf, uint64_t len, bool write)
{
    return block_access(fs->dev, off, buf, len, write) < 0 ? -EIO : 0;
}

static uint32_t get32(struct ext2_fs *fs, uint64_t off)
{
    uint8_t b[4] = { 0 };
    if (disk_rw(fs, off, b, 4, false) < 0)
        kprintf("ext2: %s: read error at byte %lu\n", fs->dev->name, off);
    return rd32(b);
}

// shortcut: bookkeeping writes (counts, bitmap bits) only log an I/O error; a fsck fixes what
// is left. Propagate them if disks start failing for real
static void put_bytes(struct ext2_fs *fs, uint64_t off, const void *b, uint64_t len)
{
    if (disk_rw(fs, off, (void *)b, len, true) < 0)
        kprintf("ext2: %s: write error at byte %lu\n", fs->dev->name, off);
}

static void put32(struct ext2_fs *fs, uint64_t off, uint32_t v)
{
    uint8_t b[4];
    wr32(b, v);
    put_bytes(fs, off, b, 4);
}

static uint64_t gd_off(struct ext2_fs *fs, uint32_t group, uint32_t field)
{
    return fs->gdt + (uint64_t)group * 32 + field;
}

// adds delta to a 16-bit group descriptor counter
static void gd_add(struct ext2_fs *fs, uint32_t group, uint32_t field, int delta)
{
    uint8_t b[2] = { 0 };
    disk_rw(fs, gd_off(fs, group, field), b, 2, false);
    wr16(b, rd16(b) + delta);
    put_bytes(fs, gd_off(fs, group, field), b, 2);
}

// ---- inodes and the vnode cache ----

static uint64_t inode_off(struct ext2_fs *fs, uint32_t ino)
{
    uint32_t group = (ino - 1) / fs->inodes_per_group, index = (ino - 1) % fs->inodes_per_group;
    return (uint64_t)get32(fs, gd_off(fs, group, GD_INODE_TABLE)) * fs->bs + (uint64_t)index * fs->inode_size;
}

// the vnode's stat fields from the inode
static void sync_stat(struct ext2_node *n)
{
    n->vn.dev = n->fs->devno;
    n->vn.ino = n->ino;
    n->vn.nlink = n->in.links;
    n->vn.atime = n->in.atime;
    n->vn.mtime = n->in.mtime;
    n->vn.ctime = n->in.ctime;
}

static void write_inode(struct ext2_node *n)
{
    sync_stat(n);
    put_bytes(n->fs, inode_off(n->fs, n->ino), &n->in, sizeof(n->in));
}

// the vnode's mode and owner from the inode (Linux keeps the ids' high 16 bits in osd2)
static void load_attrs(struct ext2_node *n)
{
    sync_stat(n);
    n->vn.mode = n->in.mode & 07777;
    n->vn.uid = n->in.uid | (uint32_t)rd16(n->in.osd2 + 4) << 16;
    n->vn.gid = n->in.gid | (uint32_t)rd16(n->in.osd2 + 6) << 16;
}

// sets mode (permission bits) and owner in the inode and the vnode; the caller writes the inode
static void store_attrs(struct ext2_node *n, uint32_t mode, uint32_t uid, uint32_t gid)
{
    n->in.mode = (n->in.mode & S_IFMT) | (mode & 07777);
    n->in.uid = (uint16_t)uid;
    n->in.gid = (uint16_t)gid;
    wr16(n->in.osd2 + 4, (uint16_t)(uid >> 16));
    wr16(n->in.osd2 + 6, (uint16_t)(gid >> 16));
    load_attrs(n);
}

static uint32_t vfs_type(uint16_t mode)
{
    uint16_t t = mode & S_IFMT;
    return t == S_IFDIR ? VFS_DIR : t == S_IFREG ? VFS_FILE : t == S_IFLNK ? VFS_LINK : t == S_IFSOCK ? VFS_SOCK : 0;
}

// the directory entry file type for n
static uint8_t file_type(const struct ext2_node *n)
{
    return n->vn.type == VFS_DIR ? FT_DIR : n->vn.type == VFS_LINK ? FT_SYMLINK : n->vn.type == VFS_SOCK ? FT_SOCK : FT_REG;
}

static void set_size(struct ext2_node *n, uint64_t size)
{
    n->in.size = (uint32_t)size;
    if (n->vn.type == VFS_FILE)
        n->in.size_high = (uint32_t)(size >> 32);
    n->vn.size = size;
}

// the vnode for ino, with a reference (lock held); NULL on a read error or a bad number
static struct ext2_node *get_node(struct ext2_fs *fs, uint32_t ino)
{
    if (ino == 0 || ino > fs->inodes_per_group * fs->groups)
        return NULL;
    for (struct ext2_node *n = fs->nodes; n != NULL; n = n->next)
    {
        if (n->ino == ino)
        {
            __atomic_fetch_add(&n->vn.refs, 1, __ATOMIC_RELAXED);
            return n;
        }
    }

    struct ext2_node *n = kmalloc(sizeof(*n));
    if (disk_rw(fs, inode_off(fs, ino), &n->in, sizeof(n->in), false) < 0)
    {
        kfree(n);
        return NULL;
    }
    n->vn = (struct vnode){ .type = vfs_type(n->in.mode), .refs = 1, .ops = &ext2_ops };
    n->vn.size = n->in.size | (n->vn.type == VFS_FILE ? (uint64_t)n->in.size_high << 32 : 0);
    n->fs = fs;
    n->ino = ino;
    load_attrs(n);
    n->next = fs->nodes;
    fs->nodes = n;
    return n;
}

// ---- allocation ----

// Sets the first clear bit among the first count of the bitmap at block bitmap; -1 if none.
static int64_t take_bit(struct ext2_fs *fs, uint32_t bitmap, uint32_t count)
{
    uint8_t *map = kmalloc(fs->bs);
    int64_t found = -1;

    if (disk_rw(fs, (uint64_t)bitmap * fs->bs, map, fs->bs, false) == 0)
    {
        for (uint32_t i = 0; i < count && i < fs->bs * 8; i++)
        {
            if (!(map[i / 8] & (1 << (i % 8))))
            {
                map[i / 8] |= 1 << (i % 8);
                put_bytes(fs, (uint64_t)bitmap * fs->bs + i / 8, &map[i / 8], 1);
                found = i;
                break;
            }
        }
    }
    kfree(map);
    return found;
}

static void clear_bit(struct ext2_fs *fs, uint32_t bitmap, uint32_t bit)
{
    uint64_t off = (uint64_t)bitmap * fs->bs + bit / 8;
    uint8_t b = 0;
    disk_rw(fs, off, &b, 1, false);
    if (!(b & (1 << (bit % 8))))
        kprintf("ext2: %s: freeing a free bit %u of bitmap %u\n", fs->dev->name, bit, bitmap);
    b &= ~(1 << (bit % 8));
    put_bytes(fs, off, &b, 1);
}

// a free block, zeroed on disk, preferably in group goal; 0 if the disk is full
static uint32_t alloc_block(struct ext2_fs *fs, uint32_t goal)
{
    if (fs->free_blocks == 0)
        return 0;
    for (uint32_t i = 0; i < fs->groups; i++)
    {
        uint32_t g = (goal + i) % fs->groups;
        uint8_t b[2] = { 0 };
        disk_rw(fs, gd_off(fs, g, GD_FREE_BLOCKS), b, 2, false);
        if (rd16(b) == 0)
            continue;

        uint32_t first = fs->first_data_block + g * fs->blocks_per_group;
        uint32_t count = fs->blocks_count - first < fs->blocks_per_group ? fs->blocks_count - first : fs->blocks_per_group;
        int64_t bit = take_bit(fs, get32(fs, gd_off(fs, g, GD_BLOCK_BITMAP)), count);
        if (bit < 0)
            continue; // the count disagreed with the bitmap

        gd_add(fs, g, GD_FREE_BLOCKS, -1);
        put32(fs, 1024 + SB_FREE_BLOCKS, --fs->free_blocks);
        uint32_t blk = first + (uint32_t)bit;
        put_bytes(fs, (uint64_t)blk * fs->bs, fs->zero, fs->bs);
        return blk;
    }
    return 0;
}

static void free_block(struct ext2_fs *fs, uint32_t blk)
{
    uint32_t g = (blk - fs->first_data_block) / fs->blocks_per_group;
    clear_bit(fs, get32(fs, gd_off(fs, g, GD_BLOCK_BITMAP)), (blk - fs->first_data_block) % fs->blocks_per_group);
    gd_add(fs, g, GD_FREE_BLOCKS, 1);
    put32(fs, 1024 + SB_FREE_BLOCKS, ++fs->free_blocks);
}

// a free inode number, preferably in group goal; 0 if there is none
static uint32_t alloc_inode(struct ext2_fs *fs, uint32_t goal, bool dir)
{
    if (fs->free_inodes == 0)
        return 0;
    for (uint32_t i = 0; i < fs->groups; i++)
    {
        uint32_t g = (goal + i) % fs->groups;
        uint8_t b[2] = { 0 };
        disk_rw(fs, gd_off(fs, g, GD_FREE_INODES), b, 2, false);
        if (rd16(b) == 0)
            continue;

        int64_t bit = take_bit(fs, get32(fs, gd_off(fs, g, GD_INODE_BITMAP)), fs->inodes_per_group);
        if (bit < 0)
            continue;
        gd_add(fs, g, GD_FREE_INODES, -1);
        if (dir)
            gd_add(fs, g, GD_USED_DIRS, 1);
        put32(fs, 1024 + SB_FREE_INODES, --fs->free_inodes);
        return g * fs->inodes_per_group + (uint32_t)bit + 1;
    }
    return 0;
}

static void free_inode(struct ext2_fs *fs, uint32_t ino, bool dir)
{
    uint32_t g = (ino - 1) / fs->inodes_per_group;
    clear_bit(fs, get32(fs, gd_off(fs, g, GD_INODE_BITMAP)), (ino - 1) % fs->inodes_per_group);
    gd_add(fs, g, GD_FREE_INODES, 1);
    if (dir)
        gd_add(fs, g, GD_USED_DIRS, -1);
    put32(fs, 1024 + SB_FREE_INODES, ++fs->free_inodes);
}

// ---- file blocks ----

// The disk block holding file block fb of n: 0 for a hole, -errno on failure. With alloc,
// holes (and the indirect blocks on the way) are filled with new zeroed blocks; the caller
// writes the inode afterwards.
static int64_t bmap(struct ext2_node *n, uint64_t fb, bool alloc)
{
    struct ext2_fs *fs = n->fs;
    uint64_t ppb = fs->ppb;
    uint32_t idx[4];
    int depth;

    if (fb < 12)
        depth = 0, idx[0] = fb;
    else if ((fb -= 12) < ppb)
        depth = 1, idx[0] = 12, idx[1] = fb;
    else if ((fb -= ppb) < ppb * ppb)
        depth = 2, idx[0] = 13, idx[1] = fb / ppb, idx[2] = fb % ppb;
    else if ((fb -= ppb * ppb) < ppb * ppb * ppb)
        depth = 3, idx[0] = 14, idx[1] = fb / (ppb * ppb), idx[2] = fb / ppb % ppb, idx[3] = fb % ppb;
    else
        return -EFBIG;

    uint32_t goal = (n->ino - 1) / fs->inodes_per_group;
    uint32_t blk = n->in.block[idx[0]];
    if (blk == 0)
    {
        if (!alloc)
            return 0;
        if ((blk = alloc_block(fs, goal)) == 0)
            return -ENOSPC;
        n->in.block[idx[0]] = blk;
        n->in.blocks += fs->bs / 512;
    }

    for (int level = 1; level <= depth; level++)
    {
        uint64_t slot = (uint64_t)blk * fs->bs + idx[level] * 4;
        uint32_t next = get32(fs, slot);
        if (next == 0)
        {
            if (!alloc)
                return 0;
            if ((next = alloc_block(fs, goal)) == 0)
                return -ENOSPC;
            put32(fs, slot, next);
            n->in.blocks += fs->bs / 512;
        }
        blk = next;
    }
    return blk;
}

// Frees the blocks under *slot that hold file blocks >= from. The tree under *slot has depth
// levels of indirect blocks and covers file blocks [base, base + ppb^depth); *slot becomes 0
// when all of it goes.
static void free_tree(struct ext2_node *n, uint32_t *slot, int depth, uint64_t base, uint64_t from)
{
    struct ext2_fs *fs = n->fs;
    uint64_t span = 1;
    for (int i = 0; i < depth; i++)
        span *= fs->ppb;
    if (*slot == 0 || base + span <= from)
        return;

    if (depth > 0)
    {
        uint64_t child = span / fs->ppb;
        for (uint32_t i = 0; i < fs->ppb; i++)
        {
            if (base + (i + 1) * child <= from)
                continue;
            uint64_t at = (uint64_t)*slot * fs->bs + i * 4;
            uint32_t c = get32(fs, at), was = c;
            free_tree(n, &c, depth - 1, base + i * child, from);
            if (c != was && base < from)
                put32(fs, at, c); // this indirect block stays: record the hole
        }
    }

    if (base >= from)
    {
        free_block(fs, *slot);
        n->in.blocks -= fs->bs / 512;
        *slot = 0;
    }
}

static int truncate_locked(struct ext2_node *n, uint64_t size)
{
    struct ext2_fs *fs = n->fs;
    uint64_t ppb = fs->ppb;

    if (size < n->vn.size)
    {
        uint64_t from = (size + fs->bs - 1) / fs->bs;
        for (int i = 0; i < 12; i++)
            free_tree(n, &n->in.block[i], 0, i, from);
        free_tree(n, &n->in.block[12], 1, 12, from);
        free_tree(n, &n->in.block[13], 2, 12 + ppb, from);
        free_tree(n, &n->in.block[14], 3, 12 + ppb + ppb * ppb, from);

        // the rest of the last block must read as zeros if the file grows again
        if (size % fs->bs != 0)
        {
            int64_t blk = bmap(n, size / fs->bs, false);
            if (blk > 0)
                put_bytes(fs, (uint64_t)blk * fs->bs + size % fs->bs, fs->zero, fs->bs - size % fs->bs);
        }
    }
    set_size(n, size);
    n->in.mtime = n->in.ctime = now();
    write_inode(n);
    return 0;
}

// called with the lock held when the last reference goes
static void put_locked(struct ext2_node *n)
{
    if (__atomic_sub_fetch(&n->vn.refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;

    struct ext2_fs *fs = n->fs;
    struct ext2_node **p = &fs->nodes;
    while (*p != n)
        p = &(*p)->next;
    *p = n->next;

    if (n->in.links == 0 && !fs->readonly)
    {
        // unlinked while open: the inode and its blocks go now. Fast symlinks and devices
        // keep no blocks (i_blocks 0), so their i_block is not read as block numbers.
        if (n->in.blocks != 0)
            truncate_locked(n, 0);
        n->in.dtime = now();
        write_inode(n);
        free_inode(fs, n->ino, (n->in.mode & S_IFMT) == S_IFDIR);
    }
    pcache_free(&n->vn);
    kfree(n);
}

// ---- directories ----

struct entry {
    uint32_t ino;
    uint16_t rec;       // bytes to the next entry
    uint8_t nlen, type;
    const char *name;
};

// the entry at pos of a directory block; false if it is broken
static bool parse_entry(struct ext2_fs *fs, const uint8_t *blk, uint32_t pos, struct entry *e)
{
    if (pos + 8 > fs->bs)
        return false;
    e->ino = rd32(blk + pos);
    e->rec = rd16(blk + pos + 4);
    e->nlen = blk[pos + 6];
    e->type = blk[pos + 7];
    e->name = (const char *)blk + pos + 8;
    return e->rec >= 8 && e->rec % 4 == 0 && pos + e->rec <= fs->bs && 8u + e->nlen <= e->rec;
}

static uint32_t entry_size(uint32_t nlen)
{
    return (8 + nlen + 3) & ~3u;
}

static bool is_dot(const struct entry *e)
{
    return (e->nlen == 1 && e->name[0] == '.') || (e->nlen == 2 && e->name[0] == '.' && e->name[1] == '.');
}

// Where a directory entry is: file block, its disk block, byte position, and the position of
// the entry before it in the block (-1 if it is the first).
struct where {
    uint64_t fb;
    uint32_t blk, pos;
    int64_t prev;
};

// Walks dir's entries, calling fn on each live one until it returns true. buf is a block
// buffer; the entry fn stopped at stays in it. 1 if fn stopped, 0 if not, -errno.
static int walk(struct ext2_node *dir, uint8_t *buf, bool (*fn)(struct entry *e, void *arg), void *arg, struct where *w)
{
    struct ext2_fs *fs = dir->fs;

    for (uint64_t fb = 0; fb < dir->vn.size / fs->bs; fb++)
    {
        int64_t blk = bmap(dir, fb, false);
        if (blk < 0)
            return (int)blk;
        if (blk == 0)
            continue;
        if (disk_rw(fs, (uint64_t)blk * fs->bs, buf, fs->bs, false) < 0)
            return -EIO;

        int64_t prev = -1;
        struct entry e;
        for (uint32_t pos = 0; pos < fs->bs; prev = pos, pos += e.rec)
        {
            if (!parse_entry(fs, buf, pos, &e))
            {
                kprintf("ext2: %s: broken entry in directory inode %u\n", fs->dev->name, dir->ino);
                return -EIO;
            }
            if (e.ino != 0 && fn(&e, arg))
            {
                if (w != NULL)
                    *w = (struct where){ fb, (uint32_t)blk, pos, prev };
                return 1;
            }
        }
    }
    return 0;
}

struct name_arg { const char *name; size_t len; uint32_t ino; };

static bool match_name(struct entry *e, void *arg)
{
    struct name_arg *a = arg;
    if (e->nlen != a->len || memcmp(e->name, a->name, a->len) != 0)
        return false;
    a->ino = e->ino;
    return true;
}

// name's inode number in dir (and where its entry is); -ENOENT
static int64_t find(struct ext2_node *dir, const char *name, size_t len, struct where *w)
{
    uint8_t *buf = kmalloc(dir->fs->bs);
    struct name_arg a = { name, len, 0 };
    int r = walk(dir, buf, match_name, &a, w);
    kfree(buf);
    return r < 0 ? r : r == 0 ? -ENOENT : (int64_t)a.ino;
}

static bool not_dot(struct entry *e, void *arg)
{
    (void)arg;
    return !is_dot(e);
}

static bool dir_empty(struct ext2_node *dir)
{
    uint8_t *buf = kmalloc(dir->fs->bs);
    int r = walk(dir, buf, not_dot, NULL, NULL);
    kfree(buf);
    return r == 0;
}

// the directory was changed: its htree index (if any) is stale now
static void dir_changed(struct ext2_node *dir)
{
    dir->in.flags &= ~INDEX_FL;
    dir->in.mtime = dir->in.ctime = now();
    write_inode(dir);
}

static int add_entry(struct ext2_node *dir, const char *name, size_t len, uint32_t ino, uint8_t type)
{
    struct ext2_fs *fs = dir->fs;
    uint32_t need = entry_size(len);
    uint8_t *buf = kmalloc(fs->bs);
    int err = 0;
    uint64_t blocks = dir->vn.size / fs->bs;
    uint64_t fb;
    int64_t blk = 0;
    uint32_t at = 0, rec = 0;

    // room in an existing block: a free entry, or the slack after a live one
    for (fb = 0; fb < blocks && rec == 0; fb++)
    {
        if ((blk = bmap(dir, fb, false)) <= 0)
            continue;
        if (disk_rw(fs, (uint64_t)blk * fs->bs, buf, fs->bs, false) < 0)
        {
            err = -EIO;
            goto out;
        }
        struct entry e;
        for (uint32_t pos = 0; pos < fs->bs; pos += e.rec)
        {
            if (!parse_entry(fs, buf, pos, &e))
            {
                err = -EIO;
                goto out;
            }
            uint32_t used = e.ino != 0 ? entry_size(e.nlen) : 0;
            if (e.rec - used >= need)
            {
                if (used != 0)
                    wr16(buf + pos + 4, used);
                at = pos + used;
                rec = e.rec - used;
                break;
            }
        }
    }

    if (rec == 0)
    {
        // a new block at the end
        if ((blk = bmap(dir, blocks, true)) <= 0)
        {
            err = blk < 0 ? (int)blk : -ENOSPC;
            write_inode(dir); // bmap may have allocated an indirect block
            goto out;
        }
        memset(buf, 0, fs->bs);
        at = 0;
        rec = fs->bs;
        set_size(dir, dir->vn.size + fs->bs);
    }

    wr32(buf + at, ino);
    wr16(buf + at + 4, rec);
    buf[at + 6] = len;
    buf[at + 7] = fs->filetype ? type : 0;
    memcpy(buf + at + 8, name, len);
    if (disk_rw(fs, (uint64_t)blk * fs->bs, buf, fs->bs, true) < 0)
        err = -EIO;
    dir_changed(dir);
out:
    kfree(buf);
    return err;
}

static int remove_entry(struct ext2_node *dir, const struct where *w)
{
    struct ext2_fs *fs = dir->fs;
    uint8_t *buf = kmalloc(fs->bs);
    int err = disk_rw(fs, (uint64_t)w->blk * fs->bs, buf, fs->bs, false);
    if (err == 0)
    {
        if (w->prev >= 0) // the previous entry takes over the space
            wr16(buf + w->prev + 4, rd16(buf + w->prev + 4) + rd16(buf + w->pos + 4));
        else
            wr32(buf + w->pos, 0);
        err = disk_rw(fs, (uint64_t)w->blk * fs->bs, buf, fs->bs, true);
    }
    kfree(buf);
    dir_changed(dir);
    return err;
}

// ---- vnode ops ----

static int64_t ext2_read(struct vnode *vn, uint64_t off, void *buf, uint64_t len)
{
    struct ext2_node *n = (struct ext2_node *)vn;
    struct ext2_fs *fs = n->fs;
    uint64_t done = 0;
    int64_t err = 0;

    mutex_lock(&fs->lock);
    if (off < vn->size)
    {
        if (len > vn->size - off)
            len = vn->size - off;
        while (done < len)
        {
            uint64_t at = off + done, in = at % fs->bs;
            uint64_t chunk = fs->bs - in < len - done ? fs->bs - in : len - done;
            int64_t blk = bmap(n, at / fs->bs, false);
            if (blk < 0 || (blk > 0 && disk_rw(fs, (uint64_t)blk * fs->bs + in, (uint8_t *)buf + done, chunk, false) < 0))
            {
                err = blk < 0 ? blk : -EIO;
                break;
            }
            if (blk == 0)
                memset((uint8_t *)buf + done, 0, chunk);
            done += chunk;
        }
    }
    mutex_unlock(&fs->lock);
    return done > 0 ? (int64_t)done : err;
}

// writes with the lock held
static int64_t write_locked(struct ext2_node *n, uint64_t off, const void *buf, uint64_t len)
{
    struct vnode *vn = &n->vn;
    struct ext2_fs *fs = n->fs;
    uint64_t done = 0;
    int64_t err = 0;

    while (done < len)
    {
        uint64_t at = off + done, in = at % fs->bs;
        uint64_t chunk = fs->bs - in < len - done ? fs->bs - in : len - done;
        int64_t blk = bmap(n, at / fs->bs, true);
        if (blk <= 0 || disk_rw(fs, (uint64_t)blk * fs->bs + in, (uint8_t *)buf + done, chunk, true) < 0)
        {
            err = blk < 0 ? blk : blk == 0 ? -ENOSPC : -EIO;
            break;
        }
        done += chunk;
    }
    if (off + done > vn->size)
        set_size(n, off + done);
    if (done > 0)
        n->in.mtime = n->in.ctime = now();
    write_inode(n); // also for blocks allocated before a failure
    return done > 0 ? (int64_t)done : err;
}

static int64_t ext2_write(struct vnode *vn, uint64_t off, const void *buf, uint64_t len)
{
    struct ext2_node *n = (struct ext2_node *)vn;
    mutex_lock(&n->fs->lock);
    int64_t r = n->fs->readonly ? -EROFS : write_locked(n, off, buf, len);
    mutex_unlock(&n->fs->lock);
    return r;
}

static int ext2_truncate(struct vnode *vn, uint64_t size)
{
    struct ext2_node *n = (struct ext2_node *)vn;
    mutex_lock(&n->fs->lock);
    int err = n->fs->readonly ? -EROFS : truncate_locked(n, size);
    mutex_unlock(&n->fs->lock);
    return err;
}

static struct vnode *ext2_lookup(struct vnode *vn, const char *name, size_t len)
{
    struct ext2_node *dir = (struct ext2_node *)vn;
    mutex_lock(&dir->fs->lock);
    int64_t ino = find(dir, name, len, NULL);
    struct ext2_node *n = ino > 0 ? get_node(dir->fs, (uint32_t)ino) : NULL;
    if (n != NULL && n->vn.type == 0)
    {
        // shortcut: devices and fifos are listed but can't be opened; add them when a program
        // needs one
        put_locked(n);
        n = NULL;
    }
    mutex_unlock(&dir->fs->lock);
    return n != NULL ? &n->vn : NULL;
}

struct index_arg { uint64_t index; struct entry found; };

static bool nth_entry(struct entry *e, void *arg)
{
    struct index_arg *a = arg;
    if (is_dot(e) || a->index-- != 0)
        return false;
    a->found = *e;
    return true;
}

// shortcut: walks from the start for every entry, so listing is quadratic; fine for small
// directories, keep a position in the open file if big ones show up
static int ext2_readdir(struct vnode *vn, uint64_t index, struct vfs_dirent *out)
{
    struct ext2_node *dir = (struct ext2_node *)vn;
    struct ext2_fs *fs = dir->fs;
    uint8_t *buf = kmalloc(fs->bs);
    struct index_arg a = { .index = index };

    mutex_lock(&fs->lock);
    int r = walk(dir, buf, nth_entry, &a, NULL);
    if (r == 1)
    {
        memcpy(out->name, a.found.name, a.found.nlen); // still in buf
        out->name[a.found.nlen] = '\0';
        if (fs->filetype)
            out->type = a.found.type == FT_DIR ? VFS_DIR : a.found.type == FT_SYMLINK ? VFS_LINK
                      : a.found.type == FT_SOCK ? VFS_SOCK : VFS_FILE;
        else
        {
            struct ext2_node *n = get_node(fs, a.found.ino);
            out->type = n != NULL && n->vn.type != 0 ? n->vn.type : VFS_FILE;
            if (n != NULL)
                put_locked(n);
        }
    }
    mutex_unlock(&fs->lock);
    kfree(buf);
    return r == 1 ? 0 : -1;
}

// a file, a directory, or a symlink holding target[0..tlen)
static int create(struct vnode *vn, const char *name, size_t len, uint32_t type, uint32_t mode,
                  uint32_t uid, uint32_t gid, const char *target, size_t tlen, struct vnode **out)
{
    struct ext2_node *dir = (struct ext2_node *)vn;
    struct ext2_fs *fs = dir->fs;
    bool is_dir = type == VFS_DIR;
    int err = 0;

    mutex_lock(&fs->lock);
    int64_t found = find(dir, name, len, NULL);
    if (fs->readonly)
        err = -EROFS;
    else if (dir->in.links == 0)
        err = -ENOENT; // removed while we held it
    else if (found != -ENOENT)
        err = found < 0 ? (int)found : -EEXIST;
    if (err < 0)
    {
        mutex_unlock(&fs->lock);
        return err;
    }

    uint32_t ino = alloc_inode(fs, (dir->ino - 1) / fs->inodes_per_group, is_dir);
    if (ino == 0)
    {
        mutex_unlock(&fs->lock);
        return -ENOSPC;
    }

    // a fresh inode: zero the whole on-disk slot, then fill in the part we know
    uint64_t at = inode_off(fs, ino);
    put_bytes(fs, at, fs->zero, fs->inode_size);
    struct ext2_node *n = kmalloc(sizeof(*n));
    uint32_t t = now();
    n->in = (struct ext2_inode){ .mode = is_dir ? S_IFDIR : type == VFS_LINK ? S_IFLNK : type == VFS_SOCK ? S_IFSOCK : S_IFREG,
                                 .links = is_dir ? 2 : 1, .atime = t, .ctime = t, .mtime = t };
    n->vn = (struct vnode){ .type = type, .size = 0, .refs = 1, .ops = &ext2_ops };
    n->fs = fs;
    n->ino = ino;
    store_attrs(n, mode, uid, gid);
    n->next = fs->nodes;
    fs->nodes = n;

    if (is_dir)
    {
        // "." and ".." in the first block
        int64_t blk = bmap(n, 0, true);
        if (blk > 0)
        {
            uint8_t *buf = kmalloc(fs->bs);
            memset(buf, 0, fs->bs);
            wr32(buf, ino);
            wr16(buf + 4, 12);
            buf[6] = 1;
            buf[7] = fs->filetype ? FT_DIR : 0;
            buf[8] = '.';
            wr32(buf + 12, dir->ino);
            wr16(buf + 16, fs->bs - 12);
            buf[18] = 2;
            buf[19] = fs->filetype ? FT_DIR : 0;
            buf[20] = buf[21] = '.';
            err = disk_rw(fs, (uint64_t)blk * fs->bs, buf, fs->bs, true);
            kfree(buf);
            set_size(n, fs->bs);
        }
        else
            err = blk < 0 ? (int)blk : -ENOSPC;
    }
    write_inode(n);
    if (type == VFS_LINK && tlen < sizeof(n->in.block))
    {
        // a fast symlink: the target in i_block, no blocks
        memcpy(n->in.block, target, tlen);
        set_size(n, tlen);
        write_inode(n);
    }
    else if (type == VFS_LINK)
    {
        int64_t w = write_locked(n, 0, target, tlen);
        err = w == (int64_t)tlen ? 0 : w < 0 ? (int)w : -ENOSPC;
    }

    if (err == 0)
        err = add_entry(dir, name, len, ino, file_type(n));
    if (err == 0 && is_dir)
    {
        dir->in.links++; // the new ".."
        write_inode(dir);
    }
    if (err < 0)
    {
        n->in.links = 0; // put_locked frees it
        put_locked(n);
    }
    else if (out != NULL)
        *out = &n->vn;
    else
        put_locked(n);
    mutex_unlock(&fs->lock);
    return err;
}

static int ext2_create(struct vnode *vn, const char *name, size_t len, uint32_t type, uint32_t mode,
                       uint32_t uid, uint32_t gid, struct vnode **out)
{
    if (type != VFS_FILE && type != VFS_DIR && type != VFS_SOCK)
        return -EINVAL;
    return create(vn, name, len, type, mode, uid, gid, NULL, 0, out);
}

static int ext2_symlink(struct vnode *vn, const char *name, size_t len, const char *target, size_t tlen,
                        uint32_t uid, uint32_t gid)
{
    return create(vn, name, len, VFS_LINK, 0777, uid, gid, target, tlen, NULL);
}

// a fast symlink keeps its target in i_block (an extended attribute block may still count in i_blocks)
static bool fast_symlink(struct ext2_node *n)
{
    return n->in.blocks == (n->in.file_acl != 0 ? n->fs->bs / 512 : 0);
}

static int64_t ext2_readlink(struct vnode *vn, char *buf, uint64_t size)
{
    struct ext2_node *n = (struct ext2_node *)vn;
    uint64_t len = vn->size < size ? vn->size : size;
    if (!fast_symlink(n))
        return ext2_read(vn, 0, buf, len);
    if (len > sizeof(n->in.block))
        return -EIO;
    memcpy(buf, n->in.block, len);
    return (int64_t)len;
}

static int ext2_link(struct vnode *dir_vn, const char *name, size_t len, struct vnode *vn)
{
    struct ext2_node *dir = (struct ext2_node *)dir_vn, *n = (struct ext2_node *)vn;
    struct ext2_fs *fs = dir->fs;
    int err = 0;

    mutex_lock(&fs->lock);
    int64_t found = find(dir, name, len, NULL);
    if (fs->readonly)
        err = -EROFS;
    else if (dir->in.links == 0 || n->in.links == 0)
        err = -ENOENT; // removed while we held them
    else if (found != -ENOENT)
        err = found < 0 ? (int)found : -EEXIST;
    else if (n->in.links >= 65000) // ext2's limit
        err = -EMLINK;
    if (err == 0)
        err = add_entry(dir, name, len, n->ino, file_type(n));
    if (err == 0)
    {
        n->in.links++;
        n->in.ctime = now();
        write_inode(n);
    }
    mutex_unlock(&fs->lock);
    return err;
}

static int ext2_unlink(struct vnode *vn, const char *name, size_t len, bool want_dir)
{
    struct ext2_node *dir = (struct ext2_node *)vn;
    struct ext2_fs *fs = dir->fs;
    struct where w;
    int err = 0;

    mutex_lock(&fs->lock);
    int64_t ino = find(dir, name, len, &w);
    struct ext2_node *n = ino > 0 ? get_node(fs, (uint32_t)ino) : NULL;
    if (fs->readonly)
        err = -EROFS;
    else if (ino < 0)
        err = (int)ino;
    else if (n == NULL)
        err = -EIO;
    else if (want_dir && n->vn.type != VFS_DIR)
        err = -ENOTDIR;
    else if (!want_dir && n->vn.type == VFS_DIR)
        err = -EISDIR;
    else if (want_dir && !dir_empty(n))
        err = -ENOTEMPTY;

    if (err == 0)
        err = remove_entry(dir, &w);
    if (err == 0)
    {
        if (n->vn.type == VFS_DIR)
        {
            n->in.links = 0;    // its entry and its own "."
            dir->in.links--;    // its ".."
            write_inode(dir);
        }
        else
            n->in.links--;
        n->in.ctime = now();
        write_inode(n);
    }
    if (n != NULL)
        put_locked(n); // frees it now unless it is still open
    mutex_unlock(&fs->lock);
    return err;
}

// points the directory entry at w to ino (of file type type)
static int set_entry(struct ext2_node *dir, const struct where *w, uint32_t ino, uint8_t type)
{
    struct ext2_fs *fs = dir->fs;
    uint8_t *buf = kmalloc(fs->bs);
    int err = disk_rw(fs, (uint64_t)w->blk * fs->bs, buf, fs->bs, false);
    if (err == 0)
    {
        wr32(buf + w->pos, ino);
        if (fs->filetype)
            buf[w->pos + 7] = type;
        err = disk_rw(fs, (uint64_t)w->blk * fs->bs, buf, fs->bs, true);
    }
    kfree(buf);
    dir_changed(dir);
    return err;
}

static int ext2_rename(struct vnode *odir_vn, const char *oname, size_t olen,
                       struct vnode *ndir_vn, const char *nname, size_t nlen)
{
    struct ext2_node *odir = (struct ext2_node *)odir_vn, *ndir = (struct ext2_node *)ndir_vn;
    struct ext2_fs *fs = odir->fs;
    struct where w;
    int err = 0;

    mutex_lock(&fs->lock);
    int64_t ino = find(odir, oname, olen, NULL);
    int64_t target = find(ndir, nname, nlen, &w);
    struct ext2_node *n = ino > 0 ? get_node(fs, (uint32_t)ino) : NULL;
    struct ext2_node *t = target > 0 ? get_node(fs, (uint32_t)target) : NULL;
    bool is_dir = n != NULL && n->vn.type == VFS_DIR;
    uint8_t type = n != NULL ? file_type(n) : FT_REG;

    if (fs->readonly)
        err = -EROFS;
    else if (ino < 0 || (target < 0 && target != -ENOENT))
        err = ino < 0 ? (int)ino : (int)target;
    else if (n == NULL || (target > 0 && t == NULL))
        err = -EIO;
    else if (ndir->in.links == 0)
        err = -ENOENT; // removed while we held it
    else if (t != NULL && is_dir && !dir_empty(t))
        err = -ENOTEMPTY;

    if (err == 0 && ino != target)
    {
        // the new name first: a crash in between leaves the file with two names, never none
        err = t != NULL ? set_entry(ndir, &w, (uint32_t)ino, type) : add_entry(ndir, nname, nlen, (uint32_t)ino, type);
        if (err == 0 && t != NULL)
        {
            if (is_dir)
            {
                t->in.links = 0;    // its entry and its own "."
                ndir->in.links--;   // its ".."
                write_inode(ndir);
            }
            else
                t->in.links--;
            t->in.ctime = now();
            write_inode(t);
        }
        // the old entry, found again: adding the new one may have moved it within the block
        if (err == 0)
            err = find(odir, oname, olen, &w) > 0 ? remove_entry(odir, &w) : -EIO;
        if (err == 0 && is_dir && odir != ndir)
        {
            err = find(n, "..", 2, &w) > 0 ? set_entry(n, &w, ndir->ino, FT_DIR) : -EIO;
            odir->in.links--;
            write_inode(odir);
            ndir->in.links++;
            write_inode(ndir);
        }
        n->in.ctime = now();
        write_inode(n);
    }
    if (t != NULL)
        put_locked(t); // frees a replaced file now unless it is still open
    if (n != NULL)
        put_locked(n);
    mutex_unlock(&fs->lock);
    return err;
}

static void ext2_put(struct vnode *vn)
{
    struct ext2_node *n = (struct ext2_node *)vn;
    struct ext2_fs *fs = n->fs;
    mutex_lock(&fs->lock);
    put_locked(n);
    mutex_unlock(&fs->lock);
}

static int ext2_setattr(struct vnode *vn, uint32_t mode, uint32_t uid, uint32_t gid)
{
    struct ext2_node *n = (struct ext2_node *)vn;
    mutex_lock(&n->fs->lock);
    int err = n->fs->readonly ? -EROFS : 0;
    if (err == 0)
    {
        store_attrs(n, mode, uid, gid);
        n->in.ctime = now();
        write_inode(n);
    }
    mutex_unlock(&n->fs->lock);
    return err;
}

static void ext2_unmount(struct vnode *root)
{
    struct ext2_fs *fs = ((struct ext2_node *)root)->fs;
    mutex_lock(&fs->lock);
    if (!fs->readonly)
    {
        uint8_t b[2];
        wr16(b, fs->mount_state);
        put_bytes(fs, 1024 + SB_STATE, b, 2);
        put32(fs, 1024 + SB_WTIME, now());
        fs->readonly = true;
        kprintf("ext2: %s unmounted\n", fs->dev->name);
    }
    mutex_unlock(&fs->lock);
}

static const struct vnode_ops ext2_ops = {
    .read = ext2_read,
    .write = ext2_write,
    .truncate = ext2_truncate,
    .lookup = ext2_lookup,
    .readdir = ext2_readdir,
    .create = ext2_create,
    .unlink = ext2_unlink,
    .put = ext2_put,
    .unmount = ext2_unmount,
    .setattr = ext2_setattr,
    .rename = ext2_rename,
    .link = ext2_link,
    .symlink = ext2_symlink,
    .readlink = ext2_readlink,
};

struct vnode *ext2_mount(struct block_dev *dev)
{
    struct ext2_fs *fs = kmalloc(sizeof(*fs));
    *fs = (struct ext2_fs){ .dev = dev, .lock = MUTEX_INIT };
    uint8_t *sb = kmalloc(1024);
    const char *why = NULL;

    if (disk_rw(fs, 1024, sb, 1024, false) < 0 || rd16(sb + SB_MAGIC) != EXT2_MAGIC)
        goto fail; // not ext2: no message, the caller tries other filesystems

    uint32_t log = rd32(sb + SB_LOG_BLOCK), rev = rd32(sb + SB_REV);
    uint32_t incompat = rev >= 1 ? rd32(sb + SB_INCOMPAT) : 0, ro_compat = rev >= 1 ? rd32(sb + SB_RO_COMPAT) : 0;
    fs->bs = log <= 2 ? 1024u << log : 0;
    fs->ppb = fs->bs / 4;
    fs->blocks_count = rd32(sb + SB_BLOCKS_COUNT);
    fs->first_data_block = rd32(sb + SB_FIRST_DATA);
    fs->blocks_per_group = rd32(sb + SB_BLOCKS_PER_G);
    fs->inodes_per_group = rd32(sb + SB_INODES_PER_G);
    fs->inode_size = rev >= 1 ? rd16(sb + SB_INODE_SIZE) : 128;
    fs->first_ino = rev >= 1 ? rd32(sb + SB_FIRST_INO) : 11;
    fs->free_blocks = rd32(sb + SB_FREE_BLOCKS);
    fs->free_inodes = rd32(sb + SB_FREE_INODES);
    fs->filetype = incompat & INCOMPAT_FILETYPE;
    fs->mount_state = rd16(sb + SB_STATE);

    if (fs->bs == 0)
        why = "block size above 4 KiB";
    else if (incompat & ~INCOMPAT_FILETYPE)
        why = "unsupported features (ext3 journal recovery, ext4 extents, ...)";
    else if (fs->blocks_per_group == 0 || fs->inodes_per_group == 0 || fs->blocks_per_group > fs->bs * 8
             || fs->inode_size < 128 || fs->inode_size > fs->bs || fs->blocks_count <= fs->first_data_block
             || (uint64_t)fs->blocks_count * fs->bs / dev->sector_size > dev->sectors)
        why = "broken superblock";
    if (why != NULL)
    {
        kprintf("ext2: %s: %s, not mounted\n", dev->name, why);
        goto fail;
    }

    fs->groups = (fs->blocks_count - fs->first_data_block + fs->blocks_per_group - 1) / fs->blocks_per_group;
    fs->gdt = (uint64_t)(fs->first_data_block + 1) * fs->bs;
    fs->zero = kmalloc(fs->bs);
    memset(fs->zero, 0, fs->bs);
    fs->devno = vfs_new_dev();
    if (ro_compat & ~RO_COMPAT_KNOWN)
    {
        fs->readonly = true;
        kprintf("ext2: %s: unknown read-only features %x, mounted read-only\n", dev->name, ro_compat & ~RO_COMPAT_KNOWN);
    }

    struct ext2_node *root = get_node(fs, ROOT_INO);
    if (root == NULL || root->vn.type != VFS_DIR)
    {
        kprintf("ext2: %s: no root directory, not mounted\n", dev->name);
        goto fail; // shortcut: leaks the half-made fs; only a broken disk gets here
    }

    if (!(fs->mount_state & STATE_VALID))
        kprintf("ext2: %s was not unmounted cleanly; check it with e2fsck on Linux\n", dev->name);
    if (!fs->readonly)
    {
        // mounted: not clean until unmount writes mount_state back
        uint8_t b[2];
        wr16(b, fs->mount_state & ~STATE_VALID);
        put_bytes(fs, 1024 + SB_STATE, b, 2);
        wr16(b, rd16(sb + SB_MNT_COUNT) + 1);
        put_bytes(fs, 1024 + SB_MNT_COUNT, b, 2);
        put32(fs, 1024 + SB_MTIME, now());
    }
    kfree(sb);

    kprintf("ext2: %s: %u-byte blocks, %u groups, %u of %u blocks free\n",
            dev->name, fs->bs, fs->groups, fs->free_blocks, fs->blocks_count);
    return &root->vn;

fail:
    kfree(sb);
    kfree(fs);
    return NULL;
}
