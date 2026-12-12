// The trash (M32b): ~/.trash, a folder. Moving a file there is a rename (so on the same filesystem; across
// filesystems it fails, shortcut: no copy), a name that is taken gets .1, .2 ... after it. Nothing is
// remembered about where a file came from, so there is no restore: take it out of ~/.trash by hand.
#pragma once
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// ~/.trash into dir (made if needed); 0, or -1 without $HOME
static int trash_dir(char *dir, size_t size)
{
    const char *home = getenv("HOME");
    if (!home || snprintf(dir, size, "%s/.trash", home) >= (int)size)
        return -1;
    mkdir(dir, 0700);
    return 0;
}

static int trash_move(const char *path)
{
    char dir[PATH_MAX], to[PATH_MAX * 2 + 16], from[PATH_MAX];
    if (trash_dir(dir, sizeof(dir)) < 0 || snprintf(from, sizeof(from), "%s", path) >= (int)sizeof(from))
        return -1;
    while (strlen(from) > 1 && from[strlen(from) - 1] == '/')
        from[strlen(from) - 1] = '\0';
    const char *name = strrchr(from, '/');
    name = name ? name + 1 : from;
    struct stat st;
    snprintf(to, sizeof(to), "%s/%s", dir, name);
    for (int n = 1; lstat(to, &st) == 0 && n < 1000; n++)
        snprintf(to, sizeof(to), "%s/%s.%d", dir, name, n);
    return rename(from, to);
}

static int trash_remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) < 0)
        return -1;
    if (S_ISDIR(st.st_mode))
    {
        DIR *d = opendir(path);
        for (struct dirent *e; d && (e = readdir(d));)
        {
            char child[PATH_MAX * 2];
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && snprintf(child, sizeof(child), "%s/%s", path, e->d_name) < (int)sizeof(child))
                trash_remove_tree(child);
        }
        if (d)
            closedir(d);
        return rmdir(path);
    }
    return unlink(path);
}

// deletes what is in the trash for good; 0, or -1 if something stayed
static int trash_empty(void)
{
    char dir[PATH_MAX];
    if (trash_dir(dir, sizeof(dir)) < 0)
        return -1;
    int bad = 0;
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));)
    {
        char path[PATH_MAX * 2];
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) < (int)sizeof(path))
            bad |= trash_remove_tree(path) < 0;
    }
    if (d)
        closedir(d);
    return bad ? -1 : 0;
}
