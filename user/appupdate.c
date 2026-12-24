// appupdate (M54c): updates bundles from their feeds, a user service run once a day (/usr/share/vsvc/user/appupdate).
// A bundle's Info names its feed (feed=, an http(s) URL or a path); the feed's first line is "VERSION IMAGE", IMAGE a
// .velimg (URL or path). When VERSION is newer than the bundle's, `velimg update` replaces the bundle with it, but
// only if it is signed by the key that signed the installed one (Signer, written by velimg) and the app is closed;
// an open app keeps its update for the next run.
// The apps that wait are in ~/.config/vel/updates-waiting, a name a line: the panel says so.
#define _DEFAULT_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <velos/vui.h>
#include "session.h"

static int run(char *const argv[], const char *out_path)
{
    pid_t pid = fork();
    if (pid == 0)
    {
        if (out_path != NULL && freopen(out_path, "w", stdout) == NULL)
            _exit(126);
        execv(argv[0], argv);
        _exit(127);
    }
    int status = 1;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

// a local copy of what (a URL is fetched into cache/name); returns its path, or NULL
static const char *get(const char *what, const char *cache, const char *name, char *buf, size_t size)
{
    if (strncmp(what, "http://", 7) != 0 && strncmp(what, "https://", 8) != 0)
        return what;
    snprintf(buf, size, "%s/%s", cache, name);
    char *argv[] = { "/bin/fetch", (char *)what, NULL };
    return run(argv, buf) == 0 ? buf : NULL;
}

// 1 if a is a later version than b (numbers between the dots compared as numbers)
static int newer(const char *a, const char *b)
{
    while (*a || *b)
    {
        char *ea, *eb;
        long x = strtol(a, &ea, 10), y = strtol(b, &eb, 10);
        if (x != y)
            return x > y;
        a = *ea == '.' ? ea + 1 : ea + strlen(ea);
        b = *eb == '.' ? eb + 1 : eb + strlen(eb);
    }
    return 0;
}

int main(void)
{
    const char *home = getenv("HOME");
    char cache[PATH_MAX];
    snprintf(cache, sizeof(cache), "%s/.cache", home ? home : "/tmp");
    static struct vui_bundle b[64];
    int n = vui_bundles(b, 64), failed = 0;
    char list[PATH_MAX], list_new[PATH_MAX + 8];
    FILE *waiting = NULL;
    if (session_path(list, sizeof(list), ".config/vel") != NULL)
    {
        mkdir(list, 0700);
        session_path(list, sizeof(list), ".config/vel/updates-waiting");
        snprintf(list_new, sizeof(list_new), "%s.new", list);
        waiting = fopen(list_new, "w");
    }
    for (int i = 0; i < n; i++)
    {
        if (b[i].feed[0] == '\0')
            continue;
        char buf[PATH_MAX], line[1024], version[64], image[900], img_buf[PATH_MAX];
        const char *feed = get(b[i].feed, cache, "appupdate-feed", buf, sizeof(buf));
        FILE *f = feed ? fopen(feed, "r") : NULL;
        int ok = f && fgets(line, sizeof(line), f) && sscanf(line, "%63s %899s", version, image) == 2;
        if (f)
            fclose(f);
        if (!ok)
        {
            printf("appupdate: %s: no feed at %s\n", b[i].name, b[i].feed);
            failed = 1;
            continue;
        }
        if (!newer(version, b[i].version))
            continue;
        const char *img = get(image, cache, "appupdate.velimg", img_buf, sizeof(img_buf));
        char *argv[] = { "/bin/velimg", "update", (char *)(img ? img : ""), b[i].path, NULL };
        int status = img ? run(argv, NULL) : 1;
        if (status == 0)
            printf("appupdate: %s: updated to %s\n", b[i].name, version);
        else if (status == 4)
        {
            printf("appupdate: %s: %s waits until it is closed\n", b[i].name, version);
            if (waiting)
                fprintf(waiting, "%s\n", b[i].name);
        }
        else
            printf("appupdate: %s: %s was not installed\n", b[i].name, version), failed = 1;
    }
    if (waiting && fclose(waiting) == 0)
        rename(list_new, list);
    return failed;
}
