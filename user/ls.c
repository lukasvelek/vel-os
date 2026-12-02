// ls [path...]: lists directories (subdirectories get a trailing /); a file lists as its name
#include "libc.h"

static int list(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
    {
        dprintf(STDERR_FILENO, "ls: %s: no such file or directory\n", path);
        return 1;
    }

    struct sys_stat st;
    if (fstat(fd, &st) == 0 && st.type == SYS_STAT_DIR)
    {
        struct sys_dirent d;
        while (readdir(fd, &d) == 1)
            printf("%s%s\n", d.name, d.type == SYS_STAT_DIR ? "/" : "");
    }
    else
    {
        printf("%s\n", path);
    }

    close(fd);
    return 0;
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
