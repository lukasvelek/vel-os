// ln [-s] target name: name becomes a hard link to target, or with -s a symlink holding target
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int sym = argc == 4 && strcmp(argv[1], "-s") == 0;
    if (argc != 3 + sym)
    {
        fprintf(stderr, "usage: ln [-s] target name\n");
        return 2;
    }
    const char *target = argv[1 + sym], *name = argv[2 + sym];
    if ((sym ? symlink(target, name) : link(target, name)) < 0)
    {
        fprintf(stderr, "ln: %s: %s\n", name, strerror(errno));
        return 1;
    }
    return 0;
}
