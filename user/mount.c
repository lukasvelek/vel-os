// mount (M59a): what is mounted, or mounts a disk's partition on a directory. The kernel finds out the filesystem
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define VELOS_LIBC
#include <velos/syscall.h>

int main(int argc, char **argv)
{
    if (argc == 1)
    {
        char line[512];
        FILE *f = fopen("/proc/mounts", "re");
        while (f != NULL && fgets(line, sizeof(line), f) != NULL)
            fputs(line, stdout);
        return f == NULL;
    }
    if (argc != 3)
    {
        fprintf(stderr, "usage: mount [DEVICE DIRECTORY]\n");
        return 2;
    }
    long r;
    __asm__ volatile ("syscall" : "=a"(r) : "a"(SYS_MOUNT), "D"(argv[1]), "S"(argv[2]) : "rcx", "r11", "memory");
    if (r < 0)
        fprintf(stderr, "mount: %s on %s: %s\n", argv[1], argv[2], r == -EINVAL ? "no ext2-4, FAT32 or exFAT filesystem" : strerror((int)-r));
    return r < 0;
}
