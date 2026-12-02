// ls [dir...]: lists directories; directories get a trailing /
#include "libc.h"

static int list(const char *path)
{
    struct sys_dirent d;
    uint64_t i = 0;

    for (; readdir(path, i, &d) == 0; i++)
        printf("%s%s\n", d.name, d.type == SYS_DIRENT_DIR ? "/" : "");

    if (i > 0)
        return 0;
    if (read_file(path, 0, NULL, 0) == 0) // a file: list just its name
    {
        printf("%s\n", path);
        return 0;
    }
    // shortcut: an empty directory also lands here; tell them apart once there is stat (M11)
    printf("ls: %s: no such file or directory\n", path);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return list("/");

    int status = 0;
    for (int i = 1; i < argc; i++)
        status |= list(argv[i]);
    return status;
}
