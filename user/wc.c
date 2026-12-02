// wc [file...]: counts lines, words and bytes of files, or of stdin without arguments
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

static int count(int fd, const char *name)
{
    char buf[512];
    unsigned long lines = 0, words = 0, bytes = 0;
    int in_word = 0;
    long n;

    while ((n = read(fd, buf, sizeof(buf))) > 0)
    {
        for (long i = 0; i < n; i++)
        {
            char c = buf[i];
            int space = c == ' ' || c == '\n' || c == '\t' || c == '\r';

            if (c == '\n')
                lines++;
            if (!space && !in_word)
                words++;
            in_word = !space;
        }
        bytes += n;
    }

    if (n < 0)
    {
        dprintf(STDERR_FILENO, "wc: %s: cannot read\n", name != NULL ? name : "stdin");
        return 1;
    }

    if (name != NULL)
        printf("%lu %lu %lu %s\n", lines, words, bytes, name);
    else
        printf("%lu %lu %lu\n", lines, words, bytes);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return count(STDIN_FILENO, NULL);

    int status = 0;
    for (int i = 1; i < argc; i++)
    {
        int fd = open(argv[i], O_RDONLY);
        if (fd < 0)
        {
            dprintf(STDERR_FILENO, "wc: %s: no such file or directory\n", argv[i]);
            status = 1;
            continue;
        }
        status |= count(fd, argv[i]);
        close(fd);
    }
    return status;
}
