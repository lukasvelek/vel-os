// indexd (M53d): the search index, a user service (~/.config/vsvc/indexd). It walks $HOME (names starting with '.' are
// left out), watches every directory with inotify, and keeps ~/.cache/index, one path per line, up to date: a file
// saved a moment ago is in it. `search` reads it.
// shortcut: file names only, not the text in documents; a text index (words to files) when names are not enough
#define _DEFAULT_SOURCE
#include <dirent.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_DIRS 4096

static char **paths;
static size_t npaths, cap;
static char *dirs[MAX_DIRS]; // by watch descriptor
static int in_fd;
static char index_path[PATH_MAX];

static void add(const char *path)
{
    for (size_t i = 0; i < npaths; i++)
        if (strcmp(paths[i], path) == 0)
            return;
    if (npaths == cap)
        paths = realloc(paths, (cap = cap ? cap * 2 : 256) * sizeof(*paths));
    paths[npaths++] = strdup(path);
}

static void forget(const char *path) // it and, for a directory, everything under it
{
    size_t len = strlen(path);
    for (size_t i = 0; i < npaths;)
        if (strncmp(paths[i], path, len) == 0 && (paths[i][len] == '\0' || paths[i][len] == '/'))
        {
            free(paths[i]);
            paths[i] = paths[--npaths];
        }
        else
            i++;
    for (int wd = 0; wd < MAX_DIRS; wd++)
        if (dirs[wd] != NULL && strncmp(dirs[wd], path, len) == 0 && (dirs[wd][len] == '\0' || dirs[wd][len] == '/'))
        {
            inotify_rm_watch(in_fd, wd);
            free(dirs[wd]);
            dirs[wd] = NULL;
        }
}

static void walk(const char *dir)
{
    int wd = inotify_add_watch(in_fd, dir, IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO);
    if (wd >= 0 && wd < MAX_DIRS && dirs[wd] == NULL)
        dirs[wd] = strdup(dir);
    DIR *d = opendir(dir);
    if (d == NULL)
        return;
    for (struct dirent *e; (e = readdir(d)) != NULL;)
    {
        if (e->d_name[0] == '.')
            continue;
        char path[PATH_MAX];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        add(path);
        if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode))
            walk(path);
    }
    closedir(d);
}

static void save(void)
{
    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof(tmp), "%s.new", index_path);
    FILE *f = fopen(tmp, "w");
    if (f == NULL)
        return;
    for (size_t i = 0; i < npaths; i++)
        fprintf(f, "%s\n", paths[i]);
    if (fclose(f) == 0)
        rename(tmp, index_path);
}

int main(void)
{
    const char *home = getenv("HOME");
    if (home == NULL)
        return 1;
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/.cache", home);
    mkdir(dir, 0700);
    snprintf(index_path, sizeof(index_path), "%s/.cache/index", home);
    in_fd = inotify_init1(IN_CLOEXEC);
    if (in_fd < 0)
    {
        perror("indexd: inotify");
        return 1;
    }
    walk(home);
    save();
    char buf[4096] __attribute__((aligned(8)));
    for (;;)
    {
        ssize_t n = read(in_fd, buf, sizeof(buf));
        if (n <= 0)
            continue;
        for (char *p = buf; p < buf + n;)
        {
            struct inotify_event *e = (struct inotify_event *)p;
            p += sizeof(*e) + e->len;
            if (e->wd < 0 || e->wd >= MAX_DIRS || dirs[e->wd] == NULL || e->len == 0 || e->name[0] == '.')
                continue;
            char path[PATH_MAX];
            snprintf(path, sizeof(path), "%s/%s", dirs[e->wd], e->name);
            if (e->mask & (IN_DELETE | IN_MOVED_FROM))
                forget(path);
            else
            {
                add(path);
                if (e->mask & IN_ISDIR)
                    walk(path);
            }
        }
        struct pollfd pfd = { .fd = in_fd, .events = POLLIN };
        if (poll(&pfd, 1, 0) == 0) // save once the burst is over
            save();
    }
}
