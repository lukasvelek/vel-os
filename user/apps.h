#pragma once
// The programs of the desktop, for the panel's dock and menu and for search: /usr/share/apps (a file per program with
// Name= and Exec= lines) and the bundles of the Applications folders (M54a). Include after <velos/vui.h>.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <velos/settings.h>
#include "wm.h"

#define MAX_APPS 256

// file: in /usr/share/apps, or a bundle's path (vui_icon knows both); exec: a wm_spawn command
static struct app { char file[256], name[64], exec[528], prog[64]; } apps[MAX_APPS];
static int napps;

static int by_name(const void *a, const void *b)
{
    return strcmp(((const struct app *)a)->file, ((const struct app *)b)->file);
}

static void load_apps(void)
{
    napps = 0;
    DIR *dir = opendir("/usr/share/apps");
    for (struct dirent *d; dir && (d = readdir(dir)) != NULL && napps < MAX_APPS;)
    {
        if (d->d_name[0] == '.')
            continue;
        struct app *a = &apps[napps];
        memset(a, 0, sizeof(*a));
        snprintf(a->file, sizeof(a->file), "%s", d->d_name);
        char path[300], line[128];
        snprintf(path, sizeof(path), "/usr/share/apps/%s", d->d_name);
        FILE *f = fopen(path, "r");
        while (f && fgets(line, sizeof(line), f))
        {
            line[strcspn(line, "\n")] = '\0';
            if (strncmp(line, "Name=", 5) == 0)
                snprintf(a->name, sizeof(a->name), "%s", line + 5);
            else if (strncmp(line, "Exec=", 5) == 0 && a->exec[0] == '\0')
                snprintf(a->exec, sizeof(a->exec), "%s", line + 5);
        }
        if (f)
            fclose(f);
        if (a->exec[0] == '\0')
            continue;
        if (a->name[0] == '\0')
            snprintf(a->name, sizeof(a->name), "%s", a->file);
        char first[64];
        sscanf(a->exec, "%63s", first);
        const char *base = strrchr(first, '/');
        snprintf(a->prog, sizeof(a->prog), "%s", base ? base + 1 : first);
        napps++;
    }
    if (dir)
        closedir(dir);
    static struct vui_bundle bundles[MAX_APPS];
    int nb = vui_bundles(bundles, MAX_APPS - napps); // M54a
    for (int i = 0; i < nb; i++, napps++)
    {
        struct app *a = &apps[napps];
        snprintf(a->file, sizeof(a->file), "%s", bundles[i].path);
        snprintf(a->name, sizeof(a->name), "%s", bundles[i].name);
        strcpy(a->exec, "/bin/velrun "); // M54c: under its permissions
        wm_quote(a->exec + strlen(a->exec), sizeof(a->exec) - strlen(a->exec), bundles[i].path);
        snprintf(a->prog, sizeof(a->prog), "%s", strrchr(bundles[i].exec, '/') + 1);
    }
    qsort(apps, napps, sizeof(apps[0]), by_name);
}

__attribute__((unused)) static int app_named(const char *file)
{
    for (int i = 0; i < napps; i++)
        if (strcmp(apps[i].file, file) == 0)
            return i;
    return -1;
}

// the app that path is a link to (on the desktop: to its file in /usr/share/apps, or to its bundle), or -1
__attribute__((unused)) static int app_link(const char *path)
{
    static const char dir[] = "/usr/share/apps/";
    char to[512];
    ssize_t n = readlink(path, to, sizeof(to) - 1);
    if (n <= 0)
        return -1;
    to[n] = '\0';
    return app_named(strncmp(to, dir, sizeof(dir) - 1) == 0 ? to + sizeof(dir) - 1 : to);
}

// the last five programs whose first window opened, `recent-apps` in the settings: their files, the newest first
__attribute__((unused)) static int recent_apps(int *out) // Files has no use for it
{
    char kept[512];
    int n = 0;
    vel_setting("recent-apps", kept, sizeof(kept), "");
    for (char *s = strtok(kept, ":"); s && n < 5; s = strtok(NULL, ":"))
        for (int i = 0; i < napps; i++)
            if (strcmp(apps[i].file, s) == 0)
                out[n++] = i;
    return n;
}
