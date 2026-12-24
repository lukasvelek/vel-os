// search (M53d): finds files by name, and documents by the words in them, in the indexes indexd keeps (~/.cache/index and index-text).
// A window with a search field whose results update as you type, Enter or a double click opening one with its program (M32b);
// `search TEXT` prints the matches instead. Upper and lower case are the same; a document matches when it has all the words, or the
// beginnings or parts of them.
#define _GNU_SOURCE
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <velos/vui.h>
#include "fold.h"

#define SHOWN 200

static vui_widget *field, *list;
static char *hits[SHOWN]; // the list's paths
static int nhits;

static FILE *index_file(const char *name)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/.cache/%s", getenv("HOME") ? getenv("HOME") : "", name);
    return fopen(path, "r");
}

static bool in_name(const char *path, const char *text)
{
    char name[NAME_MAX * 2];
    fold(name, sizeof(name), strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
    return strstr(name, text) != NULL;
}

static bool in_words(const char *words, const char *text)
{
    char copy[512], *rest = copy;
    snprintf(copy, sizeof(copy), "%s", text);
    for (char *w; (w = strtok_r(rest, " ", &rest)) != NULL;)
        if (strstr(words, w) == NULL)
            return false;
    return true;
}

// calls found(path, whether it is the text that matches) for each match, at most limit; returns how many
static int find(const char *what, int limit, void (*found)(const char *, bool))
{
    char text[512], path[PATH_MAX];
    fold(text, sizeof(text), what);
    int n = 0;
    if (text[strspn(text, " ")] == '\0')
        return 0;
    FILE *f = index_file("index");
    while (f != NULL && n < limit && fgets(path, sizeof(path), f) != NULL)
    {
        path[strcspn(path, "\n")] = '\0';
        if (in_name(path, text))
            found(path, false), n++;
    }
    if (f != NULL)
        fclose(f);
    f = strlen(text) < 3 ? NULL : index_file("index-text"); // two letters are in nearly every document
    char *line = NULL;
    size_t cap = 0;
    while (f != NULL && n < limit && fgets(path, sizeof(path), f) != NULL && getline(&line, &cap, f) > 0)
    {
        path[strcspn(path, "\n")] = '\0';
        if (!in_name(path, text) && in_words(line, text))
            found(path, true), n++;
    }
    free(line);
    if (f != NULL)
        fclose(f);
    return n;
}

static void print(const char *path, bool text)
{
    (void)text;
    puts(path);
}

static void show(const char *path, bool text)
{
    char row[PATH_MAX + 64];
    snprintf(row, sizeof(row), text ? _("%s (in the text)") : "%s", path);
    vui_list_add(list, row);
    hits[nhits++] = strdup(path);
}

static void on_change(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    vui_list_clear(list);
    while (nhits > 0)
        free(hits[--nhits]);
    find(vui_textbox_text(field), SHOWN, show);
}

static void on_open(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    int i = vui_list_selected(list);
    if (i < 0 && nhits > 0)
        i = 0;
    if (i >= 0 && i < nhits)
        vui_open_file(hits[i]);
}

int main(int argc, char **argv)
{
    if (argc == 2)
        return find(argv[1], INT_MAX, print) ? 0 : 1;
    vui_window *win = vui_window_new(_("Search"), 480, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    field = vui_textbox(root, 40);
    vui_name(field, _("Search"));
    vui_textbox_on_change(field, on_change, NULL);
    vui_textbox_on_enter(field, on_open, NULL);
    list = vui_list(root, 12, NULL, NULL);
    vui_list_on_activate(list, on_open, NULL);
    return vui_run(win);
}
