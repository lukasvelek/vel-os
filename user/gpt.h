// GPT partition tables (M59a), for vpart and the installer. A disk is its /dev node; every change is made in struct gpt
// and written by gpt_save: the backup copy first, so that a cut in between leaves one good table.
#pragma once
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define GPT_PARTS 128
#define GPT_ALIGN (1024 * 1024) // partitions start and end on whole MiB

struct gpt_part { uint8_t type[16], guid[16]; uint64_t first, last, attrs; uint16_t name[36]; }; // as on the disk; type 0: unused
_Static_assert(sizeof(struct gpt_part) == 128, "a GPT entry has 128 bytes");

struct gpt {
    int fd;
    char dev[64];             // "/dev/vda"
    uint32_t ss;              // bytes per sector
    uint64_t sectors, first, last; // of the disk; the first and last sector partitions may use
    uint8_t guid[16];
    struct gpt_part part[GPT_PARTS];
};

// the types people name; GUIDs as stored (the first three fields little-endian)
static const struct { const char *name, *what; uint8_t guid[16]; } gpt_types[] = {
    { "efi", "EFI system", { 0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b } },
    { "linux", "files (ext2-4)", { 0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47, 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4 } },
    { "swap", "swap", { 0x6d, 0xfd, 0x57, 0x06, 0xab, 0xa4, 0xc4, 0x43, 0x84, 0xe5, 0x09, 0x33, 0xc8, 0x4b, 0x4f, 0x4f } },
    { "data", "files (FAT, exFAT, NTFS)", { 0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 } },
    { "bios", "BIOS boot", { 0x48, 0x61, 0x68, 0x21, 0x49, 0x64, 0x6f, 0x6e, 0x74, 0x4e, 0x65, 0x65, 0x64, 0x45, 0x46, 0x49 } },
};
#define GPT_NTYPES (sizeof(gpt_types) / sizeof(gpt_types[0]))

static int gpt_type(const char *name)
{
    for (unsigned i = 0; i < GPT_NTYPES; i++)
        if (strcmp(gpt_types[i].name, name) == 0)
            return (int)i;
    return -1;
}

static const char *gpt_type_name(const uint8_t guid[16])
{
    for (unsigned i = 0; i < GPT_NTYPES; i++)
        if (memcmp(gpt_types[i].guid, guid, 16) == 0)
            return gpt_types[i].what;
    return "other";
}

static bool gpt_used(const struct gpt_part *p)
{
    static const uint8_t none[16];
    return memcmp(p->type, none, 16) != 0;
}

static uint32_t gpt_crc(const void *data, size_t n)
{
    uint32_t c = 0xFFFFFFFF;
    for (const uint8_t *p = data; n-- > 0; p++)
    {
        c ^= *p;
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320 & -(c & 1));
    }
    return ~c;
}

static bool gpt_io(int fd, uint64_t off, void *buf, size_t len, bool write)
{
    for (size_t done = 0; done < len;)
    {
        ssize_t n = write ? pwrite(fd, (char *)buf + done, len - done, (off_t)(off + done))
                          : pread(fd, (char *)buf + done, len - done, (off_t)(off + done));
        if (n <= 0)
        {
            if (n == 0)
                errno = EIO;
            return false;
        }
        done += (size_t)n;
    }
    return true;
}

// "/dev/vda" + 1 = "/dev/vda1", "/dev/nvme0n1" + 1 = "/dev/nvme0n1p1"
static void gpt_part_dev(const char *disk, int n, char *out, size_t size)
{
    size_t len = strlen(disk);
    snprintf(out, size, "%s%s%d", disk, len > 0 && isdigit((unsigned char)disk[len - 1]) ? "p" : "", n);
}

// is the device (or, for a disk, a partition of it) mounted?
static bool gpt_mounted(const char *dev)
{
    FILE *f = fopen("/proc/mounts", "re");
    char line[512], source[64];
    bool found = false;
    const char *name = strncmp(dev, "/dev/", 5) == 0 ? dev + 5 : dev;
    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
        if (sscanf(line, "%63s", source) == 1)
        {
            size_t n = strlen(source);
            found |= strcmp(source, name) == 0;
            if (n > 1 && source[n - 1] == 'c' && isdigit((unsigned char)source[n - 2])) // vda2c: vda2, unlocked (M36g)
                source[n - 1] = '\0', found |= strcmp(source, name) == 0;
        }
    if (f != NULL)
        fclose(f);
    return found;
}

static bool gpt_open(struct gpt *g, const char *dev)
{
    struct stat st;
    uint64_t bytes = 0;
    memset(g, 0, sizeof(*g));
    snprintf(g->dev, sizeof(g->dev), "%s", dev);
    g->fd = open(dev, O_RDWR | O_CLOEXEC);
    if (g->fd < 0)
        return false;
    if (fstat(g->fd, &st) < 0 || !S_ISBLK(st.st_mode) || ioctl(g->fd, 0x80081272 /* BLKGETSIZE64 */, &bytes) < 0
        || ioctl(g->fd, 0x1268 /* BLKSSZGET */, &g->ss) < 0 || g->ss < 512)
    {
        close(g->fd);
        errno = ENOTBLK;
        return false;
    }
    g->sectors = bytes / g->ss;
    uint64_t table = (GPT_PARTS * 128 + g->ss - 1) / g->ss; // sectors of the entries, at both ends of the disk
    g->first = 2 + table;
    g->last = g->sectors > 2 * table + 64 ? g->sectors - table - 2 : 0;
    if (g->last == 0)
    {
        close(g->fd);
        errno = ENOSPC;
        return false;
    }
    return true;
}

// an empty table with a new disk GUID
static bool gpt_new(struct gpt *g)
{
    memset(g->part, 0, sizeof(g->part));
    if (getentropy(g->guid, 16) != 0)
        return false;
    g->guid[7] = (uint8_t)((g->guid[7] & 0x0F) | 0x40); // version 4
    g->guid[8] = (uint8_t)((g->guid[8] & 0x3F) | 0x80);
    return true;
}

static bool gpt_load_at(struct gpt *g, uint64_t lba)
{
    uint8_t *h = calloc(1, g->ss);
    bool ok = h != NULL && gpt_io(g->fd, lba * g->ss, h, g->ss, false) && memcmp(h, "EFI PART", 8) == 0;
    uint32_t size, crc, count, esize, ecrc;
    uint64_t entries;
    if (ok)
    {
        memcpy(&size, h + 12, 4), memcpy(&crc, h + 16, 4), memcpy(&entries, h + 72, 8);
        memcpy(&count, h + 80, 4), memcpy(&esize, h + 84, 4), memcpy(&ecrc, h + 88, 4);
        memset(h + 16, 0, 4);
        // only the usual shape is edited: 128 entries of 128 bytes
        ok = size >= 92 && size <= g->ss && gpt_crc(h, size) == crc && count == GPT_PARTS && esize == 128
             && entries < g->sectors && gpt_io(g->fd, entries * g->ss, g->part, sizeof(g->part), false)
             && gpt_crc(g->part, sizeof(g->part)) == ecrc;
        memcpy(g->guid, h + 56, 16);
    }
    free(h);
    if (!ok)
        memset(g->part, 0, sizeof(g->part));
    return ok;
}

static bool gpt_load(struct gpt *g) // the backup, at the end of the disk, if the first copy is broken
{
    return gpt_load_at(g, 1) || gpt_load_at(g, g->sectors - 1);
}

static bool gpt_write_copy(struct gpt *g, uint64_t header, uint64_t entries, uint64_t other)
{
    uint8_t *h = calloc(1, g->ss);
    if (h == NULL)
        return false;
    uint32_t v[] = { 0x00010000, 92, 0, 0 }, count = GPT_PARTS, esize = 128, ecrc = gpt_crc(g->part, sizeof(g->part));
    memcpy(h, "EFI PART", 8);
    memcpy(h + 8, v, 16);
    memcpy(h + 24, &header, 8), memcpy(h + 32, &other, 8), memcpy(h + 40, &g->first, 8), memcpy(h + 48, &g->last, 8);
    memcpy(h + 56, g->guid, 16);
    memcpy(h + 72, &entries, 8), memcpy(h + 80, &count, 4), memcpy(h + 84, &esize, 4), memcpy(h + 88, &ecrc, 4);
    uint32_t crc = gpt_crc(h, 92);
    memcpy(h + 16, &crc, 4);
    bool ok = gpt_io(g->fd, entries * g->ss, g->part, sizeof(g->part), true) && fsync(g->fd) == 0
              && gpt_io(g->fd, header * g->ss, h, g->ss, true) && fsync(g->fd) == 0;
    free(h);
    return ok;
}

// writes the table and has the kernel read it: the partitions are in /dev when this returns
static bool gpt_save(struct gpt *g)
{
    uint64_t end = g->sectors - 1, table = (GPT_PARTS * 128 + g->ss - 1) / g->ss;
    // the protective MBR: one partition over the whole disk, so that old tools see it is in use. Boot code stays
    uint8_t *mbr = calloc(1, g->ss);
    bool ok = mbr != NULL && gpt_io(g->fd, 0, mbr, g->ss, false);
    if (ok)
    {
        uint32_t start = 1, size = g->sectors - 1 > 0xFFFFFFFF ? 0xFFFFFFFF : (uint32_t)(g->sectors - 1);
        static const uint8_t entry[8] = { 0, 0, 2, 0, 0xEE, 0xFF, 0xFF, 0xFF };
        memset(mbr + 446, 0, 64);
        memcpy(mbr + 446, entry, 8), memcpy(mbr + 454, &start, 4), memcpy(mbr + 458, &size, 4);
        mbr[510] = 0x55, mbr[511] = 0xAA;
        ok = gpt_write_copy(g, end, end - table, 1) && gpt_write_copy(g, 1, 2, end) && gpt_io(g->fd, 0, mbr, g->ss, true)
             && fsync(g->fd) == 0;
    }
    free(mbr);
    return ok && ioctl(g->fd, 0x125F /* BLKRRPART */, 0) == 0;
}

// the free run after sector `from` (inclusive), whole MiBs: *first and *last. False: none
static bool gpt_free_run(const struct gpt *g, uint64_t from, uint64_t *first, uint64_t *last)
{
    uint64_t align = GPT_ALIGN / g->ss, at = (from < g->first ? g->first : from);
    for (;;)
    {
        at = (at + align - 1) / align * align;
        uint64_t end = (g->last + 1) / align * align - 1;
        bool moved = false;
        if (at > g->last || end < at || end > g->last)
            return false;
        for (int i = 0; i < GPT_PARTS; i++)
        {
            const struct gpt_part *p = &g->part[i];
            if (!gpt_used(p) || p->last < at)
                continue;
            if (p->first <= at)
            {
                at = p->last + 1;
                moved = true;
                break;
            }
            if (p->first <= end)
                end = p->first / align * align - 1;
        }
        if (moved)
            continue;
        if (end < at) // less than a MiB between two partitions
        {
            at++;
            continue;
        }
        *first = at;
        *last = end;
        return true;
    }
}

// a partition of bytes (0: all of the largest free run) -> its number, or 0 with errno
static int gpt_add(struct gpt *g, uint64_t bytes, int type, const char *name)
{
    uint64_t need = (bytes + GPT_ALIGN - 1) / GPT_ALIGN * (GPT_ALIGN / g->ss), best = 0, best_first = 0, first, last;
    int slot = 0;
    while (slot < GPT_PARTS && gpt_used(&g->part[slot]))
        slot++;
    for (uint64_t from = 0; gpt_free_run(g, from, &first, &last); from = last + 1)
        if (last - first + 1 > best && (need == 0 || best < need)) // the first that fits, or the largest
            best = last - first + 1, best_first = first;
    if (slot == GPT_PARTS || best == 0 || best < need)
    {
        errno = ENOSPC;
        return 0;
    }
    struct gpt_part *p = &g->part[slot];
    memset(p, 0, sizeof(*p));
    memcpy(p->type, gpt_types[type].guid, 16);
    if (getentropy(p->guid, 16) != 0)
    {
        memset(p, 0, sizeof(*p));
        return 0;
    }
    p->guid[7] = (uint8_t)((p->guid[7] & 0x0F) | 0x40);
    p->guid[8] = (uint8_t)((p->guid[8] & 0x3F) | 0x80);
    p->first = best_first;
    p->last = best_first + (need == 0 ? best : need) - 1;
    for (int i = 0; name != NULL && i < 35 && name[i] != '\0'; i++)
        p->name[i] = (uint8_t)name[i]; // ASCII names only
    return slot + 1;
}

// "512M", "20G", "1T" -> bytes; 0: not a size
static uint64_t gpt_size(const char *s)
{
    char *end;
    errno = 0;
    unsigned long long n = strtoull(s, &end, 10);
    int shift = *end == 'K' ? 10 : *end == 'M' ? 20 : *end == 'G' ? 30 : *end == 'T' ? 40 : -1;
    if (!isdigit((unsigned char)s[0]) || errno != 0 || shift < 0 || end[1] != '\0' || n > (UINT64_MAX >> shift))
        return 0;
    return (uint64_t)n << shift;
}

static void gpt_format_size(uint64_t bytes, char *out, size_t size)
{
    int unit = bytes >= 10ull << 30 ? 30 : 20;
    snprintf(out, size, "%llu %s", (unsigned long long)(bytes >> unit), unit == 30 ? "GiB" : "MiB");
}

// the disks (not their partitions) in /dev, at most max -> how many
static int gpt_disks(char out[][64], int max)
{
    int n = 0;
    DIR *d = opendir("/dev");
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL && n < max;)
    {
        char path[300];
        struct stat st;
        snprintf(path, sizeof(path), "/dev/%s", e->d_name);
        if (strlen(path) >= 64 || stat(path, &st) < 0 || !S_ISBLK(st.st_mode))
            continue;
        bool part = false; // the kernel lists a disk before its partitions
        for (int i = 0; i < n && !part; i++)
        {
            size_t len = strlen(out[i]);
            const char *rest = path + len;
            if (strncmp(path, out[i], len) != 0)
                continue;
            if (isdigit((unsigned char)out[i][len - 1]))
                rest += *rest == 'p';
            part = isdigit((unsigned char)*rest) && rest != path;
        }
        if (!part)
            strcpy(out[n++], path);
    }
    if (d != NULL)
        closedir(d);
    return n;
}
