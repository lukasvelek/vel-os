// FAT32: a boot sector (BPB), file allocation tables (a linked list of clusters per file, the
// same table kept in every FAT copy) and directories made of 32-byte entries. A long name is
// a run of LFN entries just before the file's short (8.3) entry.
//
// Like ext2.c: one mutex per filesystem held across disk I/O, and every write goes straight
// to the disk. A file is known by where its short entry is on disk, since FAT has no inodes.
#include <stdint.h>
#include <stdbool.h>
#include "fs/fat.h"
#include "fs/pcache.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "drivers/rtc.h"
#include "lib/string.h"
#include "mm/heap.h"

#define ATTR_VOLUME  0x08
#define ATTR_DIR     0x10
#define ATTR_ARCHIVE 0x20
#define ATTR_LFN     0x0F
#define EOC          0x0FFFFFFF   // end of a cluster chain (anything >= 0x0FFFFFF8 is one)
#define FREE_SLOT    0xE5
#define LFN_CHARS    13
#define MAX_FILE     0xFFFFFFFFull

struct fat_node;

struct fat_fs {
    struct block_dev *dev;
    struct mutex lock;
    uint32_t cluster_bytes, clusters;   // clusters 2 .. clusters + 1 exist
    uint64_t fat, fat_bytes, data;      // byte offsets: first FAT, its size, cluster 2
    uint32_t fats, root_cluster, next_free;
    bool readonly;
    bool written;                       // since it was mounted
    uint64_t info;                      // FSInfo's offset, 0: none
    uint8_t *zero;                      // a cluster of zeros
    struct fat_node *nodes;             // the vnodes in use
    uint32_t devno;                     // st_dev (vfs_new_dev)
};

struct fat_node {
    struct vnode vn;            // first, so a vnode * is a fat_node *
    struct fat_fs *fs;
    uint64_t entry;             // disk offset of its short entry; 0 for the root directory
    uint32_t first;             // first cluster, 0 for an empty file
    bool deleted;               // unlinked while open: the clusters go at the last put
    uint32_t hint_index, hint;  // the last cluster looked up and its index in the chain
    struct fat_node *next;
};

static const struct vnode_ops fat_ops;

// FAT has no owners or permissions: everything belongs to root, rwxr-xr-x (as Linux mounts it by
// default), so only root changes the ESP
#define FAT_MODE 0755

static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v); wr16(p + 2, v >> 16); }

// The first write marks the volume: the "dirty" flag in the boot sector, which Linux sets while mounted, and FSInfo's free count as
// unknown, since it goes stale. Not before: mounting another system's partition only to look must not change it
static void first_write(struct fat_fs *fs)
{
    uint8_t unknown[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF }, b;
    fs->written = true;
    if (fs->info != 0)
        block_access(fs->dev, fs->info + 488, unknown, 8, true);
    if (block_access(fs->dev, 0x41, &b, 1, false) >= 0)
    {
        b |= 1;
        block_access(fs->dev, 0x41, &b, 1, true);
    }
}

static int disk_rw(struct fat_fs *fs, uint64_t off, void *buf, uint64_t len, bool write)
{
    if (write && !fs->written)
        first_write(fs);
    return block_access(fs->dev, off, buf, len, write) < 0 ? -EIO : 0;
}

static uint64_t cluster_off(struct fat_fs *fs, uint32_t c)
{
    return fs->data + (uint64_t)(c - 2) * fs->cluster_bytes;
}

static bool valid_cluster(struct fat_fs *fs, uint32_t c)
{
    return c >= 2 && c < fs->clusters + 2;
}

// FAT date and time of now (the RTC holds UTC, so these are UTC too)
static void fat_time(uint16_t *date, uint16_t *time)
{
    int64_t secs = (int64_t)(rtc_realtime_ns() / 1000000000);
    int64_t days = secs / 86400, rem = secs % 86400;
    // days since 1970 to a civil date (Howard Hinnant's algorithm)
    int64_t z = days + 719468, era = z / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9, y = yoe + era * 400 + (m <= 2);
    if (y < 1980)
        y = 1980, m = 1, d = 1;
    *date = (uint16_t)((y - 1980) << 9 | m << 5 | d);
    *time = (uint16_t)((rem / 3600) << 11 | (rem / 60 % 60) << 5 | (rem % 60) / 2);
}

// ---- the allocation table ----

static uint32_t fat_get(struct fat_fs *fs, uint32_t c)
{
    uint8_t b[4] = { 0xFF, 0xFF, 0xFF, 0x0F }; // a read error looks like the end of the chain
    if (disk_rw(fs, fs->fat + (uint64_t)c * 4, b, 4, false) < 0)
        kprintf("fat: %s: cannot read the FAT\n", fs->dev->name);
    return rd32(b) & 0x0FFFFFFF;
}

// in every copy; the top 4 bits are reserved and kept
static void fat_set(struct fat_fs *fs, uint32_t c, uint32_t value)
{
    for (uint32_t i = 0; i < fs->fats; i++)
    {
        uint64_t off = fs->fat + i * fs->fat_bytes + (uint64_t)c * 4;
        uint8_t b[4] = { 0 };
        if (disk_rw(fs, off, b, 4, false) < 0)
            continue;
        wr32(b, (rd32(b) & 0xF0000000) | value);
        if (disk_rw(fs, off, b, 4, true) < 0)
            kprintf("fat: %s: cannot write FAT %u\n", fs->dev->name, i);
    }
}

// a free cluster, zeroed and marked as the end of a chain; 0 if the disk is full
static uint32_t alloc_cluster(struct fat_fs *fs)
{
    for (uint32_t i = 0; i < fs->clusters; i++)
    {
        uint32_t c = 2 + (fs->next_free - 2 + i) % fs->clusters;
        if (fat_get(fs, c) != 0)
            continue;
        if (disk_rw(fs, cluster_off(fs, c), fs->zero, fs->cluster_bytes, true) < 0)
            return 0;
        fat_set(fs, c, EOC);
        fs->next_free = c + 1 < fs->clusters + 2 ? c + 1 : 2;
        return c;
    }
    return 0;
}

static void free_chain(struct fat_fs *fs, uint32_t c)
{
    for (uint32_t i = 0; valid_cluster(fs, c) && i < fs->clusters; i++)
    {
        uint32_t next = fat_get(fs, c);
        fat_set(fs, c, 0);
        c = next;
    }
}

// The cluster at index in n's chain; 0 past the end, -errno. With alloc the chain is made
// long enough (new clusters are zeroed); the caller updates the entry if n->first changes.
static int64_t cluster_at(struct fat_node *n, uint32_t index, bool alloc)
{
    struct fat_fs *fs = n->fs;
    uint32_t c = n->first, i = 0;

    if (c == 0)
    {
        if (!alloc)
            return 0;
        if ((c = alloc_cluster(fs)) == 0)
            return -ENOSPC;
        n->first = c;
    }
    if (n->hint != 0 && n->hint_index <= index)
        c = n->hint, i = n->hint_index;

    for (; i < index; i++)
    {
        uint32_t next = fat_get(fs, c);
        if (!valid_cluster(fs, next))
        {
            if (next < 0x0FFFFFF8 && next != 0)
                kprintf("fat: %s: broken cluster chain\n", fs->dev->name);
            if (!alloc)
                return 0;
            if ((next = alloc_cluster(fs)) == 0)
                return -ENOSPC;
            fat_set(fs, c, next);
        }
        c = next;
    }
    n->hint = c;
    n->hint_index = index;
    return c;
}

// ---- directory entries ----

// slot i of directory d: its disk offset and 32 bytes. 1, 0 past the end of the chain, -errno.
// With alloc, the chain grows to hold slot i (new slots are zero: end-of-directory markers).
static int slot_at(struct fat_node *d, uint32_t i, uint64_t *off, uint8_t e[32], bool alloc)
{
    struct fat_fs *fs = d->fs;
    int64_t c = cluster_at(d, (uint64_t)i * 32 / fs->cluster_bytes, alloc);
    if (c <= 0)
        return (int)c;
    *off = cluster_off(fs, (uint32_t)c) + (uint64_t)i * 32 % fs->cluster_bytes;
    return disk_rw(fs, *off, e, 32, false) < 0 ? -EIO : 1;
}

static uint8_t lfn_checksum(const uint8_t *short_name)
{
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++)
        sum = ((sum & 1) << 7) + (sum >> 1) + short_name[i];
    return sum;
}

// where the 13 characters of an LFN entry are
static const uint8_t lfn_at[LFN_CHARS] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };

struct fat_entry {
    char name[VFS_NAME_MAX + 1];    // the long name (UTF-8) if it has one, else the 8.3 name
    uint8_t raw[32];                // the short entry
    uint64_t off;                   // its disk offset
    uint32_t first_slot, slot;      // its first LFN slot (or the short one) and its short slot
};

// appends UCS-2 character ch to s as UTF-8; false if it doesn't fit
static bool put_utf8(char *s, size_t *len, uint16_t ch)
{
    uint8_t b[3];
    int n = ch < 0x80 ? 1 : ch < 0x800 ? 2 : 3;
    if (n == 1)
        b[0] = ch;
    else if (n == 2)
        b[0] = 0xC0 | ch >> 6, b[1] = 0x80 | (ch & 0x3F);
    else
        b[0] = 0xE0 | ch >> 12, b[1] = 0x80 | (ch >> 6 & 0x3F), b[2] = 0x80 | (ch & 0x3F);
    if (*len + n > VFS_NAME_MAX)
        return false;
    memcpy(s + *len, b, n);
    *len += n;
    return true;
}

static void short_name(const uint8_t *raw, char *out)
{
    size_t len = 0;
    for (int i = 0; i < 8 && raw[i] != ' '; i++)
    {
        char ch = i == 0 && raw[0] == 0x05 ? (char)0xE5 : (char)raw[i];
        out[len++] = (raw[12] & 0x08) && ch >= 'A' && ch <= 'Z' ? ch + 32 : ch;
    }
    if (raw[8] != ' ')
        out[len++] = '.';
    for (int i = 8; i < 11 && raw[i] != ' '; i++)
        out[len++] = (raw[12] & 0x10) && raw[i] >= 'A' && raw[i] <= 'Z' ? raw[i] + 32 : raw[i];
    out[len] = '\0';
}

// The next file or directory in d at or after slot *pos; *pos moves past it.
// 1 found, 0 at the end, -errno.
static int next_entry(struct fat_node *d, uint32_t *pos, struct fat_entry *out)
{
    uint16_t lfn[20 * LFN_CHARS];
    int expect = 0;     // the LFN sequence number wanted next; 0: no long name pending
    int chars = 0;      // characters the pending long name has room for
    uint8_t sum = 0;
    uint32_t lfn_first = 0;

    for (;; (*pos)++)
    {
        uint8_t *e = out->raw;
        int r = slot_at(d, *pos, &out->off, e, false);
        if (r <= 0)
            return r;
        if (e[0] == 0)
            return 0; // end of the directory
        if (e[0] == FREE_SLOT)
        {
            expect = 0;
            continue;
        }
        if (e[11] == ATTR_LFN)
        {
            int seq = e[0] & 0x1F;
            if (e[0] & 0x40)
            {
                expect = seq, sum = e[13], lfn_first = *pos, chars = seq * LFN_CHARS;
                for (int i = 0; i < seq * LFN_CHARS && i < 20 * LFN_CHARS; i++)
                    lfn[i] = 0xFFFF;
            }
            if (seq == 0 || seq > 20 || seq != expect || e[13] != sum)
            {
                expect = 0; // a broken run: ignore it
                continue;
            }
            for (int i = 0; i < LFN_CHARS; i++)
                lfn[(seq - 1) * LFN_CHARS + i] = rd16(e + lfn_at[i]);
            expect--;
            if (expect == 0)
                expect = -1; // complete: the short entry comes next
            continue;
        }
        if (e[11] & ATTR_VOLUME)
        {
            expect = 0;
            continue;
        }

        // a short entry: use the long name if a complete one with its checksum came before it
        size_t len = 0;
        bool ok = expect == -1 && lfn_checksum(e) == sum;
        for (int i = 0; ok && i < chars && lfn[i] != 0 && lfn[i] != 0xFFFF; i++) // a full last part has no NUL
            ok = put_utf8(out->name, &len, lfn[i]);
        if (ok && len > 0)
        {
            out->name[len] = '\0';
            out->first_slot = lfn_first;
        }
        else
        {
            short_name(e, out->name);
            out->first_slot = *pos;
        }
        out->slot = (*pos)++;
        return 1;
    }
}

static bool is_dot_name(const char *name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

// FAT names compare without case (ASCII only)
static bool same_name(const char *a, const char *b, size_t len)
{
    for (size_t i = 0; i < len; i++)
    {
        char x = a[i] >= 'a' && a[i] <= 'z' ? a[i] - 32 : a[i];
        char y = b[i] >= 'a' && b[i] <= 'z' ? b[i] - 32 : b[i];
        if (x != y || b[i] == '\0')
            return false;
    }
    return b[len] == '\0';
}

// name in d: 1 and its entry, 0 if there is none, -errno
static int find(struct fat_node *d, const char *name, size_t len, struct fat_entry *out)
{
    uint32_t pos = 0;
    int r;
    while ((r = next_entry(d, &pos, out)) == 1)
        if (same_name(name, out->name, len))
            return 1;
    return r;
}

// ---- nodes ----

static uint32_t entry_first(const uint8_t *raw)
{
    return (uint32_t)rd16(raw + 20) << 16 | rd16(raw + 26);
}

// the vnode for the entry at off, with a reference (lock held)
static struct fat_node *get_node(struct fat_fs *fs, uint64_t off, const uint8_t *raw)
{
    for (struct fat_node *n = fs->nodes; n != NULL; n = n->next)
    {
        if (n->entry == off)
        {
            __atomic_fetch_add(&n->vn.refs, 1, __ATOMIC_RELAXED);
            return n;
        }
    }

    struct fat_node *n = kmalloc(sizeof(*n));
    bool dir = raw[11] & ATTR_DIR;
    *n = (struct fat_node){ .vn = { .type = dir ? VFS_DIR : VFS_FILE, .size = dir ? 0 : rd32(raw + 28),
                                    .refs = 1, .ops = &fat_ops, .mode = FAT_MODE, .dev = fs->devno,
                                    .ino = off, .nlink = 1 }, // shortcut: no times for stat
                            .fs = fs, .entry = off, .first = entry_first(raw), .next = fs->nodes };
    if (n->first != 0 && !valid_cluster(fs, n->first))
    {
        kprintf("fat: %s: entry at byte %lu points outside the disk\n", fs->dev->name, off);
        n->first = 0, n->vn.size = 0;
    }
    fs->nodes = n;
    return n;
}

// writes n's first cluster and size (and the modification time) into its short entry
static void update_entry(struct fat_node *n)
{
    struct fat_fs *fs = n->fs;
    uint8_t e[32];
    if (n->entry == 0 || n->deleted || disk_rw(fs, n->entry, e, 32, false) < 0)
        return;
    wr16(e + 20, n->first >> 16);
    wr16(e + 26, n->first & 0xFFFF);
    if (n->vn.type == VFS_FILE)
    {
        wr32(e + 28, (uint32_t)n->vn.size);
        e[11] |= ATTR_ARCHIVE;
    }
    uint16_t date, time;
    fat_time(&date, &time);
    wr16(e + 22, time);
    wr16(e + 24, date);
    wr16(e + 18, date);
    if (disk_rw(fs, n->entry, e, 32, true) < 0)
        kprintf("fat: %s: cannot update a directory entry\n", fs->dev->name);
}

static void put_locked(struct fat_node *n)
{
    if (__atomic_sub_fetch(&n->vn.refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    struct fat_fs *fs = n->fs;
    struct fat_node **p = &fs->nodes;
    while (*p != NULL && *p != n)
        p = &(*p)->next;
    if (*p == n)
        *p = n->next; // deleted nodes have left the list already
    if (n->deleted && !fs->readonly)
        free_chain(fs, n->first);
    pcache_free(&n->vn);
    kfree(n);
}

// ---- vnode ops ----

static int64_t fat_read(struct vnode *vn, uint64_t off, void *buf, uint64_t len)
{
    struct fat_node *n = (struct fat_node *)vn;
    struct fat_fs *fs = n->fs;
    uint64_t done = 0;
    int64_t err = 0;

    mutex_lock(&fs->lock);
    if (off < vn->size)
    {
        if (len > vn->size - off)
            len = vn->size - off;
        while (done < len)
        {
            uint64_t at = off + done, in = at % fs->cluster_bytes;
            uint64_t chunk = fs->cluster_bytes - in < len - done ? fs->cluster_bytes - in : len - done;
            int64_t c = cluster_at(n, at / fs->cluster_bytes, false);
            if (c <= 0 || disk_rw(fs, cluster_off(fs, (uint32_t)c) + in, (uint8_t *)buf + done, chunk, false) < 0)
            {
                err = c < 0 ? c : -EIO; // a chain shorter than the size is broken too
                break;
            }
            done += chunk;
        }
    }
    mutex_unlock(&fs->lock);
    return done > 0 ? (int64_t)done : err;
}

// writes len bytes of buf (or zeros if buf is NULL) at off; lock held
static int64_t write_locked(struct fat_node *n, uint64_t off, const void *buf, uint64_t len)
{
    struct fat_fs *fs = n->fs;
    uint64_t done = 0;
    int64_t err = 0;

    if (off + len > MAX_FILE)
        return -EFBIG;
    if (off > n->vn.size)
    {
        // FAT has no holes, and the old last cluster may hold anything past the end
        err = write_locked(n, n->vn.size, NULL, off - n->vn.size);
        if (err < 0)
            return err;
    }

    uint32_t first = n->first;
    while (done < len)
    {
        uint64_t at = off + done, in = at % fs->cluster_bytes;
        uint64_t chunk = fs->cluster_bytes - in < len - done ? fs->cluster_bytes - in : len - done;
        int64_t c = cluster_at(n, at / fs->cluster_bytes, true);
        const void *src = buf != NULL ? (const uint8_t *)buf + done : fs->zero;
        if (c <= 0 || disk_rw(fs, cluster_off(fs, (uint32_t)c) + in, (void *)src, chunk, true) < 0)
        {
            err = c < 0 ? c : -EIO;
            break;
        }
        done += chunk;
    }
    if (off + done > n->vn.size)
        n->vn.size = off + done;
    if (done > 0 || n->first != first)
        update_entry(n);
    return done > 0 ? (int64_t)done : err;
}

static int64_t fat_write(struct vnode *vn, uint64_t off, const void *buf, uint64_t len)
{
    struct fat_node *n = (struct fat_node *)vn;
    mutex_lock(&n->fs->lock);
    int64_t r = n->fs->readonly ? -EROFS : write_locked(n, off, buf, len);
    mutex_unlock(&n->fs->lock);
    return r;
}

static int fat_truncate(struct vnode *vn, uint64_t size)
{
    struct fat_node *n = (struct fat_node *)vn;
    struct fat_fs *fs = n->fs;
    int err = 0;

    mutex_lock(&fs->lock);
    if (fs->readonly)
        err = -EROFS;
    else if (size > MAX_FILE)
        err = -EFBIG;
    else if (size > vn->size)
    {
        int64_t r = write_locked(n, vn->size, NULL, size - vn->size);
        err = r < 0 ? (int)r : 0;
    }
    else if (size < vn->size)
    {
        uint32_t keep = (size + fs->cluster_bytes - 1) / fs->cluster_bytes;
        if (keep == 0)
        {
            free_chain(fs, n->first);
            n->first = 0;
        }
        else
        {
            int64_t last = cluster_at(n, keep - 1, false);
            if (last > 0)
            {
                uint32_t rest = fat_get(fs, (uint32_t)last);
                fat_set(fs, (uint32_t)last, EOC);
                free_chain(fs, rest);
            }
        }
        n->hint = 0;
        vn->size = size;
        update_entry(n);
    }
    mutex_unlock(&fs->lock);
    return err;
}

static struct vnode *fat_lookup(struct vnode *vn, const char *name, size_t len)
{
    struct fat_node *d = (struct fat_node *)vn;
    struct fat_entry *e = kmalloc(sizeof(*e));
    struct fat_node *n = NULL;

    mutex_lock(&d->fs->lock);
    if (find(d, name, len, e) == 1)
    {
        // ".." of a directory in the root points at cluster 0: that is the root itself
        if (is_dot_name(e->name) && (entry_first(e->raw) == 0 || entry_first(e->raw) == d->fs->root_cluster))
            n = NULL;
        else if (!is_dot_name(e->name))
            n = get_node(d->fs, e->off, e->raw);
    }
    mutex_unlock(&d->fs->lock);
    kfree(e);
    // shortcut: "." and ".." in subdirectories are not followed (they would need the parent's
    // entry, not just its cluster); paths from the VFS don't need them yet
    return n != NULL ? &n->vn : NULL;
}

static int fat_readdir(struct vnode *vn, uint64_t index, struct vfs_dirent *out)
{
    struct fat_node *d = (struct fat_node *)vn;
    struct fat_entry *e = kmalloc(sizeof(*e));
    uint32_t pos = (uint32_t)index; // a slot number: removed entries keep their slots, so others stay put
    int r;

    mutex_lock(&d->fs->lock);
    while ((r = next_entry(d, &pos, e)) == 1 && is_dot_name(e->name))
        ;
    mutex_unlock(&d->fs->lock);
    if (r == 1)
    {
        out->next = pos;
        memcpy(out->name, e->name, strlen(e->name) + 1);
        out->type = e->raw[11] & ATTR_DIR ? VFS_DIR : VFS_FILE;
    }
    kfree(e);
    return r == 1 ? 0 : -1;
}

// name as UCS-2 for long entries; -1 if it is not valid UTF-8 or not a valid FAT name
static int to_ucs2(const char *name, size_t len, uint16_t *out)
{
    int n = 0;
    for (size_t i = 0; i < len; n++)
    {
        uint8_t c = name[i];
        uint32_t ch;
        int extra = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : -1;
        if (extra < 0 || i + extra >= len + (extra == 0))
            return -1;
        ch = extra == 0 ? c : extra == 1 ? c & 0x1F : c & 0x0F;
        for (int k = 1; k <= extra; k++)
        {
            if ((name[i + k] & 0xC0) != 0x80)
                return -1;
            ch = ch << 6 | (name[i + k] & 0x3F);
        }
        i += 1 + extra;
        if (ch < 0x20 || (ch < 0x80 && strchr("\"*/:<>?\\|", (int)ch) != NULL) || n == 255)
            return -1;
        out[n] = (uint16_t)ch;
    }
    return n;
}

// an 8.3 name for name ("~n" style), not used by any other entry in d; -errno
static int make_short(struct fat_node *d, const char *name, size_t len, uint8_t out[11])
{
    static const char ok[] = "$%'-_@~`!(){}^#&";
    const char *dot = NULL;
    for (size_t i = 0; i < len; i++)
        if (name[i] == '.')
            dot = name + i;

    char base[8], ext[3];
    int blen = 0, elen = 0;
    for (const char *p = name; p < (dot != NULL ? dot : name + len) && blen < 6; p++)
    {
        char c = *p >= 'a' && *p <= 'z' ? *p - 32 : *p;
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c != 0 && strchr(ok, c) != NULL))
            base[blen++] = c;
    }
    for (const char *p = dot != NULL ? dot + 1 : name + len; p < name + len && elen < 3; p++)
    {
        char c = *p >= 'a' && *p <= 'z' ? *p - 32 : *p;
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c != 0 && strchr(ok, c) != NULL))
            ext[elen++] = c;
    }
    if (blen == 0)
        base[blen++] = '_';

    // ~1 to ~4 first, as Windows does, then numbers from a hash of the name, so a directory of
    // similar names usually needs one scan per new name rather than one per taken number
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < len; i++)
        hash = (hash ^ (uint8_t)name[i]) * 16777619u;

    struct fat_entry *e = kmalloc(sizeof(*e));
    int result = -EEXIST;
    for (uint32_t attempt = 0; attempt < 1000 && result == -EEXIST; attempt++)
    {
        uint32_t num = attempt < 4 ? attempt + 1 : 5 + (hash + attempt) % 999990;
        char tail[8];
        int tlen = 0;
        for (uint32_t v = num; v != 0; v /= 10)
            tail[tlen++] = '0' + v % 10;
        int keep = blen < 7 - tlen ? blen : 7 - tlen;
        memset(out, ' ', 11);
        memcpy(out, base, keep);
        out[keep] = '~';
        for (int i = 0; i < tlen; i++)
            out[keep + 1 + i] = tail[tlen - 1 - i];
        memcpy(out + 8, ext, elen);

        uint32_t pos = 0;
        int r;
        while ((r = next_entry(d, &pos, e)) == 1 && memcmp(e->raw, out, 11) != 0)
            ;
        result = r < 0 ? r : r == 1 ? -EEXIST : 0;
    }
    kfree(e);
    return result;
}

static int fat_create(struct vnode *vn, const char *name, size_t len, uint32_t type, uint32_t mode,
                      uint32_t uid, uint32_t gid, struct vnode **out)
{
    (void)mode, (void)uid, (void)gid; // FAT has no owners: see FAT_MODE
    struct fat_node *d = (struct fat_node *)vn;
    struct fat_fs *fs = d->fs;
    struct fat_entry *e = kmalloc(sizeof(*e));
    uint16_t *ucs = kmalloc(256 * sizeof(uint16_t));
    uint8_t sfn[11];
    int n = to_ucs2(name, len, ucs);
    int err = 0;

    mutex_lock(&fs->lock);
    int found = find(d, name, len, e);
    if (fs->readonly)
        err = -EROFS;
    else if ((type != VFS_FILE && type != VFS_DIR) || n <= 0 || name[len - 1] == '.' || name[len - 1] == ' ')
        err = -EINVAL;
    else if (d->deleted)
        err = -ENOENT;
    else if (found != 0)
        err = found < 0 ? found : -EEXIST;
    else
        err = make_short(d, name, len, sfn);
    if (err < 0)
        goto out;

    // a run of free slots for the long entries and the short one
    uint32_t need = (n + LFN_CHARS - 1) / LFN_CHARS + 1, start = 0, run = 0;
    for (uint32_t i = 0; run < need; i++)
    {
        uint8_t slot[32];
        uint64_t off;
        int r = slot_at(d, i, &off, slot, false);
        if (r < 0)
        {
            err = r;
            goto out;
        }
        if (r == 0 || slot[0] == 0 || slot[0] == FREE_SLOT)
        {
            if (run++ == 0)
                start = i;
        }
        else
            run = 0;
    }

    uint32_t first = 0;
    if (type == VFS_DIR)
    {
        // "." and ".." ("..": cluster 0 means the root)
        if ((first = alloc_cluster(fs)) == 0)
        {
            err = -ENOSPC;
            goto out;
        }
        uint8_t dots[64] = { 0 };
        memset(dots, ' ', 11);
        memset(dots + 32, ' ', 11);
        dots[0] = dots[32] = dots[33] = '.';
        dots[11] = dots[43] = ATTR_DIR;
        wr16(dots + 20, first >> 16);
        wr16(dots + 26, first & 0xFFFF);
        uint32_t parent = d->entry == 0 ? 0 : d->first;
        wr16(dots + 52, parent >> 16);
        wr16(dots + 58, parent & 0xFFFF);
        disk_rw(fs, cluster_off(fs, first), dots, sizeof(dots), true);
    }

    // the long entries, last part first, then the short entry
    uint8_t sum = lfn_checksum(sfn);
    uint32_t parts = need - 1;
    uint64_t off = 0;
    for (uint32_t k = 0; k < need && err == 0; k++)
    {
        uint8_t slot[32] = { 0 };
        if (k < parts)
        {
            uint32_t seq = parts - k;
            slot[0] = seq | (k == 0 ? 0x40 : 0);
            slot[11] = ATTR_LFN;
            slot[13] = sum;
            for (int i = 0; i < LFN_CHARS; i++)
            {
                int at = (seq - 1) * LFN_CHARS + i;
                wr16(slot + lfn_at[i], at < n ? ucs[at] : at == n ? 0 : 0xFFFF);
            }
        }
        else
        {
            uint16_t date, time;
            fat_time(&date, &time);
            memcpy(slot, sfn, 11);
            slot[11] = type == VFS_DIR ? ATTR_DIR : ATTR_ARCHIVE;
            wr16(slot + 14, time);
            wr16(slot + 16, date);
            wr16(slot + 18, date);
            wr16(slot + 20, first >> 16);
            wr16(slot + 22, time);
            wr16(slot + 24, date);
            wr16(slot + 26, first & 0xFFFF);
        }
        uint8_t old[32];
        int r = slot_at(d, start + k, &off, old, true);
        err = r < 0 ? r : r == 0 ? -ENOSPC : disk_rw(fs, off, slot, 32, true);
    }
    if (err < 0)
    {
        // shortcut: long entries already written stay behind without their short entry; a
        // reader ignores them and fsck.fat removes them. Only a full or failing disk gets here
        free_chain(fs, first);
        goto out;
    }

    uint8_t raw[32];
    disk_rw(fs, off, raw, 32, false);
    *out = &get_node(fs, off, raw)->vn;
out:
    mutex_unlock(&fs->lock);
    kfree(ucs);
    kfree(e);
    return err;
}

// marks e's slots in d, long and short, as free
static int free_slots(struct fat_node *d, const struct fat_entry *e)
{
    int err = 0;
    for (uint32_t i = e->first_slot; err == 0 && i <= e->slot; i++)
    {
        uint8_t slot[32], mark = FREE_SLOT;
        uint64_t off;
        err = slot_at(d, i, &off, slot, false) != 1 ? -EIO : disk_rw(d->fs, off, &mark, 1, true);
    }
    return err;
}

// n's entry is gone: out of the list, so a new file in the same slot is a new node; its clusters go when the last user puts it
static void forget(struct fat_node *n)
{
    struct fat_node **p = &n->fs->nodes;
    while (*p != n)
        p = &(*p)->next;
    *p = n->next;
    n->deleted = true;
}

// 0 if directory n has nothing in it but "." and ".."; e is overwritten
static int check_empty(struct fat_node *n, struct fat_entry *e)
{
    uint32_t pos = 0;
    int r;
    while ((r = next_entry(n, &pos, e)) == 1 && is_dot_name(e->name))
        ;
    return r < 0 ? r : r == 1 ? -ENOTEMPTY : 0;
}

static int fat_unlink(struct vnode *vn, const char *name, size_t len, bool want_dir)
{
    struct fat_node *d = (struct fat_node *)vn;
    struct fat_fs *fs = d->fs;
    struct fat_entry *e = kmalloc(sizeof(*e));
    struct fat_node *n = NULL;
    int err = 0;

    mutex_lock(&fs->lock);
    int found = find(d, name, len, e);
    if (fs->readonly)
        err = -EROFS;
    else if (found <= 0 || is_dot_name(e->name))
        err = found < 0 ? found : -ENOENT;
    else
    {
        n = get_node(fs, e->off, e->raw);
        bool dir = n->vn.type == VFS_DIR;
        if (want_dir && !dir)
            err = -ENOTDIR;
        else if (!want_dir && dir)
            err = -EISDIR;
        else if (dir)
        {
            err = check_empty(n, e);
            found = find(d, name, len, e); // e again: the entry to remove
        }
    }

    if (err == 0)
        err = free_slots(d, e);
    if (err == 0)
        forget(n);
    if (n != NULL)
        put_locked(n);
    mutex_unlock(&fs->lock);
    kfree(e);
    return err;
}

// The new name's short entry gets the file in one write of 32 bytes, so after a power cut that name has the old file or the
// new one, whole (vupdate replaces the kernel this way). The old name goes after that.
// shortcut: an existing name keeps its upper and lower case, and flock() of the file does not follow it (ino is the entry's place)
static int fat_rename(struct vnode *vn, const char *name, size_t len, struct vnode *nvn, const char *nname, size_t nlen)
{
    struct fat_node *d = (struct fat_node *)vn, *nd = (struct fat_node *)nvn;
    struct fat_fs *fs = d->fs;
    struct fat_entry *from = kmalloc(sizeof(*from)), *to = kmalloc(sizeof(*to)), *tmp = kmalloc(sizeof(*tmp));
    struct fat_node *n = NULL, *t = NULL;
    struct vnode *made = NULL;

    mutex_lock(&fs->lock);
    int r = find(d, name, len, from);
    uint32_t type = from->raw[11] & ATTR_DIR ? VFS_DIR : VFS_FILE;
    int there = r == 1 ? find(nd, nname, nlen, to) : 0;
    mutex_unlock(&fs->lock);
    int err = r < 0 ? r : r == 0 ? -ENOENT : there < 0 ? there : 0;
    if (err == 0 && there == 0)
        err = fat_create(nvn, nname, nlen, type, 0, 0, 0, &made); // an empty one, to be replaced

    mutex_lock(&fs->lock);
    if (err == 0 && fs->readonly)
        err = -EROFS;
    if (err == 0 && (find(d, name, len, from) != 1 || find(nd, nname, nlen, to) != 1)) // again: the lock was free in between
        err = -ENOENT;
    if (err == 0)
    {
        n = get_node(fs, from->off, from->raw);
        t = get_node(fs, to->off, to->raw);
        if (n == t || n->vn.type != t->vn.type)
            err = n == t ? 0 : t->vn.type == VFS_DIR ? -EISDIR : -ENOTDIR;
        else if (t->vn.type == VFS_DIR)
            err = check_empty(t, tmp);
    }
    if (err == 0 && n != t)
    {
        uint8_t raw[32];
        memcpy(raw, from->raw, 32);
        memcpy(raw, to->raw, 11); // the name, and how its case is shown
        raw[12] = to->raw[12];
        err = disk_rw(fs, to->off, raw, 32, true);
        if (err == 0)
        {
            forget(t);
            n->entry = n->vn.ino = to->off;
            err = free_slots(d, from);
        }
        uint8_t up[32];
        uint64_t off;
        if (err == 0 && n->vn.type == VFS_DIR && d != nd && slot_at(n, 1, &off, up, false) == 1) // its ".."
        {
            uint32_t parent = nd->entry == 0 ? 0 : nd->first;
            wr16(up + 20, parent >> 16);
            wr16(up + 26, parent & 0xFFFF);
            err = disk_rw(fs, off, up, 32, true);
        }
    }
    if (t != NULL)
        put_locked(t);
    if (n != NULL)
        put_locked(n);
    if (made != NULL)
        put_locked((struct fat_node *)made);
    mutex_unlock(&fs->lock);
    kfree(from);
    kfree(to);
    kfree(tmp);
    return err;
}

static void fat_put(struct vnode *vn)
{
    struct fat_node *n = (struct fat_node *)vn;
    mutex_lock(&n->fs->lock);
    put_locked(n);
    mutex_unlock(&n->fs->lock);
}


static void fat_unmount(struct vnode *root)
{
    struct fat_fs *fs = ((struct fat_node *)root)->fs;
    mutex_lock(&fs->lock);
    if (!fs->readonly)
    {
        uint8_t b;
        if (fs->written && disk_rw(fs, 0x41, &b, 1, false) == 0)
        {
            b &= ~1; // clean again
            disk_rw(fs, 0x41, &b, 1, true);
        }
        fs->readonly = true;
        kprintf("fat: %s unmounted\n", fs->dev->name);
    }
    mutex_unlock(&fs->lock);
}

static bool fat_release(struct vnode *root)
{
    struct fat_fs *fs = ((struct fat_node *)root)->fs;
    mutex_lock(&fs->lock);
    bool busy = fs->nodes != NULL || __atomic_load_n(&root->refs, __ATOMIC_ACQUIRE) != 1; // the root is not in the list
    mutex_unlock(&fs->lock);
    if (busy)
        return false;
    fat_unmount(root);
    kfree(fs->zero);
    kfree(root);
    kfree(fs);
    return true;
}

static const struct vnode_ops fat_ops = {
    .read = fat_read,
    .write = fat_write,
    .truncate = fat_truncate,
    .lookup = fat_lookup,
    .readdir = fat_readdir,
    .create = fat_create,
    .unlink = fat_unlink,
    .rename = fat_rename,
    .put = fat_put,
    .unmount = fat_unmount,
    .release = fat_release,
};

struct vnode *fat_mount(struct block_dev *dev)
{
    uint8_t *bs = kmalloc(512);
    struct vnode *result = NULL;

    if (block_access(dev, 0, bs, 512, false) < 0 || bs[510] != 0x55 || bs[511] != 0xAA)
        goto out;

    uint32_t bps = rd16(bs + 11), spc = bs[13], reserved = rd16(bs + 14), fats = bs[16];
    uint32_t root_entries = rd16(bs + 17), fat_size = rd16(bs + 22) ? rd16(bs + 22) : rd32(bs + 36);
    uint64_t total = rd16(bs + 19) ? rd16(bs + 19) : rd32(bs + 32);
    if (bps < 512 || bps > 4096 || (bps & (bps - 1)) || spc == 0 || (spc & (spc - 1)) || reserved == 0
        || fats == 0 || fat_size == 0 || total > dev->sectors * dev->sector_size / bps)
        goto out; // not FAT at all
    uint64_t data_sectors = total - reserved - (uint64_t)fats * fat_size;
    uint32_t clusters = (uint32_t)(data_sectors / spc);
    if (root_entries != 0 || rd16(bs + 22) != 0 || clusters < 65525 || (uint64_t)fat_size * bps / 4 < clusters + 2)
    {
        kprintf("fat: %s: FAT12/16 or broken, not mounted (only FAT32 is supported)\n", dev->name);
        goto out;
    }

    struct fat_fs *fs = kmalloc(sizeof(*fs));
    *fs = (struct fat_fs){ .dev = dev, .lock = MUTEX_INIT, .cluster_bytes = bps * spc, .clusters = clusters,
                           .fat = (uint64_t)reserved * bps, .fat_bytes = (uint64_t)fat_size * bps,
                           .data = ((uint64_t)reserved + (uint64_t)fats * fat_size) * bps,
                           .fats = fats, .root_cluster = rd32(bs + 44), .next_free = 2 };
    if (!valid_cluster(fs, fs->root_cluster))
    {
        kprintf("fat: %s: bad root directory cluster, not mounted\n", dev->name);
        kfree(fs);
        goto out;
    }
    fs->zero = kmalloc(fs->cluster_bytes);
    memset(fs->zero, 0, fs->cluster_bytes);

    uint64_t info = (uint64_t)rd16(bs + 48) * bps;
    uint8_t sig[4];
    if (rd16(bs + 48) != 0 && rd16(bs + 48) < reserved && disk_rw(fs, info, sig, 4, false) == 0 && rd32(sig) == 0x41615252)
        fs->info = info;

    struct fat_node *root = kmalloc(sizeof(*root));
    fs->devno = vfs_new_dev();
    *root = (struct fat_node){ .vn = { .type = VFS_DIR, .refs = 1, .ops = &fat_ops, .mode = FAT_MODE,
                                       .dev = fs->devno, .ino = 1, .nlink = 1 }, .fs = fs,
                               .first = fs->root_cluster };
    kprintf("fat: %s: FAT32, %u clusters of %u bytes\n", dev->name, clusters, fs->cluster_bytes);
    result = &root->vn;
out:
    kfree(bs);
    return result;
}
