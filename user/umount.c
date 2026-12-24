// umount (M59a): takes a disk's filesystem off its directory, with everything written
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "raw_syscall.h"

int main(int argc, char **argv)
{
    if (argc != 2)
    {
        fprintf(stderr, "usage: umount DIRECTORY\n");
        return 2;
    }
    long r = RAW1(SYS_UMOUNT, argv[1]);
    if (r < 0)
        fprintf(stderr, "umount: %s: %s\n", argv[1], r == -EBUSY ? "in use (an open file, or a program's working directory)"
                : r == -EINVAL ? "nothing is mounted there" : strerror((int)-r));
    return r < 0;
}
