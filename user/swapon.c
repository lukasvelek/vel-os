// swapon (M65): "swapon /dev/vdb2" puts swap on a partition of type swap, whose contents are lost; "swapon -a" on the ones
// that /etc/swap names (the installer writes it; a partition's GUID a line, since device names move), at boot; alone it
// tells how much is used. "swapon -d" turns it off (swapoff). The kernel encrypts it with a new key every time.
// "swapon /var/swap" uses a file, which "swapon -c /var/swap 2048" makes (MiB); "swapon ram" only compresses, in memory.
// Both may stand in /etc/swap too.
#include "gpt.h"
#include "raw_syscall.h"

static int on(const char *dev)
{
    long r = RAW1(SYS_SWAP, dev);
    if (r < 0)
        fprintf(stderr, "swapon: %s: %s\n", dev, strerror((int)-r));
    return r < 0;
}

// partition n of the open table g is the one asked for: by its device, or by its GUID in hex
static bool wanted(const struct gpt *g, int n, const char *dev, const char *guid)
{
    char name[80], hex[33];
    gpt_part_dev(g->dev, n + 1, name, sizeof(name));
    for (int i = 0; i < 16; i++)
        snprintf(hex + 2 * i, 3, "%02x", g->part[n].guid[i]);
    return dev ? strcmp(dev, name) == 0 : strcmp(guid, hex) == 0;
}

static int make_file(const char *path, long mib)
{
    static char zeros[1 << 20];
    int fd = mib < 1 ? -1 : open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    bool ok = fd >= 0;
    for (long i = 0; ok && i < mib; i++) // written out: a hole has no place on the disk
        ok = write(fd, zeros, sizeof(zeros)) == (ssize_t)sizeof(zeros);
    ok = ok && fsync(fd) == 0;
    if (!ok)
        fprintf(stderr, "swapon: cannot make %s: %s\n", path, mib < 1 ? "how many MiB?" : strerror(errno));
    if (fd >= 0)
        close(fd);
    if (fd >= 0 && !ok)
        unlink(path);
    return !ok;
}

static bool is_place(const char *s) // not a partition
{
    return strcmp(s, "ram") == 0 || (s[0] == '/' && strncmp(s, "/dev/", 5) != 0);
}

static int find_and_on(const char *dev, const char *guid)
{
    static struct gpt g;
    char disks[16][64], name[80];
    int n = gpt_disks(disks, 16);
    for (int i = 0; i < n; i++)
    {
        if (!gpt_open(&g, disks[i]))
            continue;
        bool table = gpt_load(&g);
        close(g.fd);
        for (int p = 0; table && p < GPT_PARTS; p++)
            if (gpt_used(&g.part[p]) && wanted(&g, p, dev, guid))
            {
                gpt_part_dev(disks[i], p + 1, name, sizeof(name));
                if (memcmp(g.part[p].type, gpt_types[gpt_type("swap")].guid, 16) == 0)
                    return on(name);
                fprintf(stderr, "swapon: %s is not a swap partition (its type is: %s); vpart changes that\n", name, gpt_type_name(g.part[p].type));
                return 1;
            }
    }
    fprintf(stderr, "swapon: there is no partition %s\n", dev ? dev : guid);
    return 1;
}

int main(int argc, char **argv)
{
    char line[128];
    if (argc == 1)
    {
        FILE *f = fopen("/proc/meminfo", "re");
        while (f && fgets(line, sizeof(line), f))
            if (strncmp(line, "Swap", 4) == 0)
                fputs(line, stdout);
        return f == NULL;
    }
    if (geteuid() != 0)
        return fprintf(stderr, "swapon: only root can do that\n"), 1;
    if (argc == 2 && strcmp(argv[1], "-d") == 0)
    {
        long r = RAW1(SYS_SWAP, 0);
        if (r < 0)
            fprintf(stderr, "swapoff: %s\n", r == -EINVAL ? "no swap is on" : strerror((int)-r));
        return r < 0;
    }
    if (argc == 2 && strcmp(argv[1], "-a") == 0)
    {
        FILE *f = fopen("/etc/swap", "re");
        int bad = 0;
        while (f && fgets(line, sizeof(line), f))
        {
            line[strcspn(line, " \r\n")] = '\0';
            if (line[0] && line[0] != '#')
                bad |= is_place(line) ? on(line) : find_and_on(NULL, line);
        }
        return bad;
    }
    if (argc == 4 && strcmp(argv[1], "-c") == 0)
        return make_file(argv[2], atol(argv[3]));
    if (argc != 2 || argv[1][0] == '-')
        return fprintf(stderr, "usage: swapon [PARTITION | FILE | ram | -a | -d | -c FILE MIB]\n"), 2;
    return is_place(argv[1]) ? on(argv[1]) : find_and_on(argv[1], NULL);
}
