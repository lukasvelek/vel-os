// cat [file...]: prints files, or stdin without arguments
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

static int copy(int fd, const char *name)
{
    char buf[512];
    long n;

    while ((n = read(fd, buf, sizeof(buf))) > 0)
        write(STDOUT_FILENO, buf, n);

    if (n < 0)
    {
        dprintf(STDERR_FILENO, "cat: %s: cannot read\n", name);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return copy(STDIN_FILENO, "stdin");

    int status = 0;
    for (int i = 1; i < argc; i++)
    {
        int fd = open(argv[i], O_RDONLY);
        if (fd < 0)
        {
            dprintf(STDERR_FILENO, "cat: %s: no such file or directory\n", argv[i]);
            status = 1;
            continue;
        }
        status |= copy(fd, argv[i]);
        close(fd);
    }
    return status;
}
