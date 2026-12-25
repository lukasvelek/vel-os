// fstrim (M59b): tells the disk which blocks of a filesystem are free. An SSD that knows stays fast and wears evenly; a virtual
// disk's file gets smaller. The service "fstrim" runs "fstrim -a" once a week.
//
//   fstrim [-v] [-m BYTES] DIRECTORY    the filesystem it is on; -m: only runs this long or longer
//   fstrim -a [-v]                      every filesystem whose disk wants to know
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <velos/syscall.h>

static int trim(const char *dir, uint64_t min, bool all, bool verbose)
{
    uint64_t range[3] = { 0, UINT64_MAX, min };
    int fd = open(dir, O_RDONLY | O_DIRECTORY), err = fd < 0 || ioctl(fd, SYS_FITRIM, range) < 0 ? errno : 0;
    if (fd >= 0)
        close(fd);
    if (all && (err == EOPNOTSUPP || err == ENOTTY || err == EROFS))
        return 0; // no such disk
    if (err != 0)
        return fprintf(stderr, "fstrim: %s: %s\n", dir, err == EOPNOTSUPP || err == ENOTTY ? "its disk has no use for it" : strerror(err)), 1;
    if (verbose || all)
        printf("%s: %.1f MiB are free\n", dir, (double)range[1] / (1 << 20));
    return 0;
}

int main(int argc, char **argv)
{
    bool all = false, verbose = false;
    uint64_t min = 0;
    int c, bad = 0;
    while ((c = getopt(argc, argv, "avm:")) != -1)
        if (c == 'a')
            all = true;
        else if (c == 'v')
            verbose = true;
        else if (c == 'm')
            min = strtoull(optarg, NULL, 10);
        else
            return 2;
    if (all ? optind != argc : optind + 1 != argc)
        return fprintf(stderr, "usage: fstrim [-v] [-m BYTES] DIRECTORY | fstrim -a\n"), 2;
    if (!all)
        return trim(argv[optind], min, false, verbose);
    char line[1024], dir[512], type[64];
    FILE *f = fopen("/proc/mounts", "r");
    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
        if (sscanf(line, "%*s %511s %63s", dir, type) == 2 && strncmp(type, "ext", 3) == 0)
            bad |= trim(dir, min, true, verbose);
    return bad;
}
