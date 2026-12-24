// vpart (M59a): lists and changes the partitions of a disk (GPT). Root only, as /dev/vda is.
#include <sys/wait.h>
#include "gpt.h"
#define VELOS_LIBC
#include <velos/syscall.h>

static int fail(const char *what)
{
    fprintf(stderr, "vpart: %s: %s\n", what, errno == EBUSY ? "in use: unmount it first" : strerror(errno));
    return 1;
}

static int list(const char *dev)
{
    struct gpt *g = malloc(sizeof(*g));
    char size[32];
    if (g == NULL || !gpt_open(g, dev))
    {
        free(g);
        return fail(dev);
    }
    bool table = gpt_load(g);
    gpt_format_size(g->sectors * g->ss, size, sizeof(size));
    printf("%s  %s%s\n", dev, size, table ? "" : "  no partition table");
    for (int i = 0; i < GPT_PARTS && table; i++)
    {
        const struct gpt_part *p = &g->part[i];
        char part[80], name[37] = "";
        if (!gpt_used(p))
            continue;
        for (int k = 0; k < 36 && p->name[k] != 0; k++)
            name[k] = p->name[k] < 128 && p->name[k] >= 32 ? (char)p->name[k] : '?';
        gpt_part_dev(dev, i + 1, part, sizeof(part));
        gpt_format_size((p->last - p->first + 1) * g->ss, size, sizeof(size));
        printf("  %-16s %10s  %-26s %s%s\n", part, size, gpt_type_name(p->type), name, gpt_mounted(part) ? "  (mounted)" : "");
    }
    uint64_t first, last;
    for (uint64_t from = 0; table && gpt_free_run(g, from, &first, &last); from = last + 1)
    {
        gpt_format_size((last - first + 1) * g->ss, size, sizeof(size));
        printf("  %-16s %10s\n", "(free)", size);
    }
    close(g->fd);
    free(g);
    return 0;
}

// what is on a partition, by its first bytes: "ext4", "ext2", "fat", "exfat", "ntfs", "encrypted", "swap" or "-"
static const char *contents(const char *part)
{
    uint8_t b[4096] = { 0 };
    int fd = open(part, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || pread(fd, b, sizeof(b), 0) != sizeof(b))
        b[0] = 0;
    if (fd >= 0)
        close(fd);
    return memcmp(b, "VELCRYPT", 8) == 0 ? "encrypted" : b[1080] == 0x53 && b[1081] == 0xEF ? (b[1116] & 4) || (b[1120] & 0x40) ? "ext4" : "ext2"
         : memcmp(b + 3, "EXFAT   ", 8) == 0 ? "exfat" : memcmp(b + 3, "NTFS    ", 8) == 0 ? "ntfs"
         : memcmp(b + 82, "FAT32", 5) == 0 || memcmp(b + 54, "FAT1", 4) == 0 ? "fat" : memcmp(b + 4086, "SWAPSPACE2", 10) == 0 ? "swap" : "-";
}

static void mount_point(const char *dev, char *out, size_t size) // "-": not mounted
{
    char line[512], source[64], where[400];
    FILE *f = fopen("/proc/mounts", "re");
    snprintf(out, size, "-");
    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
        if (sscanf(line, "%63s %399s", source, where) == 2 && strcmp(source, dev + 5) == 0)
            snprintf(out, size, "%s", where);
    if (f != NULL)
        fclose(f);
}

// vpart raw, for Disk utility: everything in one go, a line each, sizes in bytes
//   disk DEVICE BYTES gpt|none        part DEVICE NUMBER START BYTES TYPE CONTENTS MOUNTED-ON|- NAME
//   plain DEVICE CONTENTS MOUNTED-ON|-   (the encrypted partition before it is unlocked)       free START BYTES
static int raw(void)
{
    static struct gpt g;
    char disks[32][64];
    int n = gpt_disks(disks, 32);
    for (int i = 0; i < n; i++)
    {
        if (strncmp(disks[i], "/dev/ram", 8) == 0 || !gpt_open(&g, disks[i]))
            continue;
        bool table = gpt_load(&g);
        printf("disk %s %llu %s\n", disks[i], (unsigned long long)(g.sectors * g.ss), table ? "gpt" : "none");
        for (int k = 0; k < GPT_PARTS && table; k++)
        {
            const struct gpt_part *p = &g.part[k];
            char dev[80], name[37] = "", where[400];
            const char *type = "other";
            struct stat st;
            if (!gpt_used(p))
                continue;
            for (int c = 0; c < 36 && p->name[c] != 0; c++)
                name[c] = p->name[c] < 128 && p->name[c] >= 32 ? (char)p->name[c] : '?';
            for (unsigned t = 0; t < GPT_NTYPES; t++)
                if (memcmp(gpt_types[t].guid, p->type, 16) == 0)
                    type = gpt_types[t].name;
            gpt_part_dev(disks[i], k + 1, dev, sizeof(dev));
            mount_point(dev, where, sizeof(where));
            printf("part %s %d %llu %llu %s %s %s %s\n", dev, k + 1, (unsigned long long)(p->first * g.ss),
                   (unsigned long long)((p->last - p->first + 1) * g.ss), type, contents(dev), where, name);
            strcat(dev, "c");
            if (stat(dev, &st) == 0)
            {
                mount_point(dev, where, sizeof(where));
                printf("plain %s %s %s\n", dev, contents(dev), where);
            }
        }
        uint64_t first, last;
        for (uint64_t from = 0; table && gpt_free_run(&g, from, &first, &last); from = last + 1)
            printf("free %llu %llu\n", (unsigned long long)(first * g.ss), (unsigned long long)((last - first + 1) * g.ss));
        close(g.fd);
    }
    return 0;
}

// what the disk says of itself (S.M.A.R.T.). Exit status 0: well, 3: it expects to fail
static int health(const char *dev)
{
    struct sys_disk_health h;
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || ioctl(fd, SYS_DISK_HEALTH, &h) < 0)
    {
        fprintf(stderr, "vpart: %s: %s\n", dev, errno == ENOTTY ? "this disk says nothing about its health" : strerror(errno));
        return 1;
    }
    close(fd);
    printf("%s  %s\n", h.model, h.serial);
    printf("Health: %s\n", h.failing ? "FAILING: copy what is on it to another disk now" : "good");
    if (h.celsius != -1)
        printf("Temperature: %d C\n", h.celsius);
    if (h.hours != UINT64_MAX)
        printf("Switched on: %llu hours\n", (unsigned long long)h.hours);
    if (h.bad_sectors != UINT64_MAX)
        printf("Bad sectors or errors: %llu\n", (unsigned long long)h.bad_sectors);
    if (h.wear != 0xFF)
        printf("Worn: %u %%\n", h.wear);
    if (h.written_mib != UINT64_MAX)
        printf("Written: %llu GiB\n", (unsigned long long)(h.written_mib >> 10));
    return h.failing ? 3 : 0;
}

static int run(const char *a, const char *b, const char *c, const char *d)
{
    pid_t pid = fork();
    if (pid == 0)
    {
        execl(a, a, b, c, d, (char *)NULL);
        _exit(127);
    }
    int status = -1;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
        return 127;
    return WEXITSTATUS(status);
}

static int usage(void)
{
    fprintf(stderr, "usage: vpart list [DISK]\n"
                    "       vpart health DISK              its own report: temperature, bad sectors, whether it is failing\n"
                    "       vpart new DISK --yes           an empty partition table; everything on the disk is lost\n"
                    "       vpart add DISK SIZE TYPE [NAME]  SIZE: 512M, 20G or max; TYPE: efi, linux, swap, data\n"
                    "       vpart delete DISK N --yes      what is on partition N is lost\n"
                    "       vpart grow DISK N SIZE         larger only; an ext2-4 filesystem on it grows too\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return usage();
    const char *cmd = argv[1];
    if (strcmp(cmd, "list") == 0 && argc <= 3)
    {
        char disks[32][64];
        if (argc == 3)
            return list(argv[2]);
        int n = gpt_disks(disks, 32), r = 0;
        for (int i = 0; i < n; i++)
            r |= list(disks[i]);
        return r;
    }
    if (strcmp(cmd, "raw") == 0 && argc == 2)
        return raw();
    if (strcmp(cmd, "health") == 0 && argc == 3)
        return health(argv[2]);
    if (argc < 4)
        return usage();

    const char *dev = argv[2];
    static struct gpt g;
    if (!gpt_open(&g, dev))
        return fail(dev);
    if (strcmp(cmd, "new") == 0)
    {
        if (argc != 4 || strcmp(argv[3], "--yes") != 0)
            return usage();
        gpt_load(&g);
        for (int i = 0; i < GPT_PARTS; i++)
        {
            char part[80];
            gpt_part_dev(dev, i + 1, part, sizeof(part));
            if (gpt_mounted(part) || gpt_mounted(dev))
            {
                errno = EBUSY;
                return fail(gpt_mounted(dev) ? dev : part);
            }
        }
        return gpt_new(&g) && gpt_save(&g) ? 0 : fail(dev);
    }

    if (!gpt_load(&g))
    {
        fprintf(stderr, "vpart: %s has no partition table (vpart new makes one)\n", dev);
        return 1;
    }
    char part[80];
    if (strcmp(cmd, "add") == 0 && (argc == 5 || argc == 6))
    {
        bool max = strcmp(argv[3], "max") == 0;
        uint64_t bytes = max ? 0 : gpt_size(argv[3]);
        int type = gpt_type(argv[4]);
        if ((bytes == 0 && !max) || type < 0)
            return usage();
        int n = gpt_add(&g, bytes, type, argc == 6 ? argv[5] : NULL);
        if (n == 0 || !gpt_save(&g))
            return fail(dev);
        gpt_part_dev(dev, n, part, sizeof(part));
        printf("%s\n", part);
        return 0;
    }

    int n = atoi(argv[3]);
    if (n < 1 || n > GPT_PARTS || !gpt_used(&g.part[n - 1]))
    {
        fprintf(stderr, "vpart: %s has no partition %s\n", dev, argv[3]);
        return 1;
    }
    struct gpt_part *p = &g.part[n - 1];
    gpt_part_dev(dev, n, part, sizeof(part));
    if (gpt_mounted(part))
    {
        errno = EBUSY;
        return fail(part);
    }
    if (strcmp(cmd, "delete") == 0 && argc == 5 && strcmp(argv[4], "--yes") == 0)
    {
        memset(p, 0, sizeof(*p));
        return gpt_save(&g) ? 0 : fail(dev);
    }
    if (strcmp(cmd, "grow") == 0 && argc == 5)
    {
        // shortcut: no shrinking and no moving: both can lose files; make a new partition and copy instead
        uint64_t first, last, align = GPT_ALIGN / g.ss, bytes = gpt_size(argv[4]);
        bool max = strcmp(argv[4], "max") == 0;
        if (bytes == 0 && !max)
            return usage();
        if (!gpt_free_run(&g, p->last + 1, &first, &last) || first != (p->last + align) / align * align)
            last = p->last; // nothing free right behind it
        uint64_t end = max ? last : p->first + bytes / g.ss - 1;
        if (end < p->last || end > last || (max && end == p->last))
        {
            fprintf(stderr, "vpart: %s can't have that size: it can grow up to %llu MiB\n", part,
                    (unsigned long long)((last - p->first + 1) * g.ss >> 20));
            return 1;
        }
        p->last = end;
        if (!gpt_save(&g))
            return fail(dev);
        uint8_t magic[2];
        int fd = open(part, O_RDONLY | O_CLOEXEC);
        bool ext = fd >= 0 && pread(fd, magic, 2, 1024 + 56) == 2 && magic[0] == 0x53 && magic[1] == 0xEF;
        if (fd >= 0)
            close(fd);
        if (ext && (run("/usr/bin/e2fsck", "-f", "-p", part) > 1 || run("/usr/bin/resize2fs", part, NULL, NULL) != 0))
        {
            fprintf(stderr, "vpart: %s is larger now, but the filesystem on it is not: see above\n", part);
            return 1;
        }
        return 0;
    }
    return usage();
}
