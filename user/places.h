// The favorite folders (M37f), in the sidebars of Files and of libvui's file dialog: ~/.config/favorites, a path on each
// line; without that file they are the usual ones.
#pragma once
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#define APPS "/usr/share/apps"
struct paths { char **path; int n; };

static const char *const usual[] = { N_("Desktop"), N_("Documents"), N_("Downloads"), N_("Pictures"), N_("Music") };

static void paths_add(struct paths *p, const char *path)
{
    for (int i = 0; i < p->n; i++)
        if (strcmp(p->path[i], path) == 0)
            return;
    if ((p->path = realloc(p->path, (p->n + 1) * sizeof(*p->path))) == NULL || (p->path[p->n] = strdup(path)) == NULL)
        abort();
    p->n++;
}

static void paths_drop(struct paths *p, int i)
{
    free(p->path[i]);
    memmove(&p->path[i], &p->path[i + 1], (--p->n - i) * sizeof(*p->path));
}

static void paths_free(struct paths *p)
{
    while (p->n)
        free(p->path[--p->n]);
    free(p->path);
    p->path = NULL;
}

static bool favorites_path(char *out, size_t size, const char *end)
{
    const char *home = getenv("HOME");
    if (home == NULL || snprintf(out, size, "%s/.config", home) >= (int)size)
        return false;
    mkdir(out, 0700);
    return snprintf(out, size, "%s/.config/favorites%s", home, end) < (int)size;
}

static struct paths favorites_read(bool *own) // own: the user has changed them
{
    struct paths p = { 0 };
    char path[PATH_MAX], line[PATH_MAX + 2];
    const char *home = getenv("HOME");
    FILE *f = favorites_path(path, sizeof(path), "") ? fopen(path, "r") : NULL;
    *own = f != NULL;
    while (f && fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\n")] = '\0';
        if (line[0] == '/')
            paths_add(&p, line);
    }
    if (f)
    {
        fclose(f);
        return p;
    }
    if (home)
    {
        paths_add(&p, home);
        for (size_t i = 0; i < sizeof(usual) / sizeof(usual[0]); i++)
            if (snprintf(path, sizeof(path), "%s/%s", home, usual[i]) < (int)sizeof(path))
                paths_add(&p, path);
    }
    paths_add(&p, APPS);
    if (home && snprintf(path, sizeof(path), "%s/.trash", home) < (int)sizeof(path))
        mkdir(path, 0700), paths_add(&p, path);
    paths_add(&p, "/");
    return p;
}

static bool is_folder(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static const char *place_label(const char *path)
{
    char known[PATH_MAX];
    const char *home = getenv("HOME") ? getenv("HOME") : "";
    if (strcmp(path, home) == 0)
        return _("Home");
    if (strcmp(path, "/") == 0)
        return _("Computer");
    if (strcmp(path, APPS) == 0)
        return _("Applications");
    if (snprintf(known, sizeof(known), "%s/.trash", home) < (int)sizeof(known) && strcmp(path, known) == 0)
        return _("Trash");
    for (size_t i = 0; i < sizeof(usual) / sizeof(usual[0]); i++)
        if (snprintf(known, sizeof(known), "%s/%s", home, usual[i]) < (int)sizeof(known) && strcmp(path, known) == 0)
            return _(usual[i]);
    return strrchr(path, '/') + 1;
}

static const char *place_icon(const char *label) // of place_label's
{
    return label == _("Home") ? "home" : label == _("Computer") ? "disks" : label == _("Trash") ? "trash" : label == _("Applications") ? "store" : "folder";
}
