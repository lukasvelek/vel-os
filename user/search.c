// search (M53d): finds files by name in the index indexd keeps (~/.cache/index). A window with a search field whose
// results update as you type, Enter or a double click opening one with its program (M32b); `search TEXT` prints the
// matches instead (case is ignored).
#define _DEFAULT_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <velos/vui.h>

static vui_widget *field, *list;

static int matches(const char *line, const char *text)
{
    const char *name = strrchr(line, '/') ? strrchr(line, '/') + 1 : line;
    size_t n = strlen(text);
    for (; *name; name++)
        if (strncasecmp(name, text, n) == 0)
            return 1;
    return 0;
}

// calls found(path) for each match, at most limit; returns how many
static int find(const char *text, int limit, void (*found)(const char *))
{
    char path[PATH_MAX], line[PATH_MAX];
    snprintf(path, sizeof(path), "%s/.cache/index", getenv("HOME") ? getenv("HOME") : "");
    FILE *f = fopen(path, "r");
    int n = 0;
    while (f != NULL && n < limit && fgets(line, sizeof(line), f) != NULL)
    {
        line[strcspn(line, "\n")] = '\0';
        if (text[0] && matches(line, text))
            found(line), n++;
    }
    if (f != NULL)
        fclose(f);
    return n;
}

static void print(const char *path)
{
    puts(path);
}

static void show(const char *path)
{
    vui_list_add(list, path);
}

static void on_change(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    vui_list_clear(list);
    find(vui_textbox_text(field), 200, show);
}

static void on_open(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    int i = vui_list_selected(list);
    if (i < 0 && vui_list_count(list) > 0)
        i = 0;
    if (i >= 0)
        vui_open_file(vui_list_item(list, i));
}

int main(int argc, char **argv)
{
    if (argc == 2)
        return find(argv[1], INT32_MAX, print) ? 0 : 1;
    vui_window *win = vui_window_new("Search", 480, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    field = vui_textbox(root, 40);
    vui_textbox_on_change(field, on_change, NULL);
    vui_textbox_on_enter(field, on_open, NULL);
    list = vui_list(root, 12, NULL, NULL);
    vui_list_on_activate(list, on_open, NULL);
    return vui_run(win);
}
