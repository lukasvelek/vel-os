// ext2: superblock at byte 1024, block groups (bitmaps + inode table), inodes with 12 direct
// block pointers and single, double and triple indirect blocks, directories as lists of
// variable-length entries. ext4 as mkfs.ext4 makes it today (M45c) too: extent trees instead of
// block pointers, 64-byte group descriptors, groups whose bitmaps mkfs left uninitialized, and
// crc32c checksums on the superblock, descriptors, bitmaps, inodes, extent and directory blocks.
//
// One mutex per filesystem guards all of it and is held across disk I/O. Writes go straight
// through the block cache to the disk (with ext3's journal, metadata through it: see below), so the
// on-disk image is consistent whenever no call is running; unmount only records that it was shut
// down cleanly. Free counts are kept right in
// the group descriptors and the primary superblock (backups are left alone, as Linux does).
#include <stdint.h>
#include <stdbool.h>
#include "fs/ext2.h"
#include "fs/pcache.h"
#include "fs/tmpfs.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "drivers/rtc.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"

#define EXT2_MAGIC      0xEF53
#define ROOT_INO        2
#define STATE_VALID     1       // s_state: cleanly unmounted
#define S_IFMT          0xF000
#define S_IFREG         0x8000
#define S_IFDIR         0x4000
#define S_IFLNK         0xA000
#define S_IFSOCK        0xC000
#define INDEX_FL        0x1000  // i_flags: htree directory index, which we don't keep up to date
#define EXTENTS_FL      0x80000 // i_flags: ext4 extents instead of block pointers
#define TX_MAX          128     // blocks in one journal transaction
#define FT_REG          1       // directory entry file types
#define FT_DIR          2
#define FT_SOCK         6
#define FT_SYMLINK      7

#define INCOMPAT_FILETYPE 0x0002   // directory entries carry the file type
#define INCOMPAT_RECOVER  0x0004   // the journal holds transactions to replay (set by Linux while mounted)
#define COMPAT_HAS_JOURNAL 0x0004  // ext3: a journal in inode s_journal_inum
#define INCOMPAT_EXTENTS  0x0040   // ext4: files in extent trees
#define INCOMPAT_64BIT    0x0080   // 64-byte group descriptors (we refuse disks past 2^32 blocks)
#define INCOMPAT_FLEX_BG  0x0200   // groups' bitmaps and tables packed together: nothing to do
#define INCOMPAT_CSUM_SEED 0x2000  // the checksum seed is in the superblock
#define RO_COMPAT_SPARSE  0x0001   // superblock backups only in groups 0, 1 and powers of 3, 5, 7
#define RO_COMPAT_METADATA_CSUM 0x0400
// sparse superblocks, large and huge files, many subdirectories, big inodes: nothing to do for
// files under 2 TiB and directories under 65000 subdirectories; metadata checksums: kept
#define RO_COMPAT_KNOWN   (0x0003 | 0x0008 | 0x0020 | 0x0040 | RO_COMPAT_METADATA_CSUM)
#define BG_INODE_UNINIT   0x0001   // group flags: the inode bitmap was never written
#define BG_BLOCK_UNINIT   0x0002   // ... the block bitmap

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
#define SB_COMPAT        92
#define SB_INCOMPAT      96
#define SB_RO_COMPAT     100
#define SB_UUID          104
#define SB_JOURNAL_INUM  224
#define SB_LAST_ORPHAN   232
#define SB_RESERVED_GDT  206
#define SB_DESC_SIZE     254
#define SB_BLOCKS_HI     336
#define SB_CSUM_SEED     624
#define SB_CHECKSUM      1020

// group descriptor fields (32 bytes each, 64 with INCOMPAT_64BIT)
#define GD_BLOCK_BITMAP  0
#define GD_INODE_BITMAP  4
#define GD_INODE_TABLE   8
#define GD_FREE_BLOCKS   12
#define GD_FREE_INODES   14
#define GD_USED_DIRS     16
#define GD_FLAGS         18
#define GD_BBITMAP_CSUM  24
#define GD_IBITMAP_CSUM  26
#define GD_ITABLE_UNUSED 28
#define GD_CHECKSUM      30
#define GD_BBITMAP_CSUM_HI 56
#define GD_IBITMAP_CSUM_HI 58

// inode fields past struct ext2_inode's view, for checksums
#define I_GENERATION     100
#define I_CHECKSUM_LO    124
#define I_EXTRA_ISIZE    128
#define I_CHECKSUM_HI    130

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
    uint32_t desc_size;         // bytes per group descriptor
    bool extents;               // ext4: new files get extent trees
    bool csum;                  // metadata_csum: checksums kept
    uint32_t seed;              // ... seeded with this
    bool sb_dirty;              // the superblock changed: its checksum is due
    bool sparse;                // superblock backups in a few groups only
    uint32_t reserved_gdt;      // blocks kept after the descriptors for growing the disk
    bool readonly;              // unknown read-only features, or unmounted
    uint16_t mount_state;       // s_state when mounted: written back at unmount
    uint8_t *zero;              // one block of zeros
    struct ext2_node *nodes;    // the vnodes in use
    uint32_t devno;             // st_dev (vfs_new_dev)
    // the journal (M45c), if it has one
    bool journal;
    uint32_t tx_count, tx_max;  // blocks in the transaction, and room for them
    uint32_t tx_blk[TX_MAX];    // their block numbers
    uint8_t *tx_data[TX_MAX];   // their new contents
    uint32_t *j_map;            // the journal's blocks on the disk
    uint32_t j_len, j_first, j_seq; // its size and first log block (s_maxlen, s_first); the next sequence
    uint32_t j_at;              // where the next transaction goes: the start or the middle, in turn
    uint8_t j_uuid[16];
    uint8_t *j_buf;             // a descriptor or commit block being made
    uint8_t **freed;            // per group (NULL: none), a bitmap of the blocks freed in the transaction
    uint32_t freed_count;
    struct ext2_fs *next;       // in journalled
};

struct ext2_node {
    struct vnode vn;            // first, so a vnode * is an ext2_node *
    struct ext2_fs *fs;
    uint32_t ino;
    struct ext2_inode in;       // the first 128 bytes of the on-disk inode
    struct ext2_node *next;
    bool orphan;                // on the orphan list: unlinked while still open
    // free blocks [keep, keep_end) are where the file goes on growing: others go elsewhere while there is room (M59b). Only in
    // memory, until the last close
    uint32_t keep, keep_end;
    uint32_t last;              // the block after the one it got last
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

// ---- the journal (M45c): ext3's, in jbd2's format ----
//
// With a journal, every metadata write collects in fs->tx, a copy of each block it touches; reads
// see those copies. Many operations (holds of fs->lock) share one transaction: it is committed when half full, by
// ext2_sync (fsync, sync), at unmount and every COMMIT_MS. To commit, the blocks go to the
// journal (a descriptor block naming their homes, the copies, a commit block), the journal's
// superblock says it holds a transaction, the blocks go home, and the journal is marked empty
// again. A power cut before the commit block is written leaves the old state; after it, mounting
// replays the journal. File contents are not journalled; they are written before the metadata that
// points to them (ordered, as ext3's default), so a cut never shows a file someone else's old blocks.
// For the same reason a block freed in the transaction is not given out before it is committed:
// until then a cut brings back the file it was in.
// shortcut: a transaction is written to one half of the journal, in turn, and checkpointed at once, with the filesystem
// locked: three waits for the disk. Let the journal hold several if those pauses show.
// An operation that touches more blocks than are left in the transaction (64 at least) commits in
// parts, so a cut in between can leave a part done; a fsck tidies that

#define JBD2_MAGIC          0xC03B3998
#define JBD2_DESCRIPTOR     1
#define JBD2_COMMIT         2
#define JBD2_SUPERBLOCK_V1  3
#define JBD2_SUPERBLOCK_V2  4
#define JBD2_REVOKE         5
#define JBD2_FLAG_ESCAPE    1
#define JBD2_FLAG_SAME_UUID 2
#define JBD2_FLAG_LAST_TAG  8
#define JBD2_INCOMPAT_REVOKE 1 // the only feature we know: no 64-bit tags, no checksums
#define REVOKES_MAX         4096
#define COMMIT_MS           5000 // what a power cut can cost at most, unless it was synced

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void wbe32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void wbe16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = (uint8_t)v; }

static int raw_rw(struct ext2_fs *fs, uint64_t off, void *buf, uint64_t len, bool write)
{
    return block_access(fs->dev, off, buf, len, write) < 0 ? -EIO : 0;
}

// the transaction's copy of block blk, made (from the disk) if make; NULL if none
static uint8_t *tx_block(struct ext2_fs *fs, uint32_t blk, bool make)
{
    for (uint32_t i = 0; i < fs->tx_count; i++)
        if (fs->tx_blk[i] == blk)
            return fs->tx_data[i];
    if (!make)
        return NULL;
    uint8_t *b = fs->tx_data[fs->tx_count];
    if (raw_rw(fs, (uint64_t)blk * fs->bs, b, fs->bs, false) < 0)
        return NULL;
    fs->tx_blk[fs->tx_count++] = blk;
    return b;
}

static int64_t journal_block(struct ext2_fs *fs, uint32_t i) // the disk block of the journal's block i
{
    return i < fs->j_len ? fs->j_map[i] : -1;
}

static void journal_write_sb(struct ext2_fs *fs, uint32_t start)
{
    uint8_t b[8];
    wbe32(b, fs->j_seq);
    wbe32(b + 4, start);
    raw_rw(fs, (uint64_t)fs->j_map[0] * fs->bs + 24, b, 8, true); // s_sequence, s_start
}

static void sb_sum(struct ext2_fs *fs);

static void commit(struct ext2_fs *fs)
{
    if (fs->sb_dirty && fs->csum)
        sb_sum(fs);
    uint32_t n = fs->tx_count;
    if (n == 0)
        return;
    uint8_t *d = fs->j_buf;
    memset(d, 0, fs->bs);
    wbe32(d, JBD2_MAGIC);
    wbe32(d + 4, JBD2_DESCRIPTOR);
    wbe32(d + 8, fs->j_seq);
    uint32_t pos = 12;
    bool io = true;
    for (uint32_t i = 0; i < n; i++)
    {
        uint16_t flags = (i > 0 ? JBD2_FLAG_SAME_UUID : 0) | (i == n - 1 ? JBD2_FLAG_LAST_TAG : 0);
        uint8_t *data = fs->tx_data[i];
        bool escape = be32(data) == JBD2_MAGIC; // a copy that looks like a journal block: stored with its magic zeroed
        wbe32(d + pos, fs->tx_blk[i]);
        wbe16(d + pos + 6, flags | (escape ? JBD2_FLAG_ESCAPE : 0));
        pos += 8;
        if (i == 0)
        {
            memcpy(d + pos, fs->j_uuid, 16);
            pos += 16;
        }
        if (escape)
            wbe32(data, 0);
        io &= raw_rw(fs, (uint64_t)journal_block(fs, fs->j_at + 1 + i) * fs->bs, data, fs->bs, true) == 0;
        if (escape)
            wbe32(data, JBD2_MAGIC);
    }
    io &= raw_rw(fs, (uint64_t)journal_block(fs, fs->j_at) * fs->bs, d, fs->bs, true) == 0;
    memset(d, 0, fs->bs);
    wbe32(d, JBD2_MAGIC);
    wbe32(d + 4, JBD2_COMMIT);
    wbe32(d + 8, fs->j_seq);
    uint64_t t = now();
    wbe32(d + 48, (uint32_t)(t >> 32)); // h_commit_sec
    wbe32(d + 52, (uint32_t)t);
    io &= raw_rw(fs, (uint64_t)journal_block(fs, fs->j_at + 1 + n) * fs->bs, d, fs->bs, true) == 0;
    // The block cache writes back later and in any order (M26c), so each step waits until the one
    // before is on the disk: the file contents and the journal's copies, then the journal's
    // superblock saying it holds them, then the blocks at home. Its "empty again" can wait for
    // the next sync: replaying a checkpointed transaction writes the same blocks again, and
    // the next one goes elsewhere, so this one stays whole until the superblock names that
    block_sync();
    if (io)
    {
        journal_write_sb(fs, fs->j_at); // committed: a cut from here on replays it
        block_sync();
    }
    else
        kprintf("ext2: %s: journal write error; writing in place\n", fs->dev->name);
    for (uint32_t i = 0; i < n; i++)
        if (raw_rw(fs, (uint64_t)fs->tx_blk[i] * fs->bs, fs->tx_data[i], fs->bs, true) < 0)
            kprintf("ext2: %s: write error at block %u\n", fs->dev->name, fs->tx_blk[i]);
    block_sync();
    fs->j_seq++;
    if (io)
        journal_write_sb(fs, 0); // checkpointed: empty again
    fs->j_at = fs->j_at == fs->j_first ? fs->j_first + (fs->j_len - fs->j_first) / 2 : fs->j_first;
    fs->tx_count = 0;
    for (uint32_t g = 0; fs->freed_count != 0 && g < fs->groups; g++)
    {
        kfree(fs->freed[g]);
        fs->freed[g] = NULL;
    }
    fs->freed_count = 0;
}

// unlocking the filesystem ends the operation: the transaction is committed if the next one may not fit, or
// if most of the free space waits for that
static void fs_unlock(struct ext2_fs *fs)
{
    if (fs->tx_count >= fs->tx_max / 2 || fs->freed_count > fs->free_blocks / 2)
        commit(fs);
    mutex_unlock(&fs->lock);
}

static struct ext2_fs *journalled; // the mounted ones with a journal
static struct mutex journalled_lock = MUTEX_INIT; // taken before a filesystem's

bool ext2_sync(void)
{
    bool any = false;
    mutex_lock(&journalled_lock);
    for (struct ext2_fs *fs = journalled; fs != NULL; fs = fs->next)
    {
        mutex_lock(&fs->lock);
        any |= fs->tx_count != 0;
        commit(fs);
        mutex_unlock(&fs->lock);
    }
    mutex_unlock(&journalled_lock);
    return any;
}

static void commit_thread(void *arg)
{
    static struct waitq wq = WAITQ_INIT;
    static spinlock_t lock = SPINLOCK_INIT;
    (void)arg;
    for (;;)
    {
        uint64_t flags = spin_lock_irqsave(&lock);
        wait_on_until(&wq, &lock, timer_ns() + COMMIT_MS * 1000000ULL); // nobody wakes it
        spin_unlock_irqrestore(&lock, flags);
        ext2_sync();
    }
}

static void journalled_add(struct ext2_fs *fs)
{
    static bool started;
    mutex_lock(&journalled_lock);
    fs->next = journalled;
    journalled = fs;
    if (!started)
        thread_create("ext2-commit", commit_thread, NULL, 0);
    started = true;
    mutex_unlock(&journalled_lock);
}

static void journalled_remove(struct ext2_fs *fs)
{
    mutex_lock(&journalled_lock);
    for (struct ext2_fs **p = &journalled; *p != NULL; p = &(*p)->next)
        if (*p == fs)
        {
            *p = fs->next;
            break;
        }
    mutex_unlock(&journalled_lock);
}

// ---- disk access (any byte range, through the block cache and the transaction) ----

// metadata
static int disk_rw(struct ext2_fs *fs, uint64_t off, void *buf, uint64_t len, bool write)
{
    if (!fs->journal || (!write && fs->tx_count == 0))
        return raw_rw(fs, off, buf, len, write);
    for (uint64_t done = 0; done < len;)
    {
        uint64_t at = off + done, in = at % fs->bs;
        uint64_t k = fs->bs - in < len - done ? fs->bs - in : len - done;
        uint32_t blk = (uint32_t)(at / fs->bs);
        if (write && fs->tx_count == fs->tx_max && tx_block(fs, blk, false) == NULL)
            commit(fs); // full: what we have so far goes as one transaction
        uint8_t *b = tx_block(fs, blk, write);
        if (b == NULL && write)
            return -EIO;
        int err = 0;
        if (b == NULL)
            err = raw_rw(fs, at, (uint8_t *)buf + done, k, false);
        else if (write)
            memcpy(b + in, (const uint8_t *)buf + done, k);
        else
            memcpy((uint8_t *)buf + done, b + in, k);
        if (err < 0)
            return err;
        done += k;
    }
    return 0;
}

// a regular file's contents: never journalled, and never in the transaction (a block freed in it is not taken again)
static int data_rw(struct ext2_fs *fs, uint64_t off, void *buf, uint64_t len, bool write)
{
    return raw_rw(fs, off, buf, len, write);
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
    if (off < 2048 && off + len > 1024)
        fs->sb_dirty = true;
}

static void put32(struct ext2_fs *fs, uint64_t off, uint32_t v)
{
    uint8_t b[4];
    wr32(b, v);
    put_bytes(fs, off, b, 4);
}

static uint64_t gd_off(struct ext2_fs *fs, uint32_t group, uint32_t field);
static uint64_t inode_off(struct ext2_fs *fs, uint32_t ino);
// ---- ext4 metadata checksums (M45c): crc32c, as Linux's ext4_chksum (no final inversion) ----

static uint32_t crc32c(uint32_t crc, const void *data, size_t len)
{
    static uint32_t table[256];
    if (table[1] == 0)
        for (uint32_t i = 0; i < 256; i++)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c >> 1) ^ (0x82F63B78 & -(c & 1));
            table[i] = c;
        }
    for (const uint8_t *p = data; len--; p++)
        crc = table[(crc ^ *p) & 0xFF] ^ (crc >> 8);
    return crc;
}

// the superblock's checksum, over everything before it
static void sb_sum(struct ext2_fs *fs)
{
    fs->sb_dirty = false; // first: the write below goes around put_bytes, so it can't mark it again
    uint8_t *sb = kmalloc(1024);
    if (disk_rw(fs, 1024, sb, 1024, false) == 0)
    {
        wr32(sb + SB_CHECKSUM, crc32c(~0u, sb, SB_CHECKSUM));
        disk_rw(fs, 1024 + SB_CHECKSUM, sb + SB_CHECKSUM, 4, true);
    }
    kfree(sb);
}

// group g's descriptor checksum: its number, then the descriptor with the checksum field as zeros
static void gd_sum(struct ext2_fs *fs, uint32_t g)
{
    uint8_t d[64], n[4];
    if (!fs->csum)
        return;
    if (disk_rw(fs, gd_off(fs, g, 0), d, fs->desc_size, false) < 0)
        return;
    wr32(n, g);
    wr16(d + GD_CHECKSUM, 0);
    uint32_t c = crc32c(crc32c(fs->seed, n, 4), d, fs->desc_size);
    wr16(d + GD_CHECKSUM, (uint16_t)c);
    disk_rw(fs, gd_off(fs, g, GD_CHECKSUM), d + GD_CHECKSUM, 2, true);
}

// the checksum of group g's block or inode bitmap, kept in its descriptor
static void bitmap_sum(struct ext2_fs *fs, uint32_t g, bool inodes)
{
    if (!fs->csum)
        return;
    uint8_t *map = kmalloc(fs->bs);
    uint32_t blk = get32(fs, gd_off(fs, g, inodes ? GD_INODE_BITMAP : GD_BLOCK_BITMAP));
    if (disk_rw(fs, (uint64_t)blk * fs->bs, map, fs->bs, false) == 0)
    {
        uint32_t c = crc32c(fs->seed, map, (inodes ? fs->inodes_per_group : fs->blocks_per_group) / 8);
        uint8_t b[2];
        wr16(b, (uint16_t)c);
        disk_rw(fs, gd_off(fs, g, inodes ? GD_IBITMAP_CSUM : GD_BBITMAP_CSUM), b, 2, true);
        if (fs->desc_size >= 64)
        {
            wr16(b, (uint16_t)(c >> 16));
            disk_rw(fs, gd_off(fs, g, inodes ? GD_IBITMAP_CSUM_HI : GD_BBITMAP_CSUM_HI), b, 2, true);
        }
        gd_sum(fs, g);
    }
    kfree(map);
}

// inode ino's checksum: its number and generation, then the whole inode with the checksum fields as zeros
static void inode_sum(struct ext2_fs *fs, uint32_t ino)
{
    if (!fs->csum)
        return;
    uint8_t *in = kmalloc(fs->inode_size), n[4];
    uint64_t at = inode_off(fs, ino);
    if (disk_rw(fs, at, in, fs->inode_size, false) == 0)
    {
        bool hi = fs->inode_size > 128 && 128 + rd16(in + I_EXTRA_ISIZE) >= I_CHECKSUM_HI + 2;
        wr16(in + I_CHECKSUM_LO, 0);
        if (hi)
            wr16(in + I_CHECKSUM_HI, 0);
        wr32(n, ino);
        uint32_t c = crc32c(fs->seed, n, 4);
        c = crc32c(c, in + I_GENERATION, 4);
        c = crc32c(c, in, fs->inode_size);
        wr16(in + I_CHECKSUM_LO, (uint16_t)c);
        wr16(in + I_CHECKSUM_HI, (uint16_t)(c >> 16));
        disk_rw(fs, at + I_CHECKSUM_LO, in + I_CHECKSUM_LO, 2, true);
        if (hi)
            disk_rw(fs, at + I_CHECKSUM_HI, in + I_CHECKSUM_HI, 2, true);
    }
    kfree(in);
}

static uint64_t gd_off(struct ext2_fs *fs, uint32_t group, uint32_t field)
{
    return fs->gdt + (uint64_t)group * fs->desc_size + field;
}

// adds delta to a 16-bit group descriptor counter
static void gd_add(struct ext2_fs *fs, uint32_t group, uint32_t field, int delta)
{
    uint8_t b[2] = { 0 };
    disk_rw(fs, gd_off(fs, group, field), b, 2, false);
    wr16(b, rd16(b) + delta);
    put_bytes(fs, gd_off(fs, group, field), b, 2);
    gd_sum(fs, group);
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
    inode_sum(n->fs, n->ino);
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
    memset(n, 0, sizeof(*n));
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

static bool has_super(struct ext2_fs *fs, uint32_t g)
{
    if (!fs->sparse || g <= 1)
        return true;
    for (uint32_t p = 3; p <= 7; p += 2)
    {
        uint32_t x = p;
        while (x < g)
            x *= p;
        if (x == g)
            return true;
    }
    return false;
}

// a group mkfs left uninitialized gets its bitmap now, as Linux makes it: the group's own
// superblock backup, descriptors and bitmaps and table (where they lie in it) used, and the bits
// past the group's end set. The free counts in the descriptor are already right.
static void init_group(struct ext2_fs *fs, uint32_t g, bool inodes)
{
    uint8_t f[2] = { 0 };
    disk_rw(fs, gd_off(fs, g, GD_FLAGS), f, 2, false);
    uint16_t flag = inodes ? BG_INODE_UNINIT : BG_BLOCK_UNINIT;
    if (!(rd16(f) & flag))
        return;
    uint8_t *map = kmalloc(fs->bs);
    memset(map, 0, fs->bs);
    uint32_t first = fs->first_data_block + g * fs->blocks_per_group;
    uint32_t count = inodes ? fs->inodes_per_group
                   : fs->blocks_count - first < fs->blocks_per_group ? fs->blocks_count - first : fs->blocks_per_group;
    if (!inodes)
    {
        uint32_t used = 0;
        if (has_super(fs, g))
            used = 1 + (uint32_t)((fs->groups * (uint64_t)fs->desc_size + fs->bs - 1) / fs->bs) + fs->reserved_gdt;
        for (uint32_t i = 0; i < used && i < count; i++)
            map[i / 8] |= 1 << (i % 8);
        uint32_t table = (fs->inodes_per_group * fs->inode_size + fs->bs - 1) / fs->bs;
        uint32_t meta[3][2] = { { get32(fs, gd_off(fs, g, GD_BLOCK_BITMAP)), 1 },
                                { get32(fs, gd_off(fs, g, GD_INODE_BITMAP)), 1 },
                                { get32(fs, gd_off(fs, g, GD_INODE_TABLE)), table } };
        for (int m = 0; m < 3; m++)
            for (uint32_t b = meta[m][0]; b < meta[m][0] + meta[m][1]; b++)
                if (b >= first && b - first < count)
                    map[(b - first) / 8] |= 1 << ((b - first) % 8);
    }
    for (uint32_t i = count; i < fs->bs * 8; i++)
        map[i / 8] |= 1 << (i % 8);
    put_bytes(fs, (uint64_t)get32(fs, gd_off(fs, g, inodes ? GD_INODE_BITMAP : GD_BLOCK_BITMAP)) * fs->bs, map, fs->bs);
    wr16(f, rd16(f) & ~flag);
    put_bytes(fs, gd_off(fs, g, GD_FLAGS), f, 2);
    bitmap_sum(fs, g, inodes); // and the descriptor's
    kfree(map);
}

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

// A new block's zeros go straight to the disk, not through the journal: copies of them filled a
// transaction, which then committed between a bitmap bit and its group's count (a cut there left
// the counts wrong). What the block gets next, if it is metadata, is journalled as usual.
static void zero_block(struct ext2_fs *fs, uint32_t blk)
{
    if (data_rw(fs, (uint64_t)blk * fs->bs, fs->zero, fs->bs, true) < 0)
        kprintf("ext2: %s: write error at block %u\n", fs->dev->name, blk);
}

// Group g's block bitmap into map: how many of its bits count, 0 if none is free. Blocks freed in the transaction are marked as taken. With kept, what files keep for themselves
// (but mine) is marked as taken
static uint32_t group_map(struct ext2_fs *fs, uint32_t g, uint8_t *map, bool kept, const struct ext2_node *mine)
{
    uint8_t b[2] = { 0 };
    disk_rw(fs, gd_off(fs, g, GD_FREE_BLOCKS), b, 2, false);
    if (rd16(b) == 0)
        return 0;
    init_group(fs, g, false);
    if (disk_rw(fs, (uint64_t)get32(fs, gd_off(fs, g, GD_BLOCK_BITMAP)) * fs->bs, map, fs->bs, false) < 0)
        return 0;
    uint32_t first = fs->first_data_block + g * fs->blocks_per_group;
    uint32_t count = fs->blocks_count - first < fs->blocks_per_group ? fs->blocks_count - first : fs->blocks_per_group;
    for (struct ext2_node *n = fs->nodes; kept && n != NULL; n = n->next)
        for (uint32_t k = n->keep > first ? n->keep : first; n != mine && k < n->keep_end && k - first < count; k++)
            map[(k - first) / 8] |= 1 << ((k - first) % 8);
    for (uint32_t i = 0; fs->freed_count != 0 && fs->freed[g] != NULL && i < fs->bs; i++)
        map[i] |= fs->freed[g][i];
    return count;
}

// the first run of want free bits, or else the longest one: its length (0: none), its start in *at
static uint32_t free_run(const uint8_t *map, uint32_t count, uint32_t want, uint32_t *at)
{
    uint32_t best = 0, len = 0;
    for (uint32_t i = 0; i < count && best < want; i++)
    {
        len = map[i / 8] & (1 << (i % 8)) ? 0 : len + 1;
        if (len > best)
        {
            best = len;
            *at = i + 1 - len;
        }
    }
    return best;
}

static bool take_block(struct ext2_fs *fs, uint32_t blk);

// a free block, zeroed on disk, preferably in group goal; 0 if the disk is full
static uint32_t alloc_block(struct ext2_fs *fs, uint32_t goal)
{
    uint32_t blk = 0, at = 0;
    uint8_t *map = kmalloc(fs->bs);
    for (int kept = 1; kept >= 0 && blk == 0 && fs->free_blocks != 0; kept--) // the second time what files keep too: nothing else is left
        for (uint32_t i = 0; i < fs->groups && blk == 0; i++)
        {
            uint32_t g = (goal + i) % fs->groups;
            if (free_run(map, group_map(fs, g, map, kept, NULL), 1, &at) != 0 && take_block(fs, fs->first_data_block + g * fs->blocks_per_group + at))
                blk = fs->first_data_block + g * fs->blocks_per_group + at;
        }
    kfree(map);
    if (blk == 0 && fs->freed_count != 0) // all that is left was freed in this transaction
    {
        commit(fs);
        return alloc_block(fs, goal);
    }
    return blk;
}

#define KEEP_MAX    1024 // blocks
#define GROUPS_SEEN 16   // looked at for a long enough run

// A block for n's contents; goal: right after the one before it in the file (0: there is none). Files that grow at the same
// time would share the disk block by block, so each keeps a run of free ones to grow into: as many as it has, from 8 on
static uint32_t file_block(struct ext2_node *n, uint32_t goal)
{
    struct ext2_fs *fs = n->fs;
    if (goal >= n->keep && goal < n->keep_end && take_block(fs, goal))
        return n->last = goal + 1, goal;
    uint32_t has = n->in.blocks / (fs->bs / 512), want = has < 8 ? 8 : has < KEEP_MAX ? has : KEEP_MAX;
    uint32_t home = goal >= fs->first_data_block && goal < fs->blocks_count ? (goal - fs->first_data_block) / fs->blocks_per_group : (n->ino - 1) / fs->inodes_per_group;
    uint32_t best = 0, best_len = 0;
    uint8_t *map = kmalloc(fs->bs);
    for (uint32_t i = 0; i < fs->groups && best_len < want && (i < GROUPS_SEEN || best_len == 0); i++)
    {
        uint32_t g = (home + i) % fs->groups, first = fs->first_data_block + g * fs->blocks_per_group, at = 0;
        uint32_t count = group_map(fs, g, map, true, n), len = 0;
        if (i == 0 && goal >= first) // going on where the file ends is best, however short
            for (at = goal - first; len < want && at + len < count && !(map[(at + len) / 8] & (1 << ((at + len) % 8))); )
                len++;
        if (len != 0)
        {
            best = goal;
            best_len = len;
            break;
        }
        if ((len = free_run(map, count, want, &at)) > best_len)
        {
            best_len = len;
            best = first + at;
        }
    }
    kfree(map);
    n->keep = n->keep_end = 0;
    if (best_len == 0 || !take_block(fs, best))
        return alloc_block(fs, home);
    n->keep = best;
    n->keep_end = best + best_len;
    n->last = best + 1;
    return best;
}

// takes block blk (zeroed, as alloc_block's) if it is free: a file growing stays in one piece
static bool take_block(struct ext2_fs *fs, uint32_t blk)
{
    if (fs->free_blocks == 0 || blk < fs->first_data_block || blk >= fs->blocks_count)
        return false;
    uint32_t g = (blk - fs->first_data_block) / fs->blocks_per_group, bit = (blk - fs->first_data_block) % fs->blocks_per_group;
    init_group(fs, g, false);
    uint64_t off = (uint64_t)get32(fs, gd_off(fs, g, GD_BLOCK_BITMAP)) * fs->bs + bit / 8;
    uint8_t b = 0xFF;
    disk_rw(fs, off, &b, 1, false);
    if (b & (1 << (bit % 8)) || (fs->freed_count != 0 && fs->freed[g] != NULL && fs->freed[g][bit / 8] & (1 << (bit % 8))))
        return false;
    b |= 1 << (bit % 8);
    put_bytes(fs, off, &b, 1);
    gd_add(fs, g, GD_FREE_BLOCKS, -1);
    bitmap_sum(fs, g, false);
    put32(fs, 1024 + SB_FREE_BLOCKS, --fs->free_blocks);
    zero_block(fs, blk);
    return true;
}

static void free_block(struct ext2_fs *fs, uint32_t blk)
{
    uint32_t g = (blk - fs->first_data_block) / fs->blocks_per_group, bit = (blk - fs->first_data_block) % fs->blocks_per_group;
    clear_bit(fs, get32(fs, gd_off(fs, g, GD_BLOCK_BITMAP)), bit);
    if (fs->journal)
    {
        if (fs->freed[g] == NULL)
            memset(fs->freed[g] = kmalloc(fs->bs), 0, fs->bs);
        fs->freed[g][bit / 8] |= 1 << (bit % 8);
        fs->freed_count++;
    }
    gd_add(fs, g, GD_FREE_BLOCKS, 1);
    bitmap_sum(fs, g, false);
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
        init_group(fs, g, true);

        int64_t bit = take_bit(fs, get32(fs, gd_off(fs, g, GD_INODE_BITMAP)), fs->inodes_per_group);
        if (bit < 0)
            continue;
        gd_add(fs, g, GD_FREE_INODES, -1);
        if (dir)
            gd_add(fs, g, GD_USED_DIRS, 1);
        uint8_t u[2] = { 0 };
        disk_rw(fs, gd_off(fs, g, GD_ITABLE_UNUSED), u, 2, false);
        if (fs->csum && (uint32_t)bit >= fs->inodes_per_group - rd16(u))
        {
            wr16(u, (uint16_t)(fs->inodes_per_group - (uint32_t)bit - 1)); // e2fsck reads no inode past these
            put_bytes(fs, gd_off(fs, g, GD_ITABLE_UNUSED), u, 2);
        }
        bitmap_sum(fs, g, true);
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
    bitmap_sum(fs, g, true);
    put32(fs, 1024 + SB_FREE_INODES, ++fs->free_inodes);
}

// ---- ext4 extents (M45c) ----
// The tree's root is the 60 bytes of i_block: a 12-byte header and 4 entries; deeper nodes are whole
// blocks (a header, (bs - 16) / 12 entries and a checksum tail). Index entries point down, leaf
// entries map up to 32768 file blocks to consecutive disk blocks (over 32768: preallocated, reads as zeros).

#define EXT_MAGIC   0xF30A
#define EXT_DEPTH_MAX 5
#define EXT_INIT_MAX 32768      // longest initialized extent

struct ext_level {
    uint8_t *node;              // the header: n->in.block for the root, else buf
    uint32_t blk;               // its disk block; 0 for the root
    uint32_t at;                // the entry taken on the way down (index levels), or the leaf's slot
    uint8_t *buf;
};

static uint16_t eh_entries(const uint8_t *h) { return rd16(h + 2); }
static uint16_t eh_max(const uint8_t *h) { return rd16(h + 4); }
static uint16_t eh_depth(const uint8_t *h) { return rd16(h + 6); }
static uint8_t *ext_entry(uint8_t *h, uint32_t i) { return h + 12 + i * 12; }
static uint32_t ext_start(const uint8_t *e) { return rd32(e + 8); } // ee_start_lo (hi is 0 below 16 TiB)
static uint32_t idx_leaf(const uint8_t *e) { return rd32(e + 4); }

// the inode's checksum seed: for extent and directory block tails
static uint32_t inode_seed(struct ext2_node *n)
{
    uint8_t b[4];
    wr32(b, n->ino);
    uint32_t c = crc32c(n->fs->seed, b, 4);
    wr32(b, n->in.generation);
    return crc32c(c, b, 4);
}

static int ext_write_node(struct ext2_node *n, struct ext_level *l)
{
    struct ext2_fs *fs = n->fs;
    if (l->blk == 0)
        return 0; // the root: written with the inode
    if (fs->csum)
    {
        uint32_t tail = 12 + eh_max(l->node) * 12;
        wr32(l->node + tail, crc32c(inode_seed(n), l->node, tail));
    }
    return disk_rw(fs, (uint64_t)l->blk * fs->bs, l->node, fs->bs, true);
}

// walks from the root to the leaf that would hold file block fb; levels[0..depth]. 0 or -errno.
static int ext_path(struct ext2_node *n, uint64_t fb, struct ext_level *lv, int *depth)
{
    struct ext2_fs *fs = n->fs;
    uint8_t *h = (uint8_t *)n->in.block;
    if (rd16(h) != EXT_MAGIC || eh_depth(h) > EXT_DEPTH_MAX)
        return -EIO;
    *depth = eh_depth(h);
    for (int d = 0;; d++)
    {
        lv[d].node = h;
        uint32_t count = eh_entries(h), i = 0;
        if (count > eh_max(h))
            return -EIO;
        while (i + 1 < count && rd32(ext_entry(h, i + 1)) <= fb)
            i++; // the last entry starting at or before fb
        lv[d].at = i;
        if (d == *depth)
            return 0;
        if (count == 0)
            return -EIO;
        lv[d + 1].blk = idx_leaf(ext_entry(h, i));
        if (lv[d + 1].buf == NULL)
            lv[d + 1].buf = kmalloc(fs->bs);
        if (disk_rw(fs, (uint64_t)lv[d + 1].blk * fs->bs, lv[d + 1].buf, fs->bs, false) < 0)
            return -EIO;
        h = lv[d + 1].buf;
        if (rd16(h) != EXT_MAGIC || eh_depth(h) != *depth - d - 1)
            return -EIO;
    }
}

static void ext_free_bufs(struct ext_level *lv)
{
    for (int d = 0; d <= EXT_DEPTH_MAX; d++)
        kfree(lv[d].buf);
}

// a new tree block for n: zeroed, with a header for depth and the block's room
static uint32_t ext_new_node(struct ext2_node *n, uint8_t *buf, uint16_t depth)
{
    struct ext2_fs *fs = n->fs;
    uint32_t blk = alloc_block(fs, (n->ino - 1) / fs->inodes_per_group);
    if (blk == 0)
        return 0;
    n->in.blocks += fs->bs / 512;
    memset(buf, 0, fs->bs);
    wr16(buf, EXT_MAGIC);
    wr16(buf + 4, (fs->bs - 12) / 12);
    wr16(buf + 6, depth);
    return blk;
}

// maps file block fb to disk block blk, splitting or deepening the tree when a node is full
static int ext_insert(struct ext2_node *n, uint64_t fb, uint32_t blk)
{
    struct ext2_fs *fs = n->fs;
    for (;;)
    {
        struct ext_level lv[EXT_DEPTH_MAX + 1] = { 0 };
        int depth, err = ext_path(n, fb, lv, &depth);
        if (err < 0)
        {
            ext_free_bufs(lv);
            return err;
        }
        uint8_t *leaf = lv[depth].node;
        uint32_t count = eh_entries(leaf), i = lv[depth].at;
        uint8_t *e = ext_entry(leaf, i);
        if (count > 0 && rd16(e + 4) < EXT_INIT_MAX && rd32(e) + rd16(e + 4) == fb && ext_start(e) + rd16(e + 4) == blk)
        {
            wr16(e + 4, rd16(e + 4) + 1); // the extent before grows by one
            err = ext_write_node(n, &lv[depth]);
            ext_free_bufs(lv);
            return err;
        }
        if (count < eh_max(leaf))
        {
            uint32_t pos = count == 0 || rd32(e) > fb ? i : i + 1;
            memmove(ext_entry(leaf, pos + 1), ext_entry(leaf, pos), (count - pos) * 12);
            e = ext_entry(leaf, pos);
            wr32(e, (uint32_t)fb);
            wr16(e + 4, 1);
            wr16(e + 6, 0);
            wr32(e + 8, blk);
            wr16(leaf + 2, count + 1);
            err = ext_write_node(n, &lv[depth]);
            // an entry before every other: the index keys above must not start after it
            for (int d = depth - 1; d >= 0 && err == 0 && lv[d].at == 0 && rd32(ext_entry(lv[d].node, 0)) > fb; d--)
            {
                wr32(ext_entry(lv[d].node, 0), (uint32_t)fb);
                err = ext_write_node(n, &lv[d]);
            }
            ext_free_bufs(lv);
            return err;
        }

        // the leaf is full: split the lowest full node under one with room, or deepen the tree
        int room = depth - 1;
        while (room >= 0 && eh_entries(lv[room].node) >= eh_max(lv[room].node))
            room--;
        uint8_t *nb = kmalloc(fs->bs);
        if (room < 0)
        {
            // everything up to the root is full: the root's entries move to a new block below it
            uint8_t *root = (uint8_t *)n->in.block;
            uint32_t nblk = ext_new_node(n, nb, eh_depth(root));
            if (nblk != 0)
            {
                memcpy(ext_entry(nb, 0), ext_entry(root, 0), eh_entries(root) * 12);
                wr16(nb + 2, eh_entries(root));
                uint32_t key = rd32(ext_entry(root, 0));
                memset(ext_entry(root, 0), 0, 4 * 12);
                wr32(ext_entry(root, 0), key);
                wr32(ext_entry(root, 0) + 4, nblk);
                wr16(root + 2, 1);
                wr16(root + 6, eh_depth(root) + 1);
                struct ext_level l = { .node = nb, .blk = nblk };
                err = ext_write_node(n, &l);
            }
            else
                err = -ENOSPC;
        }
        else
        {
            // the full child of level room splits in two halves
            struct ext_level *c = &lv[room + 1], *p = &lv[room];
            uint32_t cnt = eh_entries(c->node), half = cnt / 2;
            uint32_t nblk = ext_new_node(n, nb, eh_depth(c->node));
            if (nblk != 0)
            {
                memcpy(ext_entry(nb, 0), ext_entry(c->node, half), (cnt - half) * 12);
                wr16(nb + 2, cnt - half);
                wr16(c->node + 2, half);
                struct ext_level l = { .node = nb, .blk = nblk };
                err = ext_write_node(n, &l);
                if (err == 0)
                    err = ext_write_node(n, c);
                uint32_t pc = eh_entries(p->node), at = p->at + 1;
                memmove(ext_entry(p->node, at + 1), ext_entry(p->node, at), (pc - at) * 12);
                uint8_t *ie = ext_entry(p->node, at);
                memset(ie, 0, 12);
                wr32(ie, rd32(ext_entry(nb, 0)));
                wr32(ie + 4, nblk);
                wr16(p->node + 2, pc + 1);
                if (err == 0)
                    err = ext_write_node(n, p);
            }
            else
                err = -ENOSPC;
        }
        kfree(nb);
        ext_free_bufs(lv);
        if (err < 0)
            return err;
    }
}

// The disk block of file block fb in an extent-mapped file: as bmap. A preallocated extent that is
// written to becomes a normal one, its blocks zeroed first.
// shortcut: zeroes the whole preallocated extent (up to 128 MiB at 4 KiB blocks) instead of splitting it
static int64_t ext_bmap(struct ext2_node *n, uint64_t fb, bool alloc)
{
    struct ext2_fs *fs = n->fs;
    if (fb >= 0xFFFFFFFFu)
        return -EFBIG;
    struct ext_level lv[EXT_DEPTH_MAX + 1] = { 0 };
    int depth, err = ext_path(n, fb, lv, &depth);
    int64_t found = err;
    uint32_t goal = 0;
    if (err == 0)
    {
        uint8_t *leaf = lv[depth].node;
        uint8_t *e = ext_entry(leaf, lv[depth].at);
        uint32_t b = rd32(e), len = rd16(e + 4), start = ext_start(e);
        bool prealloc = len > EXT_INIT_MAX;
        if (prealloc)
            len -= EXT_INIT_MAX;
        found = 0;
        if (eh_entries(leaf) > 0 && fb >= b && fb < (uint64_t)b + len)
        {
            found = start + (fb - b);
            if (prealloc && !alloc)
                found = 0;
            else if (prealloc)
            {
                for (uint32_t k = 0; k < len && err == 0; k++)
                    err = data_rw(fs, (uint64_t)(start + k) * fs->bs, fs->zero, fs->bs, true);
                wr16(e + 4, len);
                if (err == 0)
                    err = ext_write_node(n, &lv[depth]);
                if (err < 0)
                    found = err;
            }
        }
        else if (eh_entries(leaf) > 0 && fb >= b)
            goal = start + len; // right after it would keep the file in one piece
    }
    ext_free_bufs(lv);
    if (found != 0 || !alloc)
        return found;

    uint32_t blk = file_block(n, goal);
    if (blk == 0)
        return -ENOSPC;
    n->in.blocks += fs->bs / 512;
    if ((err = ext_insert(n, fb, blk)) < 0)
        return err; // shortcut: the block stays taken; a fsck frees it
    return blk;
}

// frees the blocks of file blocks >= from under node h (in block blk; 0: the root)
static int ext_cut(struct ext2_node *n, uint8_t *h, uint32_t blk, uint64_t from)
{
    struct ext2_fs *fs = n->fs;
    uint32_t count = eh_entries(h);
    int err = 0;
    while (count > 0 && err == 0)
    {
        uint8_t *e = ext_entry(h, count - 1);
        uint32_t b = rd32(e);
        if (eh_depth(h) == 0)
        {
            uint32_t raw = rd16(e + 4), len = raw > EXT_INIT_MAX ? raw - EXT_INIT_MAX : raw, start = ext_start(e);
            uint32_t keep = b >= from ? 0 : from - b < len ? (uint32_t)(from - b) : len;
            for (uint32_t k = keep; k < len; k++)
            {
                free_block(fs, start + k);
                n->in.blocks -= fs->bs / 512;
            }
            if (keep == len)
                break;
            if (keep > 0)
            {
                wr16(e + 4, raw > EXT_INIT_MAX ? keep + EXT_INIT_MAX : keep);
                break;
            }
            count--;
        }
        else
        {
            uint8_t *c = kmalloc(fs->bs);
            uint32_t cblk = idx_leaf(e);
            err = disk_rw(fs, (uint64_t)cblk * fs->bs, c, fs->bs, false);
            if (err == 0 && (rd16(c) != EXT_MAGIC || eh_depth(c) != eh_depth(h) - 1))
                err = -EIO;
            if (err == 0)
                err = ext_cut(n, c, cblk, from);
            bool empty = err == 0 && eh_entries(c) == 0;
            kfree(c);
            if (empty)
            {
                free_block(fs, cblk);
                n->in.blocks -= fs->bs / 512;
                count--;
            }
            if (b < from)
                break; // the children before this one hold only blocks below from
        }
    }
    wr16(h + 2, count);
    struct ext_level l = { .node = h, .blk = blk };
    if (err == 0 && count > 0)
        err = ext_write_node(n, &l);
    return err;
}

static int ext_truncate(struct ext2_node *n, uint64_t from)
{
    uint8_t *root = (uint8_t *)n->in.block;
    int err = ext_cut(n, root, 0, from);
    if (err == 0 && eh_entries(root) == 0)
        wr16(root + 6, 0); // an empty tree is a leaf again
    return err;
}

// ---- file blocks ----

// The disk block holding file block fb of n: 0 for a hole, -errno on failure. With alloc,
// holes (and the indirect blocks on the way) are filled with new zeroed blocks; the caller
// writes the inode afterwards.
static int64_t bmap(struct ext2_node *n, uint64_t fb, bool alloc)
{
    if (n->in.flags & EXTENTS_FL)
        return ext_bmap(n, fb, alloc);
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
        if ((blk = depth > 0 ? alloc_block(fs, goal) : file_block(n, fb > 0 && n->in.block[fb - 1] != 0 ? n->in.block[fb - 1] + 1 : 0)) == 0)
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
            uint32_t before = level == depth && idx[level] > 0 ? get32(fs, slot - 4) : 0; // of the contents
            if ((next = level < depth ? alloc_block(fs, goal) : file_block(n, before != 0 ? before + 1 : n->last)) == 0)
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
        if (n->in.flags & EXTENTS_FL)
        {
            if (ext_truncate(n, from) < 0)
                kprintf("ext2: %s: a broken extent tree in inode %u\n", fs->dev->name, n->ino);
        }
        else
        {
            for (int i = 0; i < 12; i++)
                free_tree(n, &n->in.block[i], 0, i, from);
            free_tree(n, &n->in.block[12], 1, 12, from);
            free_tree(n, &n->in.block[13], 2, 12 + ppb, from);
            free_tree(n, &n->in.block[14], 3, 12 + ppb + ppb * ppb, from);
        }

        // the rest of the last block must read as zeros if the file grows again
        if (size % fs->bs != 0)
        {
            int64_t blk = bmap(n, size / fs->bs, false);
            // only files end within a block. Not journalled, like all they contain: a commit would undo later writes to it
            if (blk > 0 && data_rw(fs, (uint64_t)blk * fs->bs + size % fs->bs, fs->zero, fs->bs - size % fs->bs, true) < 0)
                kprintf("ext2: %s: write error at block %u\n", fs->dev->name, (uint32_t)blk);
        }
    }
    set_size(n, size);
    n->in.mtime = n->in.ctime = now();
    write_inode(n);
    return 0;
}

// called with the lock held when the last reference goes
static void put_locked(struct ext2_node *n);
static void xa_drop(struct ext2_node *n);
static void xa_write(struct ext2_fs *fs, uint32_t blk, uint8_t *b) // an attribute block, its checksum made
{
    if (fs->csum)
    {
        uint8_t no[8] = { 0 };
        wr32(no, blk);
        wr32(b + 16, 0);
        wr32(b + 16, crc32c(crc32c(fs->seed, no, 8), b, fs->bs));
    }
    put_bytes(fs, (uint64_t)blk * fs->bs, b, fs->bs);
}

// The orphan list (ext3's): an inode unlinked while still open is chained from the superblock's
// s_last_orphan through its dtime, in the same transaction as the unlink, and comes off it when it is
// freed at its last close. A power cut in between leaves it on the list, and mounting frees it.
static void orphan_add(struct ext2_node *n)
{
    struct ext2_fs *fs = n->fs;
    n->in.dtime = get32(fs, 1024 + SB_LAST_ORPHAN);
    write_inode(n);
    put32(fs, 1024 + SB_LAST_ORPHAN, n->ino);
    n->orphan = true;
}

static void orphan_remove(struct ext2_node *n)
{
    struct ext2_fs *fs = n->fs;
    n->orphan = false;
    uint32_t ino = get32(fs, 1024 + SB_LAST_ORPHAN);
    if (ino == n->ino)
    {
        put32(fs, 1024 + SB_LAST_ORPHAN, n->in.dtime);
        return;
    }
    for (uint32_t guard = 0; ino != 0 && guard < fs->inodes_per_group * fs->groups; guard++)
    {
        struct ext2_node *p = get_node(fs, ino); // an orphan someone holds: this reference is not its last
        if (p == NULL)
            return;
        ino = p->in.dtime;
        if (ino == n->ino)
        {
            p->in.dtime = n->in.dtime;
            write_inode(p);
            ino = 0;
        }
        put_locked(p);
    }
}

// ---- extended attributes (M54b) ----
//
// ext2 keeps them in a block of the file's (i_file_acl), ext4 also behind the inode's own fields. Both are a list of entries
// from the front, closed by 4 zero bytes, with the values at the end. We read both and write all of them to the block.
// Linux may let files with the same attributes share a block (its reference count): changing one takes a new block then.
#define XA_MAGIC 0xEA020000u
#define XA_HEAD  32     // the block's: magic, refcount, blocks, hash, checksum
#define XA_ENTRY 16     // name length, namespace, value's offset (2), its inode (4), size (4), hash (4), then the name
#define XA_MAX   64     // attributes of one file we handle
struct xa { uint8_t space, nlen; const uint8_t *name, *value; uint32_t size; };
struct xa_all { uint8_t *inode, *block; int n; struct xa a[XA_MAX]; };

static const struct { uint8_t space; const char *prefix; } xa_spaces[] = { { 1, "user." }, { 4, "trusted." }, { 6, "security." } };

static bool xa_parse(struct xa_all *all, const uint8_t *at, const uint8_t *base, const uint8_t *end)
{
    while (end - at >= 4 && rd32(at) != 0)
    {
        if (end - at < XA_ENTRY || end - at < XA_ENTRY + at[0] || all->n == XA_MAX)
            return false;
        struct xa *x = &all->a[all->n++];
        *x = (struct xa){ .space = at[1], .nlen = at[0], .name = at + XA_ENTRY, .size = rd32(at + 8), .value = base + rd16(at + 2) };
        if (rd32(at + 4) != 0 || x->size > (uint64_t)(end - base) || rd16(at + 2) > (uint64_t)(end - base) - x->size)
            return false; // a value in an inode of its own (ea_inode), or nonsense
        at += (XA_ENTRY + at[0] + 3) & ~3u;
    }
    return true;
}

static void xa_free(struct xa_all *all)
{
    kfree(all->inode);
    kfree(all->block);
    kfree(all);
}

static struct xa_all *xa_load(struct ext2_node *n, int64_t *err) // free it with xa_free
{
    struct ext2_fs *fs = n->fs;
    struct xa_all *all = kmalloc(sizeof(*all));
    *all = (struct xa_all){ .inode = kmalloc(fs->inode_size), .block = n->in.file_acl != 0 ? kmalloc(fs->bs) : NULL };
    bool ok = disk_rw(fs, inode_off(fs, n->ino), all->inode, fs->inode_size, false) == 0;
    uint32_t at = fs->inode_size > 128 + 4 ? 128 + rd16(all->inode + I_EXTRA_ISIZE) : fs->inode_size;
    if (ok && at + 4 < fs->inode_size && rd32(all->inode + at) == XA_MAGIC)
        ok = xa_parse(all, all->inode + at + 4, all->inode + at + 4, all->inode + fs->inode_size);
    if (ok && all->block != NULL)
        ok = n->in.file_acl < fs->blocks_count && disk_rw(fs, (uint64_t)n->in.file_acl * fs->bs, all->block, fs->bs, false) == 0
             && rd32(all->block) == XA_MAGIC && rd32(all->block + 8) == 1 && xa_parse(all, all->block + XA_HEAD, all->block, all->block + fs->bs);
    if (ok)
        return all;
    xa_free(all);
    *err = -EIO;
    return NULL;
}

// this file's attribute block is no longer its own; the caller writes the inode
static void xa_drop(struct ext2_node *n)
{
    struct ext2_fs *fs = n->fs;
    uint8_t *b = kmalloc(fs->bs);
    if (disk_rw(fs, (uint64_t)n->in.file_acl * fs->bs, b, fs->bs, false) == 0 && rd32(b) == XA_MAGIC)
    {
        if (rd32(b + 4) > 1)
        {
            wr32(b + 4, rd32(b + 4) - 1);
            xa_write(fs, n->in.file_acl, b);
        }
        else
            free_block(fs, n->in.file_acl);
    }
    kfree(b);
    n->in.file_acl = 0;
    n->in.blocks -= fs->bs / 512;
}

static int xa_order(const struct xa *a, const struct xa *b) // the block's entries are sorted so
{
    return a->space != b->space ? a->space - b->space : a->nlen != b->nlen ? a->nlen - b->nlen : memcmp(a->name, b->name, a->nlen);
}

static int64_t xa_store(struct ext2_node *n, struct xa_all *all)
{
    struct ext2_fs *fs = n->fs;
    uint8_t *b = kmalloc(fs->bs);
    memset(b, 0, fs->bs);
    uint32_t at = XA_HEAD, end = fs->bs, whole = 0;
    bool hashed = true;
    for (int i = 1; i < all->n; i++) // few of them
        for (int k = i; k > 0 && xa_order(&all->a[k], &all->a[k - 1]) < 0; k--)
        {
            struct xa t = all->a[k];
            all->a[k] = all->a[k - 1];
            all->a[k - 1] = t;
        }
    for (int i = 0; i < all->n; i++)
    {
        const struct xa *x = &all->a[i];
        uint32_t esize = (XA_ENTRY + x->nlen + 3) & ~3u, vsize = (x->size + 3) & ~3u;
        if ((uint64_t)at + esize + 4 + vsize > end)
        {
            kfree(b);
            return -ENOSPC;
        }
        uint8_t *e = b + at;
        e[0] = x->nlen;
        e[1] = x->space;
        memcpy(e + XA_ENTRY, x->name, x->nlen);
        wr32(e + 8, x->size);
        uint32_t h = 0;
        for (int k = 0; k < x->nlen; k++)
            h = (h << 5) ^ (h >> 27) ^ x->name[k];
        if (x->size != 0)
        {
            end -= vsize;
            memcpy(b + end, x->value, x->size);
            wr16(e + 2, (uint16_t)end);
            for (uint32_t k = 0; k < vsize; k += 4)
                h = (h << 16) ^ (h >> 16) ^ rd32(b + end + k);
        }
        wr32(e + 12, h);
        hashed &= h != 0;
        whole = (whole << 16) ^ (whole >> 16) ^ h;
        at += esize;
    }
    if (n->in.file_acl != 0 && (all->n == 0 || rd32(all->block + 4) > 1))
        xa_drop(n);
    if (all->n > 0 && n->in.file_acl == 0)
    {
        n->in.file_acl = alloc_block(fs, (n->ino - 1) / fs->inodes_per_group);
        if (n->in.file_acl == 0)
        {
            write_inode(n);
            kfree(b);
            return -ENOSPC;
        }
        n->in.blocks += fs->bs / 512;
    }
    if (all->n > 0)
    {
        wr32(b, XA_MAGIC);
        wr32(b + 4, 1);
        wr32(b + 8, 1);
        wr32(b + 12, hashed ? whole : 0);
        xa_write(fs, n->in.file_acl, b);
    }
    kfree(b);
    uint32_t in = fs->inode_size > 128 + 4 ? 128 + rd16(all->inode + I_EXTRA_ISIZE) : fs->inode_size;
    if (in + 4 < fs->inode_size && rd32(all->inode + in) == XA_MAGIC) // those behind the inode are in the block now
        put_bytes(fs, inode_off(fs, n->ino) + in, fs->zero, fs->inode_size - in);
    n->in.ctime = now();
    write_inode(n);
    return 0;
}

// name's place in all, or -1; the namespace and what follows it into *key. -2: no such namespace
static int xa_find(const struct xa_all *all, const char *name, struct xa *key)
{
    *key = (struct xa){ 0 };
    for (size_t i = 0; i < sizeof(xa_spaces) / sizeof(xa_spaces[0]); i++)
    {
        size_t len = strlen(xa_spaces[i].prefix), all_len = strlen(name);
        if (strncmp(name, xa_spaces[i].prefix, len) == 0 && all_len > len && all_len - len <= 255)
            *key = (struct xa){ .space = xa_spaces[i].space, .nlen = (uint8_t)(all_len - len), .name = (const uint8_t *)name + len };
    }
    for (int i = 0; i < all->n && key->space != 0; i++)
        if (xa_order(&all->a[i], key) == 0)
            return i;
    return key->space != 0 ? -1 : -2;
}

static int64_t ext2_getxattr(struct vnode *vn, const char *name, void *buf, uint64_t size)
{
    struct ext2_node *n = (struct ext2_node *)vn;
    int64_t r = 0;
    mutex_lock(&n->fs->lock);
    struct xa_all *all = xa_load(n, &r);
    struct xa key;
    int i = all == NULL || name == NULL ? 0 : xa_find(all, name, &key);
    if (all != NULL && name != NULL)
    {
        r = i == -2 ? -EOPNOTSUPP : i < 0 ? -ENODATA : (int64_t)all->a[i].size;
        if (r > 0 && size != 0 && (uint64_t)r > size)
            r = -ERANGE;
        if (r > 0 && size != 0)
            memcpy(buf, all->a[i].value, (size_t)r);
    }
    for (int k = 0; all != NULL && name == NULL && k < all->n && r >= 0; k++)
        for (size_t s = 0; s < sizeof(xa_spaces) / sizeof(xa_spaces[0]); s++)
            if (all->a[k].space == xa_spaces[s].space)
            {
                size_t len = strlen(xa_spaces[s].prefix), total = len + all->a[k].nlen + 1;
                if (size != 0 && (uint64_t)r + total > size)
                {
                    r = -ERANGE;
                    break;
                }
                if (size != 0)
                {
                    char *out = (char *)buf + r;
                    memcpy(out, xa_spaces[s].prefix, len);
                    memcpy(out + len, all->a[k].name, all->a[k].nlen);
                    out[total - 1] = '\0';
                }
                r += (int64_t)total;
            }
    if (all != NULL)
        xa_free(all);
    fs_unlock(n->fs);
    return r;
}

static int64_t ext2_setxattr(struct vnode *vn, const char *name, const void *buf, uint64_t size, uint32_t flags)
{
    struct ext2_node *n = (struct ext2_node *)vn;
    int64_t r = 0;
    mutex_lock(&n->fs->lock);
    struct xa_all *all = n->fs->readonly ? (r = -EROFS, NULL) : xa_load(n, &r);
    if (all != NULL)
    {
        struct xa key;
        int i = xa_find(all, name, &key);
        key.value = buf;
        key.size = (uint32_t)size;
        if (i == -2)
            r = -EOPNOTSUPP;
        else if (i < 0 && (buf == NULL || (flags & 2)))
            r = -ENODATA;
        else if (i >= 0 && buf != NULL && (flags & 1))
            r = -EEXIST;
        else if (i < 0 && all->n == XA_MAX)
            r = -ENOSPC;
        else
        {
            if (buf == NULL)
                all->a[i] = all->a[--all->n];
            else
                all->a[i < 0 ? all->n++ : i] = key;
            r = xa_store(n, all);
        }
        xa_free(all);
    }
    fs_unlock(n->fs);
    return r;
}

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
        if (n->orphan)
            orphan_remove(n);
        if (n->in.file_acl != 0)
            xa_drop(n);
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

// writes a directory block, with its checksum tail on a checksummed disk
static int dir_write(struct ext2_node *dir, uint32_t blk, uint8_t *buf)
{
    struct ext2_fs *fs = dir->fs;
    if (fs->csum)
    {
        uint8_t *t = buf + fs->bs - 12;
        memset(t, 0, 12);
        wr16(t + 4, 12);
        t[7] = 0xDE;
        wr32(t + 8, crc32c(inode_seed(dir), buf, fs->bs - 12));
    }
    return disk_rw(fs, (uint64_t)blk * fs->bs, buf, fs->bs, true);
}

// the room a checksum tail takes at the end of each directory block
static uint32_t tail_size(struct ext2_fs *fs)
{
    return fs->csum ? 12 : 0;
}

struct entry {
    uint32_t ino;
    uint16_t rec;       // bytes to the next entry
    uint8_t nlen, type;
    const char *name;
    uint64_t at;        // its byte offset in the directory (walk sets it): readdir's index, which stays put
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
            e.at = fb * fs->bs + pos;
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

// Before a directory with an htree index (which we don't keep) changes on a checksummed disk:
// every block without a checksum tail (the index blocks) gets one, room made by shortening its
// last entry, so that with the index flag gone each block checks as a plain one
static int dir_unindex(struct ext2_node *dir)
{
    struct ext2_fs *fs = dir->fs;
    if (!fs->csum || !(dir->in.flags & INDEX_FL))
        return 0;
    uint8_t *buf = kmalloc(fs->bs);
    int err = 0;
    for (uint64_t fb = 0; fb < dir->vn.size / fs->bs && err == 0; fb++)
    {
        int64_t blk = bmap(dir, fb, false);
        if (blk <= 0)
        {
            err = (int)blk;
            continue;
        }
        if ((err = disk_rw(fs, (uint64_t)blk * fs->bs, buf, fs->bs, false)) < 0)
            break;
        uint8_t *t = buf + fs->bs - 12;
        if (rd32(t) == 0 && rd16(t + 4) == 12 && t[6] == 0 && t[7] == 0xDE)
            continue;
        struct entry e;
        uint32_t pos = 0;
        while (parse_entry(fs, buf, pos, &e) && pos + e.rec < fs->bs)
            pos += e.rec;
        uint32_t used = e.ino != 0 ? entry_size(e.nlen) : 0;
        if (!parse_entry(fs, buf, pos, &e) || pos + e.rec != fs->bs || e.rec - used < 12)
        {
            kprintf("ext2: %s: no room for a checksum in directory inode %u\n", fs->dev->name, dir->ino);
            err = -EIO;
            break;
        }
        wr16(buf + pos + 4, e.rec - 12);
        err = dir_write(dir, (uint32_t)blk, buf);
    }
    if (err == 0)
    {
        dir->in.flags &= ~INDEX_FL;
        write_inode(dir);
    }
    kfree(buf);
    return err;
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

    if ((err = dir_unindex(dir)) < 0)
        goto out;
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
        for (uint32_t pos = 0; pos < fs->bs - tail_size(fs); pos += e.rec) // not into the checksum tail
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
        rec = fs->bs - tail_size(fs);
        set_size(dir, dir->vn.size + fs->bs);
    }

    wr32(buf + at, ino);
    wr16(buf + at + 4, rec);
    buf[at + 6] = len;
    buf[at + 7] = fs->filetype ? type : 0;
    memcpy(buf + at + 8, name, len);
    if (dir_write(dir, (uint32_t)blk, buf) < 0)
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
    int err = dir_unindex(dir);
    if (err == 0)
        err = disk_rw(fs, (uint64_t)w->blk * fs->bs, buf, fs->bs, false);
    if (err == 0)
    {
        if (w->prev >= 0) // the previous entry takes over the space
            wr16(buf + w->prev + 4, rd16(buf + w->prev + 4) + rd16(buf + w->pos + 4));
        else
            wr32(buf + w->pos, 0);
        err = dir_write(dir, w->blk, buf);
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
            if (blk < 0 || (blk > 0 && (vn->type == VFS_FILE ? data_rw : disk_rw)(fs, (uint64_t)blk * fs->bs + in, (uint8_t *)buf + done, chunk, false) < 0))
            {
                err = blk < 0 ? blk : -EIO;
                break;
            }
            if (blk == 0)
                memset((uint8_t *)buf + done, 0, chunk);
            done += chunk;
        }
    }
    fs_unlock(fs);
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
        if (blk <= 0 || (vn->type == VFS_FILE ? data_rw : disk_rw)(fs, (uint64_t)blk * fs->bs + in, (uint8_t *)buf + done, chunk, true) < 0)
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

static int64_t ext2_swap_file(struct vnode *vn, struct block_dev **dev, uint64_t *sectors, uint64_t count)
{
    struct ext2_node *n = (struct ext2_node *)vn;
    struct ext2_fs *fs = n->fs;
    int64_t err = 0;
    mutex_lock(&fs->lock);
    if (dev == NULL)
        vn->seals = 0;
    else if (fs->readonly || vn->seals != 0 || __atomic_load_n(&vn->writers, __ATOMIC_SEQ_CST) > 0)
        err = fs->readonly ? -EROFS : -EBUSY;
    else
    {
        uint64_t per = PAGE_SIZE / fs->bs, ss = fs->dev->sector_size;
        for (uint64_t i = 0; i < count * per && err == 0; i++)
        {
            int64_t blk = bmap(n, i, false);
            if (blk <= 0 || (i % per != 0 && (uint64_t)blk * (fs->bs / ss) != sectors[i / per] + i % per * (fs->bs / ss)))
                err = blk < 0 ? blk : -EINVAL;
            else if (i % per == 0)
                sectors[i / per] = (uint64_t)blk * (fs->bs / ss);
        }
        if (err == 0)
        {
            *dev = fs->dev;
            __atomic_store_n(&vn->seals, SEAL_WRITE | SEAL_SHRINK | SEAL_GROW, __ATOMIC_SEQ_CST); // mmap looks at them too
        }
    }
    fs_unlock(fs);
    return err;
}

static int64_t ext2_write(struct vnode *vn, uint64_t off, const void *buf, uint64_t len)
{
    struct ext2_node *n = (struct ext2_node *)vn;
    mutex_lock(&n->fs->lock);
    int64_t r = n->fs->readonly ? -EROFS : vn->seals ? -ETXTBSY : write_locked(n, off, buf, len);
    fs_unlock(n->fs);
    return r;
}

static int ext2_truncate(struct vnode *vn, uint64_t size)
{
    struct ext2_node *n = (struct ext2_node *)vn;
    mutex_lock(&n->fs->lock);
    int err = n->fs->readonly ? -EROFS : vn->seals ? -ETXTBSY : truncate_locked(n, size);
    fs_unlock(n->fs);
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
    fs_unlock(dir->fs);
    return n != NULL ? &n->vn : NULL;
}

struct index_arg { uint64_t index; struct entry found; };

static bool nth_entry(struct entry *e, void *arg)
{
    struct index_arg *a = arg;
    if (is_dot(e) || e->at < a->index) // the first entry at index or after: removing others moves none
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
        out->next = a.found.at + 1;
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
    fs_unlock(fs);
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
        fs_unlock(fs);
        return err;
    }

    uint32_t ino = alloc_inode(fs, (dir->ino - 1) / fs->inodes_per_group, is_dir);
    if (ino == 0)
    {
        fs_unlock(fs);
        return -ENOSPC;
    }

    // a fresh inode: zero the whole on-disk slot, then fill in the part we know
    uint64_t at = inode_off(fs, ino);
    put_bytes(fs, at, fs->zero, fs->inode_size);
    struct ext2_node *n = kmalloc(sizeof(*n));
    memset(n, 0, sizeof(*n));
    uint32_t t = now();
    n->in = (struct ext2_inode){ .mode = is_dir ? S_IFDIR : type == VFS_LINK ? S_IFLNK : type == VFS_SOCK ? S_IFSOCK : S_IFREG,
                                 .links = is_dir ? 2 : 1, .atime = t, .ctime = t, .mtime = t };
    n->vn = (struct vnode){ .type = type, .size = 0, .refs = 1, .ops = &ext2_ops };
    n->fs = fs;
    n->ino = ino;
    store_attrs(n, mode, uid, gid);
    n->next = fs->nodes;
    fs->nodes = n;
    if (fs->extents && (type == VFS_FILE || is_dir || (type == VFS_LINK && tlen >= sizeof(n->in.block))))
    {
        n->in.flags |= EXTENTS_FL; // an empty tree: a leaf root with room for 4 extents
        wr16((uint8_t *)n->in.block, EXT_MAGIC);
        wr16((uint8_t *)n->in.block + 4, 4);
    }
    if (fs->inode_size >= 128 + 32)
    {
        uint8_t x[2];
        wr16(x, 32); // i_extra_isize: the fields Linux has today (times' high bits, creation time, checksum)
        put_bytes(fs, at + I_EXTRA_ISIZE, x, 2);
    }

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
            wr16(buf + 16, fs->bs - 12 - tail_size(fs));
            buf[18] = 2;
            buf[19] = fs->filetype ? FT_DIR : 0;
            buf[20] = buf[21] = '.';
            err = dir_write(n, (uint32_t)blk, buf);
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
    fs_unlock(fs);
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
    fs_unlock(fs);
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
        if (n->in.links == 0 && __atomic_load_n(&n->vn.refs, __ATOMIC_ACQUIRE) > 1)
            orphan_add(n); // still open: freed at its last close, or at the next mount after a cut
    }
    if (n != NULL)
        put_locked(n); // frees it now unless it is still open
    fs_unlock(fs);
    return err;
}

// points the directory entry at w to ino (of file type type)
static int set_entry(struct ext2_node *dir, const struct where *w, uint32_t ino, uint8_t type)
{
    struct ext2_fs *fs = dir->fs;
    uint8_t *buf = kmalloc(fs->bs);
    int err = dir_unindex(dir);
    if (err == 0)
        err = disk_rw(fs, (uint64_t)w->blk * fs->bs, buf, fs->bs, false);
    if (err == 0)
    {
        wr32(buf + w->pos, ino);
        if (fs->filetype)
            buf[w->pos + 7] = type;
        err = dir_write(dir, w->blk, buf);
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
            if (t->in.links == 0 && __atomic_load_n(&t->vn.refs, __ATOMIC_ACQUIRE) > 1)
                orphan_add(t);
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
    fs_unlock(fs);
    return err;
}

static void ext2_put(struct vnode *vn)
{
    struct ext2_node *n = (struct ext2_node *)vn;
    struct ext2_fs *fs = n->fs;
    mutex_lock(&fs->lock);
    put_locked(n);
    fs_unlock(fs);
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
    fs_unlock(n->fs);
    return err;
}

static int ext2_settimes(struct vnode *vn, int64_t atime, int64_t mtime)
{
    struct ext2_node *n = (struct ext2_node *)vn;
    mutex_lock(&n->fs->lock);
    int err = n->fs->readonly ? -EROFS : 0;
    if (err == 0)
    {
        n->in.atime = (uint32_t)atime, n->in.mtime = (uint32_t)mtime, n->in.ctime = now();
        vn->atime = atime, vn->mtime = mtime;
        write_inode(n);
    }
    fs_unlock(n->fs);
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
    commit(fs);
    fs_unlock(fs);
}

static bool ext2_release(struct vnode *root)
{
    struct ext2_fs *fs = ((struct ext2_node *)root)->fs;
    mutex_lock(&fs->lock);
    bool busy = fs->nodes != (struct ext2_node *)root || fs->nodes->next != NULL || __atomic_load_n(&root->refs, __ATOMIC_ACQUIRE) != 1;
    fs_unlock(fs);
    if (busy)
        return false;
    ext2_unmount(root);
    journalled_remove(fs);
    kfree(fs->freed);
    for (uint32_t i = 0; i < fs->tx_max; i++)
        kfree(fs->tx_data[i]);
    kfree(fs->j_buf);
    kfree(fs->j_map);
    kfree(fs->zero);
    kfree(root);
    kfree(fs);
    return true;
}

// M59b. The lock is held for one group at a time, so nobody takes a block of it before the disk has been told
static int64_t ext2_trim(struct vnode *node, uint64_t start, uint64_t len, uint64_t min)
{
    struct ext2_fs *fs = ((struct ext2_node *)node)->fs;
    uint64_t end = len > UINT64_MAX - start ? UINT64_MAX : start + len;
    uint32_t ss = fs->dev->sector_size;
    uint8_t *map = kmalloc(fs->bs);
    int64_t done = 0, err = 0;
    for (uint32_t g = 0; g < fs->groups && err == 0; g++)
    {
        uint64_t first = fs->first_data_block + (uint64_t)g * fs->blocks_per_group;
        if (first * fs->bs >= end || (first + fs->blocks_per_group) * fs->bs <= start)
            continue;
        mutex_lock(&fs->lock);
        commit(fs);   // what was freed is free
        uint32_t count = fs->readonly ? 0 : group_map(fs, g, map, false, NULL);
        if (fs->readonly)
            err = -EROFS;
        commit(fs);   // group_map may have made the bitmap
        if (count != 0)
            block_sync(); // that these are free is on the disk before they are lost
        for (uint32_t i = 0, from; i < count && err == 0; )
        {
            for (; i < count && ((map[i / 8] & (1 << (i % 8))) || (first + i) * fs->bs < start); i++)
                ;
            for (from = i; i < count && !(map[i / 8] & (1 << (i % 8))) && (first + i + 1) * fs->bs <= end; i++)
                ;
            uint64_t bytes = (uint64_t)(i - from) * fs->bs;
            if (bytes == 0)
                break; // past end
            if (bytes >= min && (err = block_trim(fs->dev, (first + from) * fs->bs / ss, bytes / ss)) == 0)
                done += bytes;
        }
        fs_unlock(fs);
    }
    kfree(map);
    return err < 0 ? err : done;
}

static int ext2_extent(struct vnode *node, uint64_t at, struct vfs_extent *out)
{
    struct ext2_node *n = (struct ext2_node *)node;
    uint32_t bs = n->fs->bs;
    int64_t blk = 0, next;
    uint64_t fb = at / bs, count = 0;
    mutex_lock(&n->fs->lock);
    uint64_t blocks = n->in.blocks != 0 ? (n->vn.size + bs - 1) / bs : 0; // a short link has none
    for (; fb < blocks && (blk = bmap(n, fb, false)) == 0; fb++)
        ;
    if (blk > 0)
        for (count = 1; count < 32768 && fb + count < blocks && (next = bmap(n, fb + count, false)) == blk + (int64_t)count; count++)
            ;
    fs_unlock(n->fs);
    *out = (struct vfs_extent){ fb * bs, (uint64_t)blk * bs, count * bs };
    return blk < 0 ? (int)blk : blk > 0;
}

static void ext2_space(struct vnode *node, struct vfs_space *out)
{
    struct ext2_fs *fs = ((struct ext2_node *)node)->fs;
    mutex_lock(&fs->lock);
    *out = (struct vfs_space){ fs->bs, fs->blocks_count, fs->free_blocks, (uint64_t)fs->groups * fs->inodes_per_group, fs->free_inodes };
    mutex_unlock(&fs->lock);
}

static const struct vnode_ops ext2_ops = {
    .space = ext2_space, .trim = ext2_trim, .extent = ext2_extent,
    .swap_file = ext2_swap_file,
    .getxattr = ext2_getxattr,
    .setxattr = ext2_setxattr,
    .read = ext2_read,
    .write = ext2_write,
    .truncate = ext2_truncate,
    .lookup = ext2_lookup,
    .readdir = ext2_readdir,
    .create = ext2_create,
    .unlink = ext2_unlink,
    .put = ext2_put,
    .unmount = ext2_unmount,
    .release = ext2_release,
    .setattr = ext2_setattr,
    .settimes = ext2_settimes,
    .rename = ext2_rename,
    .link = ext2_link,
    .symlink = ext2_symlink,
    .readlink = ext2_readlink,
};

// the journal's next block after i: it wraps from its end back to s_first
static uint32_t journal_next(struct ext2_fs *fs, uint32_t i)
{
    return i + 1 >= fs->j_len ? fs->j_first : i + 1;
}

// the home blocks a descriptor names, in order; -> how many (at most max)
static uint32_t descriptor_tags(struct ext2_fs *fs, const uint8_t *d, uint32_t *blk, uint16_t *flags, uint32_t max)
{
    uint32_t n = 0;
    for (uint32_t pos = 12; pos + 8 <= fs->bs && n < max;)
    {
        blk[n] = be32(d + pos);
        flags[n] = be16(d + pos + 6);
        pos += 8 + (flags[n] & JBD2_FLAG_SAME_UUID ? 0 : 16);
        if (flags[n++] & JBD2_FLAG_LAST_TAG)
            break;
    }
    return n;
}

// Replays the committed transactions in the journal (left by a power cut, ours or Linux's):
// a first pass finds where they end and what they revoke, a second writes their blocks home.
static bool journal_replay(struct ext2_fs *fs, uint32_t start)
{
    uint8_t *d = kmalloc(fs->bs), *data = kmalloc(fs->bs);
    uint32_t *tags = kmalloc(fs->bs / 8 * sizeof(*tags));
    uint16_t *flags = kmalloc(fs->bs / 8 * sizeof(*flags));
    struct { uint32_t blk, seq; } *revoked = kmalloc(REVOKES_MAX * sizeof(*revoked));
    uint32_t nrevoked = 0, end = fs->j_seq, replayed = 0;
    bool ok = true;

    for (int pass = 0; pass < 2 && ok; pass++)
    {
        uint32_t i = start, seq = fs->j_seq;
        for (uint32_t steps = 0; steps < fs->j_len && (pass == 0 || seq < end); steps++)
        {
            if (raw_rw(fs, (uint64_t)journal_block(fs, i) * fs->bs, d, fs->bs, false) < 0)
            {
                ok = false;
                break;
            }
            if (be32(d) != JBD2_MAGIC || be32(d + 8) != seq)
                break; // the log ends here
            uint32_t type = be32(d + 4);
            if (type == JBD2_DESCRIPTOR)
            {
                uint32_t n = descriptor_tags(fs, d, tags, flags, fs->bs / 8);
                for (uint32_t t = 0; t < n; t++)
                {
                    i = journal_next(fs, i);
                    bool skip = false;
                    for (uint32_t r = 0; r < nrevoked && !skip; r++)
                        skip = revoked[r].blk == tags[t] && revoked[r].seq >= seq;
                    if (pass == 0 || skip)
                        continue;
                    if (raw_rw(fs, (uint64_t)journal_block(fs, i) * fs->bs, data, fs->bs, false) < 0
                        || tags[t] >= fs->blocks_count)
                    {
                        ok = false;
                        break;
                    }
                    if (flags[t] & JBD2_FLAG_ESCAPE)
                        wbe32(data, JBD2_MAGIC);
                    ok &= raw_rw(fs, (uint64_t)tags[t] * fs->bs, data, fs->bs, true) == 0;
                    replayed++;
                }
            }
            if (!ok)
                break;
            else if (type == JBD2_COMMIT)
            {
                seq++;
                if (pass == 0)
                    end = seq;
            }
            else if (type == JBD2_REVOKE && pass == 0)
            {
                uint32_t used = be32(d + 12); // bytes, its 16-byte header included
                for (uint32_t pos = 16; pos + 4 <= used && pos + 4 <= fs->bs && nrevoked < REVOKES_MAX; pos += 4)
                {
                    revoked[nrevoked].blk = be32(d + pos);
                    revoked[nrevoked++].seq = seq;
                }
                ok &= nrevoked < REVOKES_MAX;
            }
            else if (type != JBD2_REVOKE && type != JBD2_DESCRIPTOR)
                break;
            i = journal_next(fs, i);
        }
    }
    if (ok)
    {
        kprintf("ext2: %s: journal replayed: %u transactions, %u blocks\n", fs->dev->name, end - fs->j_seq, replayed);
        fs->j_seq = end;
        journal_write_sb(fs, 0);
    }
    kfree(revoked);
    kfree(flags);
    kfree(tags);
    kfree(data);
    kfree(d);
    return ok;
}

// Finds the journal (inode s_journal_inum), replays it if a cut left transactions in it, and gets
// the transaction buffers ready. NULL, or why the filesystem can only be mounted read-only.
static const char *journal_open(struct ext2_fs *fs, uint32_t ino, const uint8_t *sb_uuid)
{
    struct ext2_node *j = get_node(fs, ino);
    if (j == NULL || j->vn.type != VFS_FILE)
        return "no journal inode";
    uint8_t *sb = kmalloc(fs->bs);
    int64_t b0 = bmap(j, 0, false);
    const char *why = NULL;
    if (b0 <= 0 || raw_rw(fs, (uint64_t)b0 * fs->bs, sb, fs->bs, false) < 0 || be32(sb) != JBD2_MAGIC
        || (be32(sb + 4) != JBD2_SUPERBLOCK_V1 && be32(sb + 4) != JBD2_SUPERBLOCK_V2))
        why = "no journal superblock";
    else if (be32(sb + 12) != fs->bs)
        why = "the journal's block size differs";
    else if (be32(sb + 4) == JBD2_SUPERBLOCK_V2 && (be32(sb + 40) & ~JBD2_INCOMPAT_REVOKE))
        why = "journal features we don't know (64-bit, checksums)";
    fs->j_len = be32(sb + 16);
    fs->j_first = be32(sb + 20);
    fs->j_seq = be32(sb + 24);
    uint32_t start = be32(sb + 28);
    if (why == NULL && (fs->j_len < 16 || fs->j_first == 0 || fs->j_first >= fs->j_len
                        || (uint64_t)fs->j_len * fs->bs > j->vn.size))
        why = "broken journal superblock";
    if (why == NULL)
    {
        fs->j_map = kmalloc(fs->j_len * sizeof(*fs->j_map));
        for (uint32_t i = 0; i < fs->j_len && why == NULL; i++)
        {
            int64_t blk = bmap(j, i, false);
            if (blk <= 0)
                why = "a hole in the journal";
            else
                fs->j_map[i] = (uint32_t)blk;
        }
    }
    memcpy(fs->j_uuid, be32(sb + 4) == JBD2_SUPERBLOCK_V2 ? sb + 48 : sb_uuid, 16);
    kfree(sb);
    put_locked(j);
    if (why != NULL)
        return why;
    if (start != 0 && !journal_replay(fs, start))
        return "the journal could not be replayed";
    fs->tx_max = (fs->bs - 28) / 8;
    if (fs->tx_max > TX_MAX)
        fs->tx_max = TX_MAX;
    if (fs->tx_max > (fs->j_len - fs->j_first) / 2 - 3) // a block between the halves: a replay of the first does not run into the second
        fs->tx_max = (fs->j_len - fs->j_first) / 2 - 3;
    fs->j_at = fs->j_first;
    for (uint32_t i = 0; i < fs->tx_max; i++)
        fs->tx_data[i] = kmalloc(fs->bs);
    fs->j_buf = kmalloc(fs->bs);
    fs->freed = kmalloc(fs->groups * sizeof(*fs->freed));
    memset(fs->freed, 0, fs->groups * sizeof(*fs->freed));
    fs->journal = true;
    return NULL;
}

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
    uint32_t compat = rev >= 1 ? rd32(sb + SB_COMPAT) : 0;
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
    fs->desc_size = (incompat & INCOMPAT_64BIT) ? 64 : 32;
    fs->extents = incompat & INCOMPAT_EXTENTS;
    fs->sparse = ro_compat & RO_COMPAT_SPARSE;
    fs->reserved_gdt = rev >= 1 ? rd16(sb + SB_RESERVED_GDT) : 0;
    fs->csum = ro_compat & RO_COMPAT_METADATA_CSUM;
    fs->seed = (incompat & INCOMPAT_CSUM_SEED) ? rd32(sb + SB_CSUM_SEED) : crc32c(~0u, sb + SB_UUID, 16);
    fs->mount_state = rd16(sb + SB_STATE);

    if (fs->bs == 0)
        why = "block size above 4 KiB";
    else if (incompat & ~(INCOMPAT_FILETYPE | INCOMPAT_RECOVER | INCOMPAT_EXTENTS | INCOMPAT_64BIT | INCOMPAT_FLEX_BG | INCOMPAT_CSUM_SEED))
        why = "unsupported features (meta_bg, inline data, encryption, ...)";
    else if ((incompat & INCOMPAT_64BIT) && (rd32(sb + SB_BLOCKS_HI) != 0 || rd16(sb + SB_DESC_SIZE) != 64))
        why = "over 2^32 blocks, or group descriptors not of 64 bytes";
    else if ((ro_compat & RO_COMPAT_METADATA_CSUM) && crc32c(~0u, sb, SB_CHECKSUM) != rd32(sb + SB_CHECKSUM))
        why = "bad superblock checksum";
    else if ((incompat & INCOMPAT_RECOVER) && !(compat & COMPAT_HAS_JOURNAL))
        why = "a journal to replay but no journal";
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

    if ((compat & COMPAT_HAS_JOURNAL) && !fs->readonly)
    {
        const char *jwhy = journal_open(fs, rd32(sb + SB_JOURNAL_INUM), sb + SB_UUID);
        if (jwhy != NULL)
        {
            fs->readonly = true;
            kprintf("ext2: %s: journal: %s, mounted read-only\n", dev->name, jwhy);
        }
        else if (incompat & INCOMPAT_RECOVER) // replayed (or it was empty after all)
        {
            uint8_t b[4];
            wr32(b, incompat & ~INCOMPAT_RECOVER);
            put_bytes(fs, 1024 + SB_INCOMPAT, b, 4);
        }
    }
    else if (incompat & INCOMPAT_RECOVER)
    {
        fs->readonly = true;
        kprintf("ext2: %s: a journal to replay, mounted read-only\n", dev->name);
    }
    // with a journal a cut leaves nothing to check: the state stays valid while mounted
    if (!(fs->mount_state & STATE_VALID) && !fs->journal)
        kprintf("ext2: %s was not unmounted cleanly\n", dev->name);
    if (!fs->readonly)
    {
        // mounted: not clean until unmount writes mount_state back
        uint8_t b[2];
        wr16(b, fs->journal ? fs->mount_state | STATE_VALID : fs->mount_state & ~STATE_VALID);
        put_bytes(fs, 1024 + SB_STATE, b, 2);
        wr16(b, rd16(sb + SB_MNT_COUNT) + 1);
        put_bytes(fs, 1024 + SB_MNT_COUNT, b, 2);
        put32(fs, 1024 + SB_MTIME, now());
        commit(fs);

        // what a cut left on the orphan list (ours or Linux's) is freed now
        uint32_t ino = get32(fs, 1024 + SB_LAST_ORPHAN), freed = 0;
        put32(fs, 1024 + SB_LAST_ORPHAN, 0);
        for (uint32_t guard = 0; ino != 0 && guard < fs->inodes_per_group * fs->groups; guard++)
        {
            struct ext2_node *n = get_node(fs, ino);
            if (n == NULL)
                break;
            ino = n->in.dtime;
            n->in.dtime = 0;
            if (n->in.links != 0) // Linux also lists files it was truncating: those stay
                write_inode(n);
            else
                freed++;
            put_locked(n); // links 0: the inode and its blocks go
        }
        commit(fs);
        if (freed != 0)
            kprintf("ext2: %s: freed %u orphaned inodes\n", dev->name, freed);
    }
    kfree(sb);
    if (fs->journal)
        journalled_add(fs);

    kprintf("ext2: %s: %u-byte blocks, %u groups, %u of %u blocks free%s%s\n", dev->name, fs->bs, fs->groups,
            fs->free_blocks, fs->blocks_count, fs->journal ? ", journalled" : "", fs->extents ? ", ext4" : "");
    return &root->vn;

fail:
    kfree(sb);
    kfree(fs);
    return NULL;
}
