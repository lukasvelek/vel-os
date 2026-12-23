// exFAT (M45c), for USB sticks and SD cards: a boot sector, one FAT (cluster chains, which a file
// whose clusters are consecutive may do without: "no FAT chain"), an allocation bitmap of the
// clusters, an up-case table for comparing names, and directories of 32-byte entries. A file is an
// entry set: a file entry (attributes, times), a stream extension (first cluster, sizes) and name
// entries of 15 UTF-16 characters, the whole set covered by a checksum in the file entry.
//
// Like fat.c: one mutex per filesystem held across disk I/O, every write straight to the disk, and a
// file known by where its entry set is (its directory's chain and the slot), since exFAT has no inodes.
#include <stdint.h>
#include <stdbool.h>
#include "fs/exfat.h"
#include "fs/pcache.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "drivers/rtc.h"
#include "lib/string.h"
#include "mm/heap.h"

#define T_END       0x00        // entry types; bit 7 clear: deleted (or, at 0, the end)
#define T_BITMAP    0x81
#define T_UPCASE    0x82
#define T_FILE      0x85
#define T_STREAM    0xC0
#define T_NAME      0xC1
#define ATTR_DIR    0x10
#define ATTR_ARCHIVE 0x20
#define F_ALLOC     0x01        // stream flags: clusters allocated
#define F_NOCHAIN   0x02        // ... and consecutive, with no FAT chain
#define FAT_EOC     0xFFFFFFFF
#define NAME_CHARS  15
#define VOL_DIRTY   0x0002      // VolumeFlags: mounted (or not unmounted cleanly)

// a cluster chain: where a file's or directory's data is
struct chain {
    uint32_t first;             // 0: none
    bool contig;                // consecutive clusters, no FAT chain
};

struct exfat_node;

struct exfat_fs {
    struct block_dev *dev;
    struct mutex lock;
    uint32_t cluster_bytes, clusters;   // clusters 2 .. clusters + 1 exist
    uint64_t fat, heap;                 // byte offsets: the FAT, cluster 2
    struct chain root;
    uint8_t *bitmap;                    // the allocation bitmap, kept in memory and written through
    uint64_t bitmap_off;                // ... and on disk (in one run of clusters, as mkfs makes it)
    uint32_t next_free;
    uint16_t *upcase;                   // the up-case table (unpacked: 65536 entries)
    bool readonly;
    uint8_t *zero;                      // a cluster of zeros
    struct exfat_node *nodes;           // the vnodes in use
    uint32_t devno;
};

struct exfat_node {
    struct vnode vn;            // first, so a vnode * is an exfat_node *
    struct exfat_fs *fs;
    struct chain dir;           // its directory, and the slot of its file entry there; root: dir.first 0
    uint32_t slot;
    struct chain data;
    uint64_t valid;             // bytes written (ValidDataLength): the rest reads as zeros
    bool deleted;               // unlinked while open: the clusters go at the last put
    uint32_t hint_index, hint;  // the last cluster looked up and its index in the chain
    struct exfat_node *next;
};

static const struct vnode_ops exfat_ops;

#define EXFAT_MODE 0755         // no owners or permissions, as fat.c

static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v); wr16(p + 2, v >> 16); }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }

static int disk_rw(struct exfat_fs *fs, uint64_t off, void *buf, uint64_t len, bool write)
{
    return block_access(fs->dev, off, buf, len, write) < 0 ? -EIO : 0;
}

static uint64_t cluster_off(struct exfat_fs *fs, uint32_t c)
{
    return fs->heap + (uint64_t)(c - 2) * fs->cluster_bytes;
}

static bool valid_cluster(struct exfat_fs *fs, uint32_t c)
{
    return c >= 2 && c < fs->clusters + 2;
}

// an exFAT timestamp (a FAT date and time, local time: the RTC's UTC, as fat.c) of now
static uint32_t exfat_now(void)
{
    int64_t secs = (int64_t)(rtc_realtime_ns() / 1000000000);
    int64_t days = secs / 86400, rem = secs % 86400;
    int64_t z = days + 719468, era = z / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9, y = yoe + era * 400 + (m <= 2);
    if (y < 1980)
        y = 1980, m = 1, d = 1;
    return (uint32_t)((y - 1980) << 25 | m << 21 | d << 16 | (rem / 3600) << 11 | (rem / 60 % 60) << 5 | (rem % 60) / 2);
}

// ---- clusters: the FAT and the bitmap ----

static uint32_t fat_get(struct exfat_fs *fs, uint32_t c)
{
    uint8_t b[4] = { 0xFF, 0xFF, 0xFF, 0xFF }; // a read error looks like the end of the chain
    if (disk_rw(fs, fs->fat + (uint64_t)c * 4, b, 4, false) < 0)
        kprintf("exfat: %s: cannot read the FAT\n", fs->dev->name);
    return rd32(b);
}

static void fat_set(struct exfat_fs *fs, uint32_t c, uint32_t value)
{
    uint8_t b[4];
    wr32(b, value);
    if (disk_rw(fs, fs->fat + (uint64_t)c * 4, b, 4, true) < 0)
        kprintf("exfat: %s: cannot write the FAT\n", fs->dev->name);
}

static bool bit_used(struct exfat_fs *fs, uint32_t c)
{
    return fs->bitmap[(c - 2) / 8] & (1 << ((c - 2) % 8));
}

static void bit_set(struct exfat_fs *fs, uint32_t c, bool used)
{
    uint32_t i = (c - 2) / 8;
    if (used)
        fs->bitmap[i] |= 1 << ((c - 2) % 8);
    else
        fs->bitmap[i] &= ~(1 << ((c - 2) % 8));
    if (disk_rw(fs, fs->bitmap_off + i, &fs->bitmap[i], 1, true) < 0)
        kprintf("exfat: %s: cannot write the bitmap\n", fs->dev->name);
}

// a free cluster, zeroed, marked used and as the end of a chain; want first if it is free. 0: full
static uint32_t alloc_cluster(struct exfat_fs *fs, uint32_t want)
{
    uint32_t c = 0;
    if (valid_cluster(fs, want) && !bit_used(fs, want))
        c = want;
    for (uint32_t i = 0; c == 0 && i < fs->clusters; i++)
    {
        uint32_t k = 2 + (fs->next_free - 2 + i) % fs->clusters;
        if (!bit_used(fs, k))
            c = k;
    }
    if (c == 0 || disk_rw(fs, cluster_off(fs, c), fs->zero, fs->cluster_bytes, true) < 0)
        return 0;
    bit_set(fs, c, true);
    fat_set(fs, c, FAT_EOC);
    fs->next_free = c + 1 < fs->clusters + 2 ? c + 1 : 2;
    return c;
}

// frees count clusters of ch from index from on (count: what its size says it has)
static void free_from(struct exfat_fs *fs, struct chain ch, uint32_t from, uint32_t count)
{
    uint32_t c = ch.first;
    for (uint32_t i = 0; i < count && valid_cluster(fs, c); i++)
    {
        uint32_t next = ch.contig ? c + 1 : fat_get(fs, c);
        if (i >= from)
        {
            bit_set(fs, c, false);
            if (!ch.contig)
                fat_set(fs, c, 0);
        }
        else if (i == from - 1 && !ch.contig)
            fat_set(fs, c, FAT_EOC);
        c = next;
    }
}

// The cluster at index of chain ch (count clusters long so far); 0 past the end, -errno. With alloc
// the chain grows (new clusters zeroed); a consecutive chain that can't stay so gets its FAT chain
// written and stops being consecutive. hint caches the last lookup.
static int64_t chain_at(struct exfat_fs *fs, struct chain *ch, uint32_t count, uint32_t index, bool alloc,
                        uint32_t *hint, uint32_t *hint_index)
{
    if (index < count && ch->contig)
        return ch->first + index;
    if (ch->first == 0)
    {
        if (!alloc)
            return 0;
        if ((ch->first = alloc_cluster(fs, 0)) == 0)
            return -ENOSPC;
        ch->contig = true; // one cluster is consecutive
        count = 1;
    }
    uint32_t c = ch->first, i = 0;
    if (!ch->contig && hint != NULL && *hint != 0 && *hint_index <= index && *hint_index < count)
        c = *hint, i = *hint_index;
    else if (ch->contig)
        c = ch->first + count - 1, i = count - 1;
    for (; i < index; i++)
    {
        uint32_t next = i + 1 < count ? (ch->contig ? c + 1 : fat_get(fs, c)) : 0;
        if (i + 1 >= count || !valid_cluster(fs, next))
        {
            if (!alloc)
                return 0;
            if ((next = alloc_cluster(fs, c + 1)) == 0)
                return -ENOSPC;
            if (ch->contig && next != c + 1)
            {
                for (uint32_t k = 0; k + 1 < i + 1; k++) // the chain so far, now in the FAT
                    fat_set(fs, ch->first + k, ch->first + k + 1);
                ch->contig = false;
            }
            if (!ch->contig)
                fat_set(fs, c, next);
            count = i + 2;
        }
        c = next;
    }
    if (hint != NULL)
        *hint = c, *hint_index = index;
    return c;
}

// ---- directory entries ----

// clusters in a chain of a given byte size (the root's: counted along the FAT)
static uint32_t clusters_of(struct exfat_fs *fs, uint64_t bytes)
{
    return (uint32_t)((bytes + fs->cluster_bytes - 1) / fs->cluster_bytes);
}

static uint32_t root_clusters(struct exfat_fs *fs)
{
    uint32_t n = 0;
    for (uint32_t c = fs->root.first; valid_cluster(fs, c) && n < fs->clusters; c = fat_get(fs, c))
        n++;
    return n;
}

// a directory's chain and length in clusters: the root's from the boot sector, others' from their node
struct dir_ref {
    struct exfat_node *node;    // NULL: the root
    struct chain ch;
    uint32_t count;
};

static struct dir_ref dir_of(struct exfat_node *d)
{
    struct exfat_fs *fs = d->fs;
    if (d->dir.first == 0)
        return (struct dir_ref){ NULL, fs->root, root_clusters(fs) };
    return (struct dir_ref){ d, d->data, clusters_of(fs, d->vn.size) };
}

// slot i of a directory: its disk offset; 0 past the end, -errno; 1 found
static int slot_off(struct exfat_fs *fs, struct chain ch, uint32_t count, uint32_t i, uint64_t *off)
{
    uint32_t per = fs->cluster_bytes / 32;
    int64_t c = chain_at(fs, &ch, count, i / per, false, NULL, NULL);
    if (c <= 0)
        return (int)c;
    *off = cluster_off(fs, (uint32_t)c) + (uint64_t)(i % per) * 32;
    return 1;
}

static int read_slot(struct exfat_fs *fs, struct chain ch, uint32_t count, uint32_t i, uint8_t e[32], uint64_t *off)
{
    uint64_t at = 0;
    int r = slot_off(fs, ch, count, i, &at);
    if (r == 1 && disk_rw(fs, at, e, 32, false) < 0)
        r = -EIO;
    if (off != NULL)
        *off = at;
    return r;
}

static uint16_t set_checksum(const uint8_t *set, uint32_t entries)
{
    uint16_t sum = 0;
    for (uint32_t i = 0; i < entries * 32; i++)
        if (i != 2 && i != 3)
            sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + set[i]);
    return sum;
}

static uint16_t up(struct exfat_fs *fs, uint16_t ch)
{
    return fs->upcase[ch];
}

static uint16_t name_hash(struct exfat_fs *fs, const uint16_t *name, int n)
{
    uint16_t h = 0;
    for (int i = 0; i < n; i++)
    {
        uint16_t c = up(fs, name[i]);
        h = (uint16_t)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (c & 0xFF));
        h = (uint16_t)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (c >> 8));
    }
    return h;
}

#define SET_MAX (2 + (255 + NAME_CHARS - 1) / NAME_CHARS) // file + stream + 17 name entries

// an entry set read from a directory
struct exfat_entry {
    uint32_t slot, entries;     // the file entry's slot, and how many slots the set has
    uint8_t set[SET_MAX * 32];
    uint16_t name[256];
    int nlen;
};

// the file at or after slot *pos of directory dr; *pos moves past it. 1 found, 0 at the end, -errno.
static int next_entry(struct exfat_fs *fs, struct dir_ref *dr, uint32_t *pos, struct exfat_entry *out)
{
    for (;; (*pos)++)
    {
        uint8_t *e = out->set;
        int r = read_slot(fs, dr->ch, dr->count, *pos, e, NULL);
        if (r <= 0)
            return r;
        if (e[0] == T_END)
            return 0;
        if (e[0] != T_FILE)
            continue; // the bitmap, the up-case table, a label, deleted or unknown entries
        uint32_t entries = 1 + e[1];
        if (entries < 3 || entries > SET_MAX)
            continue;
        bool ok = true;
        for (uint32_t k = 1; k < entries && ok; k++)
            ok = read_slot(fs, dr->ch, dr->count, *pos + k, out->set + k * 32, NULL) == 1;
        uint8_t *s = out->set + 32;
        if (!ok || s[0] != T_STREAM || set_checksum(out->set, entries) != rd16(e + 2))
            continue; // broken: skip it, as Linux does
        int nlen = s[3], got = 0;
        for (uint32_t k = 2; k < entries && got < nlen; k++)
        {
            uint8_t *ne = out->set + k * 32;
            if (ne[0] != T_NAME)
                break;
            for (int i = 0; i < NAME_CHARS && got < nlen; i++)
                out->name[got++] = rd16(ne + 2 + i * 2);
        }
        if (got != nlen || nlen == 0)
            continue;
        out->nlen = nlen;
        out->slot = *pos;
        out->entries = entries;
        *pos += entries;
        return 1;
    }
}

// name (UTF-8) as UTF-16 (the BMP); -1 if it is not valid UTF-8 or not a valid exFAT name
static int to_utf16(const char *name, size_t len, uint16_t *out)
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

static void to_utf8(const uint16_t *name, int n, char *out)
{
    size_t len = 0;
    for (int i = 0; i < n && len + 3 <= VFS_NAME_MAX; i++)
    {
        uint16_t ch = name[i];
        if (ch < 0x80)
            out[len++] = (char)ch;
        else if (ch < 0x800)
            out[len++] = (char)(0xC0 | ch >> 6), out[len++] = (char)(0x80 | (ch & 0x3F));
        else
            out[len++] = (char)(0xE0 | ch >> 12), out[len++] = (char)(0x80 | (ch >> 6 & 0x3F)), out[len++] = (char)(0x80 | (ch & 0x3F));
    }
    out[len] = '\0';
}

// name in directory dr (compared through the up-case table): 1 and its entry set, 0 if none, -errno
static int find(struct exfat_fs *fs, struct dir_ref *dr, const uint16_t *name, int n, struct exfat_entry *out)
{
    uint32_t pos = 0;
    int r;
    while ((r = next_entry(fs, dr, &pos, out)) == 1)
    {
        if (out->nlen != n)
            continue;
        int i = 0;
        while (i < n && up(fs, out->name[i]) == up(fs, name[i]))
            i++;
        if (i == n)
            return 1;
    }
    return r;
}

// ---- nodes ----

static struct exfat_node *get_node(struct exfat_fs *fs, struct dir_ref *dr, const struct exfat_entry *e)
{
    for (struct exfat_node *n = fs->nodes; n != NULL; n = n->next)
    {
        if (n->dir.first == dr->ch.first && n->slot == e->slot)
        {
            __atomic_fetch_add(&n->vn.refs, 1, __ATOMIC_RELAXED);
            return n;
        }
    }
    const uint8_t *s = e->set + 32;
    bool dir = rd16(e->set + 4) & ATTR_DIR;
    struct exfat_node *n = kmalloc(sizeof(*n));
    *n = (struct exfat_node){ .vn = { .type = dir ? VFS_DIR : VFS_FILE, .size = rd64(s + 24), .refs = 1,
                                      .ops = &exfat_ops, .mode = EXFAT_MODE, .dev = fs->devno,
                                      .ino = (uint64_t)dr->ch.first << 32 | e->slot, .nlink = 1 },
                              .fs = fs, .dir = dr->ch, .slot = e->slot,
                              .data = { (s[1] & F_ALLOC) ? rd32(s + 20) : 0, (s[1] & F_NOCHAIN) != 0 },
                              .valid = rd64(s + 8), .next = fs->nodes };
    if (n->data.first != 0 && !valid_cluster(fs, n->data.first))
    {
        kprintf("exfat: %s: an entry points outside the disk\n", fs->dev->name);
        n->data.first = 0, n->vn.size = n->valid = 0;
    }
    if (n->valid > n->vn.size)
        n->valid = n->vn.size;
    fs->nodes = n;
    return n;
}

// writes n's chain, sizes and modification time into its entry set (and the set's checksum)
static void update_entry(struct exfat_node *n)
{
    struct exfat_fs *fs = n->fs;
    if (n->dir.first == 0 || n->deleted)
        return;
    uint32_t count = fs->clusters; // the slot is inside the directory: its length needn't be known
    uint8_t *set = kmalloc(SET_MAX * 32);
    uint64_t offs[SET_MAX];
    uint32_t entries = 0;
    bool ok = read_slot(fs, n->dir, count, n->slot, set, &offs[0]) == 1 && set[0] == T_FILE;
    if (ok)
    {
        entries = 1 + set[1];
        ok = entries >= 3 && entries <= SET_MAX;
    }
    for (uint32_t k = 1; ok && k < entries; k++)
        ok = read_slot(fs, n->dir, count, n->slot + k, set + k * 32, &offs[k]) == 1;
    if (ok)
    {
        uint8_t *s = set + 32;
        s[1] = (uint8_t)((s[1] & ~(F_ALLOC | F_NOCHAIN)) | (n->data.first != 0 ? F_ALLOC : 0)
                         | (n->data.first != 0 && n->data.contig ? F_NOCHAIN : 0));
        wr64(s + 8, n->valid);
        wr32(s + 20, n->data.first);
        wr64(s + 24, n->vn.size);
        uint32_t t = exfat_now();
        wr32(set + 12, t); // last modified
        wr32(set + 16, t); // last accessed
        set[21] = 0;
        set[23] = 0; // no UTC offset: VEL OS writes UTC
        if (n->vn.type == VFS_FILE)
            wr16(set + 4, rd16(set + 4) | ATTR_ARCHIVE);
        wr16(set + 2, set_checksum(set, entries));
        for (uint32_t k = 0; k < entries && ok; k++)
            ok = disk_rw(fs, offs[k], set + k * 32, 32, true) == 0;
    }
    if (!ok)
        kprintf("exfat: %s: cannot update an entry set\n", fs->dev->name);
    kfree(set);
}

static void put_locked(struct exfat_node *n)
{
    if (__atomic_sub_fetch(&n->vn.refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    struct exfat_fs *fs = n->fs;
    struct exfat_node **p = &fs->nodes;
    while (*p != NULL && *p != n)
        p = &(*p)->next;
    if (*p == n)
        *p = n->next;
    if (n->deleted && !fs->readonly)
        free_from(fs, n->data, 0, clusters_of(fs, n->vn.size));
    pcache_free(&n->vn);
    kfree(n);
}

// ---- vnode ops ----

static int64_t exfat_read(struct vnode *vn, uint64_t off, void *buf, uint64_t len)
{
    struct exfat_node *n = (struct exfat_node *)vn;
    struct exfat_fs *fs = n->fs;
    uint64_t done = 0;
    int64_t err = 0;

    mutex_lock(&fs->lock);
    if (off < vn->size)
    {
        if (len > vn->size - off)
            len = vn->size - off;
        uint32_t count = clusters_of(fs, vn->size);
        while (done < len)
        {
            uint64_t at = off + done, in = at % fs->cluster_bytes;
            uint64_t chunk = fs->cluster_bytes - in < len - done ? fs->cluster_bytes - in : len - done;
            if (at >= n->valid) // never written: zeros
            {
                memset((uint8_t *)buf + done, 0, chunk);
                done += chunk;
                continue;
            }
            if (chunk > n->valid - at)
                chunk = n->valid - at;
            int64_t c = chain_at(fs, &n->data, count, (uint32_t)(at / fs->cluster_bytes), false, &n->hint, &n->hint_index);
            if (c <= 0 || disk_rw(fs, cluster_off(fs, (uint32_t)c) + in, (uint8_t *)buf + done, chunk, false) < 0)
            {
                err = c < 0 ? c : -EIO;
                break;
            }
            done += chunk;
        }
    }
    mutex_unlock(&fs->lock);
    return done > 0 ? (int64_t)done : err;
}

// writes len bytes of buf (or zeros if buf is NULL) at off; lock held
static int64_t write_locked(struct exfat_node *n, uint64_t off, const void *buf, uint64_t len)
{
    struct exfat_fs *fs = n->fs;
    uint64_t done = 0;
    int64_t err = 0;

    if (off > n->valid)
    {
        // what lies between the written part and off reads as zeros: write them, so valid covers all
        err = write_locked(n, n->valid, NULL, off - n->valid);
        if (err < 0)
            return err;
    }
    struct chain before = n->data;
    uint32_t count = clusters_of(fs, n->vn.size);
    while (done < len)
    {
        uint64_t at = off + done, in = at % fs->cluster_bytes;
        uint64_t chunk = fs->cluster_bytes - in < len - done ? fs->cluster_bytes - in : len - done;
        int64_t c = chain_at(fs, &n->data, count, (uint32_t)(at / fs->cluster_bytes), true, &n->hint, &n->hint_index);
        const void *src = buf != NULL ? (const uint8_t *)buf + done : fs->zero;
        if (c <= 0 || disk_rw(fs, cluster_off(fs, (uint32_t)c) + in, (void *)src, chunk, true) < 0)
        {
            err = c < 0 ? c : -EIO;
            break;
        }
        done += chunk;
        if (at / fs->cluster_bytes + 1 > count)
            count = (uint32_t)(at / fs->cluster_bytes + 1);
        if (off + done > n->vn.size)
            n->vn.size = off + done; // the chain is this long now: later lookups must see it
    }
    if (off + done > n->valid)
        n->valid = off + done;
    if (done > 0 || n->data.first != before.first || n->data.contig != before.contig)
        update_entry(n);
    return done > 0 ? (int64_t)done : err;
}

static int64_t exfat_write(struct vnode *vn, uint64_t off, const void *buf, uint64_t len)
{
    struct exfat_node *n = (struct exfat_node *)vn;
    mutex_lock(&n->fs->lock);
    int64_t r = n->fs->readonly ? -EROFS : write_locked(n, off, buf, len);
    mutex_unlock(&n->fs->lock);
    return r;
}

static int exfat_truncate(struct vnode *vn, uint64_t size)
{
    struct exfat_node *n = (struct exfat_node *)vn;
    struct exfat_fs *fs = n->fs;
    int err = 0;

    mutex_lock(&fs->lock);
    if (fs->readonly)
        err = -EROFS;
    else if (size > vn->size)
    {
        int64_t r = write_locked(n, vn->size, NULL, size - vn->size);
        err = r < 0 ? (int)r : 0;
    }
    else if (size < vn->size)
    {
        uint32_t keep = clusters_of(fs, size);
        free_from(fs, n->data, keep, clusters_of(fs, vn->size));
        if (keep == 0)
            n->data = (struct chain){ 0, false };
        n->hint = 0;
        vn->size = size;
        if (n->valid > size)
            n->valid = size;
        update_entry(n);
    }
    mutex_unlock(&fs->lock);
    return err;
}

static struct vnode *exfat_lookup(struct vnode *vn, const char *name, size_t len)
{
    struct exfat_node *d = (struct exfat_node *)vn;
    struct exfat_fs *fs = d->fs;
    struct exfat_entry *e = kmalloc(sizeof(*e));
    uint16_t *u = kmalloc(256 * sizeof(uint16_t));
    struct exfat_node *n = NULL;
    int nlen = to_utf16(name, len, u);

    mutex_lock(&fs->lock);
    struct dir_ref dr = dir_of(d);
    if (nlen > 0 && find(fs, &dr, u, nlen, e) == 1)
        n = get_node(fs, &dr, e);
    mutex_unlock(&fs->lock);
    kfree(u);
    kfree(e);
    return n != NULL ? &n->vn : NULL;
}

static int exfat_readdir(struct vnode *vn, uint64_t index, struct vfs_dirent *out)
{
    struct exfat_node *d = (struct exfat_node *)vn;
    struct exfat_fs *fs = d->fs;
    struct exfat_entry *e = kmalloc(sizeof(*e));
    uint32_t pos = (uint32_t)index; // a slot number: removed entries keep their slots, so others stay put
    int r;

    mutex_lock(&fs->lock);
    struct dir_ref dr = dir_of(d);
    r = next_entry(fs, &dr, &pos, e);
    mutex_unlock(&fs->lock);
    if (r == 1)
    {
        out->next = pos;
        to_utf8(e->name, e->nlen, out->name);
        out->type = rd16(e->set + 4) & ATTR_DIR ? VFS_DIR : VFS_FILE;
    }
    kfree(e);
    return r == 1 ? 0 : -1;
}

// a run of need free slots in directory d (growing it by a cluster if there is none): its first slot
static int64_t free_run(struct exfat_node *d, uint32_t need)
{
    struct exfat_fs *fs = d->fs;
    struct dir_ref dr = dir_of(d);
    uint32_t per = fs->cluster_bytes / 32, start = 0, run = 0;
    for (uint32_t i = 0; i < dr.count * per; i++)
    {
        uint8_t e[32];
        int r = read_slot(fs, dr.ch, dr.count, i, e, NULL);
        if (r < 0)
            return r;
        if (!(e[0] & 0x80))
        {
            if (run++ == 0)
                start = i;
            if (run == need)
                return start;
        }
        else
            run = 0;
    }
    // the directory grows by a cluster (zeroed: free slots)
    if (dr.node == NULL)
    {
        uint32_t last = fs->root.first;
        while (valid_cluster(fs, fat_get(fs, last)))
            last = fat_get(fs, last);
        uint32_t c = alloc_cluster(fs, 0);
        if (c == 0)
            return -ENOSPC;
        fat_set(fs, last, c);
    }
    else
    {
        int64_t c = chain_at(fs, &d->data, dr.count, dr.count, true, NULL, NULL);
        if (c <= 0)
            return c < 0 ? c : -ENOSPC;
        d->vn.size += fs->cluster_bytes;
        d->valid = d->vn.size;
        update_entry(d);
        for (struct exfat_node *c = fs->nodes; c != NULL; c = c->next)
            if (c->dir.first == d->data.first)
                c->dir = d->data; // it may have a FAT chain now

    }
    return run > 0 ? start : (int64_t)dr.count * per;
}

static int exfat_create(struct vnode *vn, const char *name, size_t len, uint32_t type, uint32_t mode,
                        uint32_t uid, uint32_t gid, struct vnode **out)
{
    (void)mode, (void)uid, (void)gid;
    struct exfat_node *d = (struct exfat_node *)vn;
    struct exfat_fs *fs = d->fs;
    struct exfat_entry *e = kmalloc(sizeof(*e));
    uint16_t *u = kmalloc(256 * sizeof(uint16_t));
    int n = to_utf16(name, len, u), err = 0;

    mutex_lock(&fs->lock);
    struct dir_ref dr = dir_of(d);
    int found = n > 0 ? find(fs, &dr, u, n, e) : 0;
    if (fs->readonly)
        err = -EROFS;
    else if ((type != VFS_FILE && type != VFS_DIR) || n <= 0 || (len <= 2 && name[0] == '.' && name[len - 1] == '.'))
        err = -EINVAL;
    else if (d->deleted)
        err = -ENOENT;
    else if (found != 0)
        err = found < 0 ? found : -EEXIST;
    if (err < 0)
        goto out;

    uint32_t names = (n + NAME_CHARS - 1) / NAME_CHARS, entries = 2 + names;
    uint32_t first = 0;
    if (type == VFS_DIR && (first = alloc_cluster(fs, 0)) == 0) // a directory has a cluster from the start
    {
        err = -ENOSPC;
        goto out;
    }
    int64_t slot = free_run(d, entries);
    if (slot < 0)
    {
        err = (int)slot;
        if (first != 0)
            free_from(fs, (struct chain){ first, true }, 0, 1);
        goto out;
    }
    dr = dir_of(d); // it may have grown

    uint8_t *set = e->set;
    memset(set, 0, entries * 32);
    uint32_t t = exfat_now();
    set[0] = T_FILE;
    set[1] = (uint8_t)(entries - 1);
    wr16(set + 4, type == VFS_DIR ? ATTR_DIR : ATTR_ARCHIVE);
    wr32(set + 8, t);
    wr32(set + 12, t);
    wr32(set + 16, t);
    uint8_t *s = set + 32;
    s[0] = T_STREAM;
    s[1] = first != 0 ? F_ALLOC | F_NOCHAIN : 0;
    s[3] = (uint8_t)n;
    wr16(s + 4, name_hash(fs, u, n));
    uint64_t size = first != 0 ? fs->cluster_bytes : 0;
    wr64(s + 8, size);
    wr32(s + 20, first);
    wr64(s + 24, size);
    for (uint32_t k = 0; k < names; k++)
    {
        uint8_t *ne = set + (2 + k) * 32;
        ne[0] = T_NAME;
        for (int i = 0; i < NAME_CHARS && (int)(k * NAME_CHARS) + i < n; i++)
            wr16(ne + 2 + i * 2, u[k * NAME_CHARS + i]);
    }
    wr16(set + 2, set_checksum(set, entries));
    // the secondary entries first, the file entry last: a set cut short is never a live one
    for (uint32_t k = entries; k-- > 0 && err == 0;)
    {
        uint64_t off;
        err = slot_off(fs, dr.ch, dr.count, (uint32_t)slot + k, &off) == 1 ? disk_rw(fs, off, set + k * 32, 32, true) : -EIO;
    }
    if (err < 0)
        goto out;
    e->slot = (uint32_t)slot;
    e->entries = entries;
    *out = &get_node(fs, &dr, e)->vn;
out:
    mutex_unlock(&fs->lock);
    kfree(u);
    kfree(e);
    return err;
}

static int exfat_unlink(struct vnode *vn, const char *name, size_t len, bool want_dir)
{
    struct exfat_node *d = (struct exfat_node *)vn;
    struct exfat_fs *fs = d->fs;
    struct exfat_entry *e = kmalloc(sizeof(*e));
    uint16_t *u = kmalloc(256 * sizeof(uint16_t));
    struct exfat_node *n = NULL;
    int nlen = to_utf16(name, len, u), err = 0;

    mutex_lock(&fs->lock);
    struct dir_ref dr = dir_of(d);
    int found = nlen > 0 ? find(fs, &dr, u, nlen, e) : 0;
    if (fs->readonly)
        err = -EROFS;
    else if (found <= 0)
        err = found < 0 ? found : -ENOENT;
    else
    {
        n = get_node(fs, &dr, e);
        bool dir = n->vn.type == VFS_DIR;
        if (want_dir && !dir)
            err = -ENOTDIR;
        else if (!want_dir && dir)
            err = -EISDIR;
        else if (dir)
        {
            struct exfat_entry *c = kmalloc(sizeof(*c));
            struct dir_ref cr = dir_of(n);
            uint32_t pos = 0;
            int r = next_entry(fs, &cr, &pos, c);
            err = r < 0 ? r : r == 1 ? -ENOTEMPTY : 0;
            kfree(c);
        }
    }
    // the set's entries are marked deleted (type bit 7 cleared); the clusters go at the last put
    for (uint32_t k = 0; err == 0 && k < e->entries; k++)
    {
        uint64_t off;
        uint8_t type = e->set[k * 32] & 0x7F;
        err = slot_off(fs, dr.ch, dr.count, e->slot + k, &off) == 1 ? disk_rw(fs, off, &type, 1, true) : -EIO;
    }
    if (err == 0)
    {
        struct exfat_node **p = &fs->nodes;
        while (*p != n)
            p = &(*p)->next;
        *p = n->next;
        n->deleted = true;
    }
    if (n != NULL)
        put_locked(n);
    mutex_unlock(&fs->lock);
    kfree(u);
    kfree(e);
    return err;
}

static void exfat_put(struct vnode *vn)
{
    struct exfat_node *n = (struct exfat_node *)vn;
    mutex_lock(&n->fs->lock);
    put_locked(n);
    mutex_unlock(&n->fs->lock);
}

// VolumeFlags' dirty bit in the boot sector (outside its checksum), set while mounted
static void set_dirty(struct exfat_fs *fs, bool dirty)
{
    uint8_t b[2];
    if (disk_rw(fs, 106, b, 2, false) == 0)
    {
        wr16(b, dirty ? rd16(b) | VOL_DIRTY : rd16(b) & ~VOL_DIRTY);
        disk_rw(fs, 106, b, 2, true);
    }
}

static void exfat_unmount(struct vnode *root)
{
    struct exfat_fs *fs = ((struct exfat_node *)root)->fs;
    mutex_lock(&fs->lock);
    if (!fs->readonly)
    {
        set_dirty(fs, false);
        fs->readonly = true;
        kprintf("exfat: %s unmounted\n", fs->dev->name);
    }
    mutex_unlock(&fs->lock);
}

static bool exfat_release(struct vnode *root)
{
    struct exfat_fs *fs = ((struct exfat_node *)root)->fs;
    mutex_lock(&fs->lock);
    bool busy = fs->nodes != NULL || __atomic_load_n(&root->refs, __ATOMIC_ACQUIRE) != 1; // the root is not in the list
    mutex_unlock(&fs->lock);
    if (busy)
        return false;
    exfat_unmount(root);
    kfree(fs->zero);
    kfree(fs->bitmap);
    kfree(fs->upcase);
    kfree(root);
    kfree(fs);
    return true;
}

static const struct vnode_ops exfat_ops = {
    .read = exfat_read,
    .write = exfat_write,
    .truncate = exfat_truncate,
    .lookup = exfat_lookup,
    .readdir = exfat_readdir,
    .create = exfat_create,
    .unlink = exfat_unlink,
    .put = exfat_put,
    .unmount = exfat_unmount,
    .release = exfat_release,
};

// the up-case table, unpacked: a 0xFFFF entry followed by a count stands for that many unchanged characters
static bool load_upcase(struct exfat_fs *fs, uint32_t first, uint64_t bytes)
{
    if (bytes < 2 || bytes > 2 * 65536 * 2)
        return false;
    uint8_t *raw = kmalloc(bytes);
    struct chain ch = { first, false };
    uint32_t count = clusters_of(fs, bytes);
    bool ok = true;
    for (uint64_t done = 0; ok && done < bytes; done += fs->cluster_bytes)
    {
        int64_t c = chain_at(fs, &ch, count, (uint32_t)(done / fs->cluster_bytes), false, NULL, NULL);
        uint64_t k = bytes - done < fs->cluster_bytes ? bytes - done : fs->cluster_bytes;
        ok = c > 0 && disk_rw(fs, cluster_off(fs, (uint32_t)c), raw + done, k, false) == 0;
    }
    fs->upcase = kmalloc(65536 * sizeof(uint16_t));
    for (uint32_t i = 0; i < 65536; i++)
        fs->upcase[i] = (uint16_t)i;
    uint32_t ch16 = 0;
    for (uint64_t i = 0; ok && i + 1 < bytes && ch16 < 65536; i += 2)
    {
        uint16_t v = rd16(raw + i);
        if (v == 0xFFFF && i + 3 < bytes)
        {
            ch16 += rd16(raw + i + 2);
            i += 2;
        }
        else
            fs->upcase[ch16++] = v;
    }
    kfree(raw);
    return ok;
}

struct vnode *exfat_mount(struct block_dev *dev)
{
    uint8_t *bs = kmalloc(512);
    struct vnode *result = NULL;
    struct exfat_fs *fs = NULL;

    if (block_access(dev, 0, bs, 512, false) < 0 || memcmp(bs + 3, "EXFAT   ", 8) != 0 || bs[510] != 0x55 || bs[511] != 0xAA)
        goto out; // not exFAT: no message, the caller tries other filesystems
    uint32_t sector_shift = bs[108], cluster_shift = bs[109];
    uint64_t sectors = rd64(bs + 72);
    if (sector_shift < 9 || sector_shift > 12 || sector_shift + cluster_shift > 25 || bs[110] != 1
        || sectors << sector_shift > dev->sectors * dev->sector_size || rd16(bs + 104) >> 8 != 1)
    {
        kprintf("exfat: %s: unsupported or broken (two FATs, revision %x), not mounted\n", dev->name, rd16(bs + 104));
        goto out;
    }
    fs = kmalloc(sizeof(*fs));
    *fs = (struct exfat_fs){ .dev = dev, .lock = MUTEX_INIT, .cluster_bytes = 1u << (sector_shift + cluster_shift),
                             .clusters = rd32(bs + 92), .fat = (uint64_t)rd32(bs + 80) << sector_shift,
                             .heap = (uint64_t)rd32(bs + 88) << sector_shift, .root = { rd32(bs + 96), false },
                             .next_free = 2 };
    if (!valid_cluster(fs, fs->root.first) || fs->heap + (uint64_t)fs->clusters * fs->cluster_bytes > sectors << sector_shift)
    {
        kprintf("exfat: %s: broken boot sector, not mounted\n", dev->name);
        goto out;
    }
    fs->zero = kmalloc(fs->cluster_bytes);
    memset(fs->zero, 0, fs->cluster_bytes);

    // the root's allocation bitmap and up-case table entries
    struct dir_ref root = { NULL, fs->root, root_clusters(fs) };
    bool bitmap = false, upcase = false;
    for (uint32_t i = 0; i < root.count * (fs->cluster_bytes / 32); i++)
    {
        uint8_t e[32];
        if (read_slot(fs, root.ch, root.count, i, e, NULL) != 1 || e[0] == T_END)
            break;
        if (e[0] == T_BITMAP && !(e[1] & 1) && !bitmap)
        {
            uint64_t len = rd64(e + 24);
            uint32_t first = rd32(e + 20);
            if (len < (fs->clusters + 7) / 8 || !valid_cluster(fs, first))
                break;
            // shortcut: the bitmap must be one run of clusters (mkfs.exfat and Windows make it so);
            // follow its FAT chain if a volume ever has it scattered
            fs->bitmap_off = cluster_off(fs, first);
            fs->bitmap = kmalloc((fs->clusters + 7) / 8);
            bitmap = disk_rw(fs, fs->bitmap_off, fs->bitmap, (fs->clusters + 7) / 8, false) == 0;
        }
        else if (e[0] == T_UPCASE && !upcase)
            upcase = load_upcase(fs, rd32(e + 20), rd64(e + 24));
    }
    if (!bitmap || !upcase)
    {
        kprintf("exfat: %s: no allocation bitmap or up-case table, not mounted\n", dev->name);
        goto out;
    }
    if (rd16(bs + 106) & VOL_DIRTY)
        kprintf("exfat: %s was not unmounted cleanly; check it with fsck.exfat\n", dev->name);
    set_dirty(fs, true);

    struct exfat_node *r = kmalloc(sizeof(*r));
    fs->devno = vfs_new_dev();
    *r = (struct exfat_node){ .vn = { .type = VFS_DIR, .refs = 1, .ops = &exfat_ops, .mode = EXFAT_MODE,
                                      .dev = fs->devno, .ino = 1, .nlink = 1 }, .fs = fs, .data = fs->root };
    kprintf("exfat: %s: %u clusters of %u bytes\n", dev->name, fs->clusters, fs->cluster_bytes);
    result = &r->vn;
    fs = NULL;
out:
    if (fs != NULL)
    {
        kfree(fs->zero);
        kfree(fs->bitmap);
        kfree(fs->upcase);
        kfree(fs);
    }
    kfree(bs);
    return result;
}
