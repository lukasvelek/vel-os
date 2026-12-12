// File manager (M28f): the folder's entries in a list; a double click or Enter opens a folder, an image in
// the viewer, anything else in the editor. Up goes to the parent.
// shortcut: names with spaces cannot be passed on (wm's spawn splits at spaces); no copy, move or delete yet.
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <velos/vui.h>
#include <velos/wm.h>

static vui_widget *list, *path_label;
static char cwd[PATH_MAX];

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void show(void)
{
    if (getcwd(cwd, sizeof(cwd)) == NULL)
        strcpy(cwd, "/");
    vui_label_set_text(path_label, cwd);
    vui_list_clear(list);
    char *names[512];
    int n = 0;
    DIR *dir = opendir(".");
    for (struct dirent *d; dir && (d = readdir(dir)) != NULL && n < 512;)
    {
        if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0)
            continue;
        struct stat st;
        bool is_dir = stat(d->d_name, &st) == 0 && S_ISDIR(st.st_mode);
        names[n] = malloc(strlen(d->d_name) + 2);
        sprintf(names[n++], "%s%s", d->d_name, is_dir ? "/" : "");
    }
    if (dir)
        closedir(dir);
    qsort(names, n, sizeof(names[0]), by_name);
    for (int i = 0; i < n; i++)
    {
        vui_list_add(list, names[i]);
        free(names[i]);
    }
}

static void on_up(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (chdir("..") == 0)
        show();
}

static bool has_suffix(const char *s, const char *suffix)
{
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && strcasecmp(s + n - m, suffix) == 0;
}

static void on_open(vui_widget *w, void *ctx)
{
    (void)ctx;
    int i = vui_list_selected(w);
    if (i < 0)
        return;
    char name[PATH_MAX], cmd[PATH_MAX * 2 + 16];
    snprintf(name, sizeof(name), "%s", vui_list_item(w, i));
    size_t n = strlen(name);
    if (n > 0 && name[n - 1] == '/')
    {
        name[n - 1] = '\0';
        if (chdir(name) == 0)
            show();
        return;
    }
    bool image = has_suffix(name, ".png") || has_suffix(name, ".jpg") || has_suffix(name, ".jpeg")
                 || has_suffix(name, ".bmp") || has_suffix(name, ".gif");
    snprintf(cmd, sizeof(cmd), "%s %s/%s", image ? "view" : "edit", strcmp(cwd, "/") == 0 ? "" : cwd, name);
    wm_spawn(cmd);
}

int main(void)
{
    vui_window *win = vui_window_new("Files", 360, 0);
    if (win == NULL)
        return 1;
    const char *home = getenv("HOME");
    if (home && chdir(home) != 0)
        chdir("/");
    vui_widget *root = vui_root(win);
    vui_widget *bar = vui_hbox(root);
    vui_button(bar, "Up", on_up, NULL);
    path_label = vui_label(bar, "");
    list = vui_list(root, 16, NULL, NULL);
    vui_list_on_activate(list, on_open, NULL);
    show();
    return vui_run(win);
}
