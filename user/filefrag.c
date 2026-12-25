// filefrag (M59b): in how many pieces files are on their disk. -v: where each piece is (bytes)
//   filefrag [-v] FILE...
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <velos/syscall.h>

struct extent { uint64_t logical, physical, length, reserved[2]; uint32_t flags, more[3]; };
struct map { uint64_t start, length; uint32_t flags, mapped, room, reserved; struct extent e[64]; };

int main(int argc, char **argv)
{
    bool verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
    int bad = 0;
    if (argc < 2 + verbose)
        return fprintf(stderr, "usage: filefrag [-v] FILE...\n"), 2;
    for (int i = 1 + verbose; i < argc; i++)
    {
        int fd = open(argv[i], O_RDONLY);
        unsigned pieces = 0;
        uint64_t at = 0, end = 0;
        bool more = fd >= 0, ok = more;
        while (more)
        {
            struct map m = { .start = at, .length = UINT64_MAX, .room = 64 };
            ok = ioctl(fd, SYS_FIEMAP, &m) == 0;
            more = ok && m.mapped == m.room && !(m.e[m.mapped - 1].flags & 1);
            for (uint32_t k = 0; ok && k < m.mapped; k++)
            {
                struct extent *e = &m.e[k];
                pieces += pieces == 0 || e->physical != end; // a hole alone makes no new piece
                end = e->physical + e->length;
                at = e->logical + e->length;
                if (verbose)
                    printf("%14llu %14llu %12llu\n", (unsigned long long)e->logical, (unsigned long long)e->physical, (unsigned long long)e->length);
            }
        }
        if (ok)
            printf("%s: %u extent%s found\n", argv[i], pieces, pieces == 1 ? "" : "s");
        else
            bad = 1, fprintf(stderr, "filefrag: %s: %s\n", argv[i], strerror(errno));
        if (fd >= 0)
            close(fd);
    }
    return bad;
}
