// mirror (M51c): two partitions or disks with the same data, one disk to everything else (RAID 1, kernel/drivers/mirror.c).
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../kernel/core/syscall.h"

static const char *base(const char *dev)
{
    return strncmp(dev, "/dev/", 5) == 0 ? dev + 5 : dev;
}

static int control(unsigned op, const char *dev, const char *other)
{
    char path[64];
    struct sys_mirror what = { .op = op };
    snprintf(path, sizeof(path), "/dev/%s", base(dev));
    if (other != NULL && strlen(base(other)) >= sizeof(what.name))
        return errno = ENODEV, -1;
    if (other != NULL)
        strcpy(what.name, base(other));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    int r = fd < 0 ? -1 : ioctl(fd, SYS_MIRROR, &what);
    int e = errno;
    if (fd >= 0)
        close(fd);
    errno = e;
    return r;
}

static const char *why(void)
{
    return errno == EBUSY ? "in use" : errno == ENOSPC ? "too small, or its sectors have another size" : errno == EEXIST ? "the mirror is complete" : strerror(errno);
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "status";
    bool yes = argc > 2 && strcmp(argv[argc - 1], "--yes") == 0;
    argc -= yes;
    if (strcmp(cmd, "status") == 0)
    {
        char text[1024];
        int fd = open("/proc/mirrors", O_RDONLY);
        ssize_t n = fd >= 0 ? read(fd, text, sizeof(text) - 1) : 0;
        text[n > 0 ? n : 0] = '\0';
        fputs(n > 0 ? text : "no mirrors\n", stdout);
        return strstr(text, "missing") != NULL || strstr(text, "failed") != NULL; // for scripts that watch it
    }
    bool create = strcmp(cmd, "create") == 0, add = strcmp(cmd, "add") == 0;
    if (((create || add || strcmp(cmd, "remove") == 0) && argc == 4) || (strcmp(cmd, "stop") == 0 && argc == 3) || (strcmp(cmd, "start") == 0 && argc == 3))
    {
        if ((create || add) && !yes)
        {
            char line[16] = "";
            printf(create ? "Everything on %s and %s is lost. Type yes to go on: " : "Everything on %.0s%s is lost. Type yes to go on: ", argv[2], argv[3]);
            fflush(stdout);
            if (fgets(line, sizeof(line), stdin) == NULL || strcmp(line, "yes\n") != 0)
                return 1;
        }
        unsigned op = create ? SYS_MIRROR_CREATE : add ? SYS_MIRROR_ADD : cmd[0] == 'r' ? SYS_MIRROR_REMOVE : cmd[2] == 'o' ? SYS_MIRROR_STOP : SYS_MIRROR_START;
        int r = control(op, argv[2], argc == 4 ? argv[3] : NULL);
        if (r < 0)
            return fprintf(stderr, "mirror: %s %s%s%s: %s\n", cmd, argv[2], argc == 4 ? " " : "", argc == 4 ? argv[3] : "", why()), 1;
        if (create)
            printf("/dev/md%d\n", r);
        return 0;
    }
    fprintf(stderr, "usage: mirror [status]                    1 if one has lost a disk\n"
                    "       mirror create DEV DEV [--yes]      both become /dev/mdN; what is on them is lost\n"
                    "       mirror remove mdN DEV              goes on without it, to take the disk out\n"
                    "       mirror add mdN DEV [--yes]         a new disk (or the old one again) gets a copy\n"
                    "       mirror stop mdN, mirror start DEV  DEV: any member\n");
    return 2;
}
