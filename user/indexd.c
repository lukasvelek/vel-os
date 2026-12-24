// indexd (M53d): the search index, a user service (~/.config/vsvc/indexd). It walks $HOME (names starting with '.' are
// left out), watches every directory with inotify, and keeps ~/.cache/index, one path per line, up to date: a file
// saved a moment ago is in it. ~/.cache/index-text has the words of the documents (doctext, a program of its own in a sandbox), a line
// with the path and a line with the words. `search` reads both.
// shortcut: all of it is kept in memory and written again at a change, 64 MiB of words at most; a database when homes get bigger
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_DIRS 4096
#define MAX_TEXT (64L << 20)

static struct { char *path, *words; } *paths; // words: NULL, none
static size_t npaths, cap;
static long text_bytes;
static bool text_changed;
static char *dirs[MAX_DIRS]; // by watch descriptor
static int in_fd;
static char index_path[PATH_MAX], text_path[PATH_MAX];

static void add(const char *path)
{
    for (size_t i = 0; i < npaths; i++)
        if (strcmp(paths[i].path, path) == 0)
            return;
    if (npaths == cap)
        paths = realloc(paths, (cap = cap ? cap * 2 : 256) * sizeof(*paths));
    paths[npaths].words = NULL;
    paths[npaths++].path = strdup(path);
}

static void set_words(size_t i, char *words)
{
    if (paths[i].words == NULL && words == NULL)
        return;
    text_bytes += (words ? (long)strlen(words) : 0) - (paths[i].words ? (long)strlen(paths[i].words) : 0);
    free(paths[i].words);
    paths[i].words = words;
    text_changed = true;
}

// what is in the file now
static void read_words(const char *path)
{
    size_t at = 0;
    while (at < npaths && strcmp(paths[at].path, path) != 0)
        at++;
    // pictures, sound, films and archives have none
    static const char *const no[] = { "png", "jpg", "jpeg", "gif", "webp", "mp3", "ogg", "flac", "wav", "mp4", "mkv", "avi", "zip", "gz", "xz", "zst", "iso", "img", "velimg", "o", "so", "a" };
    const char *dot = strrchr(path, '.');
    for (size_t i = 0; dot != NULL && i < sizeof(no) / sizeof(no[0]); i++)
        if (strcasecmp(dot + 1, no[i]) == 0)
            return;
    int fds[2];
    if (at == npaths || text_bytes > MAX_TEXT || pipe2(fds, O_CLOEXEC) < 0)
        return;
    pid_t pid = fork();
    if (pid == 0)
    {
        dup2(fds[1], 1);
        execl("/bin/doctext", "doctext", path, (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    static char buf[257 << 10];
    size_t len = 0;
    for (ssize_t n; len < sizeof(buf) - 1 && (n = read(fds[0], buf + len, sizeof(buf) - 1 - len)) > 0;)
        len += (size_t)n;
    close(fds[0]);
    int st = 1;
    waitpid(pid, &st, 0);
    buf[len] = '\0';
    set_words(at, WIFEXITED(st) && WEXITSTATUS(st) == 0 && len > 0 ? strdup(buf) : NULL);
}

static void forget(const char *path) // it and, for a directory, everything under it
{
    size_t len = strlen(path);
    for (size_t i = 0; i < npaths;)
        if (strncmp(paths[i].path, path, len) == 0 && (paths[i].path[len] == '\0' || paths[i].path[len] == '/'))
        {
            set_words(i, NULL);
            free(paths[i].path);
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
    int wd = inotify_add_watch(in_fd, dir, IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE);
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
        fprintf(f, "%s\n", paths[i].path);
    if (fclose(f) == 0)
        rename(tmp, index_path);
    if (!text_changed)
        return;
    snprintf(tmp, sizeof(tmp), "%s.new", text_path);
    if ((f = fopen(tmp, "w")) == NULL)
        return;
    for (size_t i = 0; i < npaths; i++)
        if (paths[i].words != NULL)
            fprintf(f, "%s\n%s\n", paths[i].path, paths[i].words);
    if (fclose(f) == 0)
        rename(tmp, text_path);
    text_changed = false;
}

int main(void)
{
    const char *home = getenv("HOME");
    if (home == NULL)
        return 1;
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/.cache", home);
    mkdir(dir, 0700);
    umask(077);
    snprintf(index_path, sizeof(index_path), "%s/.cache/index", home);
    snprintf(text_path, sizeof(text_path), "%s/.cache/index-text", home);
    in_fd = inotify_init1(IN_CLOEXEC);
    if (in_fd < 0)
    {
        perror("indexd: inotify");
        return 1;
    }
    walk(home);
    save(); // the names are there at once, the words when they are read
    size_t at_start = npaths;
    for (size_t i = 0; i < at_start; i++)
        read_words(paths[i].path);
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
                size_t before = npaths;
                if (e->mask & IN_ISDIR)
                    walk(path);
                for (size_t i = before; i < npaths; i++) // what came with the folder
                    read_words(paths[i].path);
                if (e->mask & (IN_CLOSE_WRITE | IN_MOVED_TO))
                    read_words(path);
            }
        }
        struct pollfd pfd = { .fd = in_fd, .events = POLLIN };
        if (poll(&pfd, 1, 0) == 0) // save once the burst is over
            save();
    }
}
