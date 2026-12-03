// mkdir [-p] dir...: makes directories; -p also makes missing parents, and an existing
// directory is no error
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>

static int make(char *path, int parents)
{
    if (parents)
        for (char *s = path + 1; *s; s++)
            if (*s == '/')
            {
                *s = '\0';
                int err = mkdir(path, 0755) < 0 && errno != EEXIST;
                *s = '/';
                if (err)
                    return -1;
            }
    if (mkdir(path, 0755) == 0)
        return 0;
    struct stat st;
    return parents && errno == EEXIST && stat(path, &st) == 0 && S_ISDIR(st.st_mode) ? 0 : -1;
}

int main(int argc, char **argv)
{
    int status = 0, parents = argc > 1 && strcmp(argv[1], "-p") == 0;
    for (int i = 1 + parents; i < argc; i++)
    {
        if (make(argv[i], parents) < 0)
        {
            fprintf(stderr, "mkdir: %s: %s\n", argv[i], strerror(errno));
            status = 1;
        }
    }
    return status;
}
