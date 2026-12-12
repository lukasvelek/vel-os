// File manager (M28f): the folder's entries in a list; a double click or Enter opens a folder, anything else in the program
// its extension is associated with (M32b, /usr/share/associations; edit by default). Up goes to the parent.
// shortcut: names with spaces cannot be passed on (wm's spawn splits at spaces); no copy or move; delete is the trash (Actions).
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
#include "trash.h"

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
        if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0 || strncmp(d->d_name, ".index", 6) == 0)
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


static void on_open(vui_widget *w, void *ctx)
{
    (void)ctx;
    int i = vui_list_selected(w);
    if (i < 0)
        return;
    char name[PATH_MAX], path[PATH_MAX * 2 + 2];
    snprintf(name, sizeof(name), "%s", vui_list_item(w, i));
    size_t n = strlen(name);
    if (n > 0 && name[n - 1] == '/')
    {
        name[n - 1] = '\0';
        if (chdir(name) == 0)
            show();
        return;
    }
    snprintf(path, sizeof(path), "%s/%s", strcmp(cwd, "/") == 0 ? "" : cwd, name);
    vui_open_file(path);
}

static void empty_trash(void *ctx)
{
    (void)ctx;
    if (trash_empty() < 0)
        vui_message_box("Trash", "Some of the trash could not be deleted.");
    show();
}

// the Actions menu (M32b): trash the selected entry, empty the trash, look at it, or restore an entry from it
static void on_action(int item, void *ctx)
{
    (void)ctx;
    char dir[PATH_MAX];
    if (item == 0)
    {
        int i = vui_list_selected(list);
        if (i < 0 || strcmp(vui_list_item(list, i), "../") == 0)
            return;
        char name[PATH_MAX];
        snprintf(name, sizeof(name), "%s", vui_list_item(list, i));
        if (trash_move(name) < 0)
            vui_message_box("Trash", "Cannot move that to the trash.");
        show();
    }
    else if (item == 1)
    {
        vui_confirm("Trash", "Delete everything in the trash for good?", empty_trash, NULL);
    }
    else if (item == 3) // the selected entry of the trash folder goes back
    {
        int i = vui_list_selected(list);
        char name[PATH_MAX];
        if (i < 0 || snprintf(name, sizeof(name), "%s", vui_list_item(list, i)) < 0)
            return;
        if (trash_dir(dir, sizeof(dir)) < 0 || strcmp(cwd, dir) != 0 || trash_restore(name) < 0)
            vui_message_box("Trash", "Open the trash, select an entry that was moved there, and make sure its old place is free.");
        show();
    }
    else if (trash_dir(dir, sizeof(dir)) == 0 && chdir(dir) == 0)
        show();
}

static vui_window *files_win;

// a row dragged out of the list: the file's path is the payload (the editor opens a dropped file)
static void on_drag_row(vui_widget *w, int i, void *ctx)
{
    (void)ctx;
    const char *name = vui_list_item(w, i);
    char path[PATH_MAX * 2 + 2];
    if (name[strlen(name) - 1] == '/')
        return; // shortcut: files only, not folders
    snprintf(path, sizeof(path), "%s/%s", strcmp(cwd, "/") == 0 ? "" : cwd, name);
    vui_drag_start(files_win, name, path);
}

static void on_actions(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    static const char *const items[] = { "Move to the trash", "Empty the trash", "Show the trash", "Restore from the trash" };
    vui_menu("Actions", items, 4, on_action, NULL);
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
    vui_button(bar, "Actions", on_actions, NULL);
    path_label = vui_label(bar, "");
    list = vui_list(root, 16, NULL, NULL);
    vui_list_on_activate(list, on_open, NULL);
    files_win = win;
    vui_list_on_drag(list, on_drag_row, NULL);
    vui_list_on_context(list, on_actions, NULL); // right click: the same menu as Actions
    show();
    return vui_run(win);
}
