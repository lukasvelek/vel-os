// The trash (M32b): ~/.trash, a folder. Moving a file there is a rename (so on the same filesystem; across
// filesystems it fails, shortcut: no copy), a name that is taken gets .1, .2 ... after it. Where it came from is
// remembered in ~/.trash/.index (a line "name<TAB>original path" each), so trash_restore can put it back.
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
    char dir[PATH_MAX], to[PATH_MAX * 2 + 16], from[PATH_MAX], origin[PATH_MAX * 2];
    if (trash_dir(dir, sizeof(dir)) < 0 || snprintf(from, sizeof(from), "%s", path) >= (int)sizeof(from))
        return -1;
    while (strlen(from) > 1 && from[strlen(from) - 1] == '/')
        from[strlen(from) - 1] = '\0';
    const char *name = strrchr(from, '/');
    name = name ? name + 1 : from;
    if (from[0] == '/')
        snprintf(origin, sizeof(origin), "%s", from);
    else if (getcwd(origin, sizeof(origin)) == NULL || strlen(origin) + strlen(from) + 2 > sizeof(origin))
        return -1;
    else
        strcat(strcat(origin, "/"), from);
    struct stat st;
    snprintf(to, sizeof(to), "%s/%s", dir, name);
    for (int n = 1; lstat(to, &st) == 0 && n < 1000; n++)
        snprintf(to, sizeof(to), "%s/%s.%d", dir, name, n);
    if (rename(from, to) < 0)
        return -1;
    char index[PATH_MAX + 16];
    snprintf(index, sizeof(index), "%s/.index", dir);
    FILE *f = fopen(index, "a");
    if (f) // shortcut: a name with a newline in it breaks its line; it is then just not restorable
        fprintf(f, "%s\t%s\n", strrchr(to, '/') + 1, origin), fclose(f);
    return 0;
}

// puts the trash entry `name` back where it came from; 0, or -1 (not in the index, or something is there now)
static int trash_restore(const char *name)
{
    char dir[PATH_MAX], index[PATH_MAX + 16], tmp[PATH_MAX + 16], line[PATH_MAX * 3], from[PATH_MAX * 2];
    char entry[PATH_MAX];
    if (trash_dir(dir, sizeof(dir)) < 0 || snprintf(entry, sizeof(entry), "%s", name) >= (int)sizeof(entry))
        return -1;
    while (strlen(entry) > 1 && entry[strlen(entry) - 1] == '/')
        entry[strlen(entry) - 1] = '\0';
    snprintf(index, sizeof(index), "%s/.index", dir);
    snprintf(tmp, sizeof(tmp), "%s/.index.new", dir);
    FILE *in = fopen(index, "r"), *out = fopen(tmp, "w");
    int result = -1;
    size_t len = strlen(entry);
    while (in && out && fgets(line, sizeof(line), in))
    {
        line[strcspn(line, "\n")] = '\0';
        if (result < 0 && strncmp(line, entry, len) == 0 && line[len] == '\t')
        {
            struct stat st;
            snprintf(from, sizeof(from), "%s/%s", dir, entry);
            if (lstat(line + len + 1, &st) != 0 && rename(from, line + len + 1) == 0)
            {
                result = 0; // its line goes
                continue;
            }
        }
        fprintf(out, "%s\n", line);
    }
    if (in)
        fclose(in);
    if (out)
        fclose(out);
    if (rename(tmp, index) < 0)
        unlink(tmp);
    return result;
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
