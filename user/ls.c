// ls [path...]: lists directories (subdirectories get a trailing /); a file lists as its name
#include <dirent.h>
#include <stdio.h>
#include <sys/stat.h>

static int list(const char *path)
{
    struct stat st;
    if (stat(path, &st) < 0)
    {
        fprintf(stderr, "ls: %s: no such file or directory\n", path);
        return 1;
    }
    if (!S_ISDIR(st.st_mode))
    {
        printf("%s\n", path);
        return 0;
    }

    DIR *dir = opendir(path);
    if (dir == NULL)
    {
        fprintf(stderr, "ls: %s: cannot open\n", path);
        return 1;
    }
    struct dirent *d;
    while ((d = readdir(dir)) != NULL)
        printf("%s%s\n", d->d_name, d->d_type == DT_DIR ? "/" : "");
    closedir(dir);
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
