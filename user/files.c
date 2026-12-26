// File manager (M28f): the folder's entries in a list; a double click or Enter opens a folder, anything else in the program
// its extension is associated with (M32b, /usr/share/associations; edit by default). Up goes to the parent.
// `files FOLDER` starts there. shortcut: no copy or move; delete is the trash (Actions).
// M37f: places on the left (home, its usual folders, the trash, the whole disk), and Grid shows the folder as tiles, an
// image's tile its thumbnail. Thumbnails come from /bin/thumb, a child process under a system call filter, so a bad
// image only loses its own thumbnail. files --selftest DIR checks the thumbnails and places (make test).
// shortcut: a thumbnail is made while the grid is drawn, one child at a time, and kept until the folder changes
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <velos/vui.h>
#include <velos/wm.h>
#include "trash.h"

static vui_widget *list, *path_label, *grid, *places, *view_button;
static char cwd[PATH_MAX];

// ---- thumbnails (M37f) ----
#define THUMB 64
#define MAX_TILES 512
struct tile { char name[NAME_MAX + 2]; uint32_t *px; int w, h; bool tried; };
static struct tile tiles[MAX_TILES];
static int ntiles, tile_sel;

static bool is_image(const char *name)
{
    return strcmp(vui_association(name), "view") == 0;
}

// the picture made small, on the grid's background; false if it failed (or crashed: its own problem)
static bool make_thumb(const char *file, struct tile *t)
{
    t->px = vui_thumbnail(file, THUMB, &t->w, &t->h);
    for (int i = 0; t->px && i < t->w * t->h; i++)
    {
        uint32_t s = t->px[i], a = s >> 24, out = 0;
        for (int k = 0; k < 24; k += 8)
            out |= (((s >> k & 255) * a + (vui_theme.field >> k & 255) * (255 - a) + 127) / 255) << k;
        t->px[i] = out;
    }
    return t->px != NULL;
}

static void tiles_clear(void)
{
    for (int i = 0; i < ntiles; i++)
        free(tiles[i].px);
    memset(tiles, 0, sizeof(tiles[0]) * ntiles);
    ntiles = 0;
    tile_sel = 0;
}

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
    tiles_clear();
    for (int i = 0; i < n; i++)
    {
        vui_list_add(list, names[i]);
        if (ntiles < MAX_TILES)
            snprintf(tiles[ntiles++].name, sizeof(tiles[0].name), "%s", names[i]);
        free(names[i]);
    }
    if (grid)
        vui_changed(grid);
}

static void on_up(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (chdir("..") == 0)
        show();
}


static void open_name(const char *entry)
{
    char name[PATH_MAX], path[PATH_MAX * 2 + 2];
    snprintf(name, sizeof(name), "%s", entry);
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

static void on_open(vui_widget *w, void *ctx)
{
    (void)ctx;
    int i = vui_list_selected(w);
    if (i >= 0)
        open_name(vui_list_item(w, i));
}

// ---- the grid (M37f): tiles of 96 x 96, the thumbnail or the first letters, the name under it ----
#define TILE_W 104
#define TILE_H 100

static int grid_cols(vui_widget *w) { return w->w / TILE_W > 0 ? w->w / TILE_W : 1; }

static void grid_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    *pw = 4 * TILE_W;
    *ph = 4 * TILE_H;
}

static void grid_draw(vui_widget *w)
{
    vui_fill(w->win, w->x, w->y, w->w, w->h, vui_theme.field);
    int cols = grid_cols(w);
    for (int i = 0; i < ntiles; i++)
    {
        struct tile *t = &tiles[i];
        int x = w->x + i % cols * TILE_W, y = w->y + i / cols * TILE_H;
        if (y >= w->y + w->h)
            break;
        if (i == tile_sel)
            vui_fill_round(w->win, x + 2, y + 2, TILE_W - 4, TILE_H - 4, 6, vui_theme.button_hot);
        if (!t->tried && is_image(t->name))
        {
            t->tried = true;
            make_thumb(t->name, t);
        }
        if (t->px)
            vui_blit(w->win, x + (TILE_W - t->w) / 2, y + 6 + (THUMB - t->h) / 2, t->px, t->w, t->h);
        else
        {
            vui_fill_round(w->win, x + (TILE_W - 48) / 2, y + 14, 48, 48, 8, t->name[strlen(t->name) - 1] == '/' ? vui_theme.accent : vui_theme.button);
            char ext[8] = "";
            const char *dot = strrchr(t->name, '.');
            snprintf(ext, sizeof(ext), "%.4s", dot && dot[1] ? dot + 1 : t->name[strlen(t->name) - 1] == '/' ? "" : "file");
            vui_text(w->win, x + (TILE_W - vui_text_width(ext)) / 2, y + 30, ext, vui_theme.fg);
        }
        char label[16];
        snprintf(label, sizeof(label), strlen(t->name) > 14 ? "%.12s…" : "%s", t->name);
        vui_text(w->win, x + (TILE_W - vui_text_width(label)) / 2, y + 6 + THUMB + 8, label, vui_theme.fg);
    }
}

static int grid_event(vui_widget *w, const struct vui_event *e)
{
    int cols = grid_cols(w);
    if (e->type == VUI_POINTER_DOWN && e->button == 0)
    {
        vui_focus(w);
        int i = (e->y - w->y) / TILE_H * cols + (e->x - w->x) / TILE_W;
        if (i < ntiles && (e->x - w->x) / TILE_W < cols)
        {
            tile_sel = i;
            vui_invalidate(w);
            if (e->clicks == 2)
                open_name(tiles[i].name);
        }
        return 1;
    }
    if (e->type != VUI_KEY || ntiles == 0)
        return 0;
    int n = e->key == VUI_KEY_LEFT ? -1 : e->key == VUI_KEY_RIGHT ? 1 : e->key == VUI_KEY_UP ? -cols : e->key == VUI_KEY_DOWN ? cols : 0;
    if (e->key == VUI_KEY_ENTER)
        open_name(tiles[tile_sel].name);
    else if (n == 0)
        return 0;
    tile_sel = tile_sel + n < 0 ? 0 : tile_sel + n >= ntiles ? ntiles - 1 : tile_sel + n;
    vui_invalidate(w);
    return 1;
}

static const struct vui_ops grid_ops = { grid_measure, NULL, grid_draw, grid_event, NULL };

static void on_view(vui_widget *w, void *ctx) // List or Grid
{
    (void)ctx;
    bool to_grid = !(list->flags & VUI_HIDDEN);
    list->flags ^= VUI_HIDDEN;
    grid->flags ^= VUI_HIDDEN;
    vui_button_set_text(w, to_grid ? _("List") : _("Grid"));
    vui_focus(to_grid ? grid : list);
    vui_changed(vui_root(w->win));
}

// ---- places (M37f) ----
static char place_path[8][PATH_MAX];
static int nplaces;

static void add_place(const char *label, const char *path)
{
    struct stat st;
    if (nplaces < 8 && stat(path, &st) == 0 && S_ISDIR(st.st_mode))
    {
        snprintf(place_path[nplaces++], PATH_MAX, "%s", path);
        vui_list_add(places, label);
    }
}

static void on_place(vui_widget *w, void *ctx)
{
    (void)ctx;
    int i = vui_list_selected(w);
    if (i >= 0 && chdir(place_path[i]) == 0)
        show();
}

static void empty_trash(void *ctx)
{
    (void)ctx;
    if (trash_empty() < 0)
        vui_message_box(_("Trash"), _("Some of the trash could not be deleted."));
    show();
}

// ---- backups (M53d): the snapshots /bin/backup makes, looked at as folders ----

static char backup_dest[PATH_MAX]; // where they go, from the user's backup service; "" if there is none
static char back_snap[32], back_rel[PATH_MAX]; // what is being put back

static void find_backups(void)
{
    char path[PATH_MAX], line[PATH_MAX];
    snprintf(path, sizeof(path), "%s/.config/vsvc/backup", getenv("HOME") ? getenv("HOME") : "");
    FILE *f = fopen(path, "r");
    backup_dest[0] = '\0';
    while (f && fgets(line, sizeof(line), f))
        if (sscanf(line, "command=/bin/backup %s", backup_dest) == 1)
            while (strlen(backup_dest) > 1 && backup_dest[strlen(backup_dest) - 1] == '/')
                backup_dest[strlen(backup_dest) - 1] = '\0';
    if (f)
        fclose(f);
}

// this folder, inside a snapshot: its name into snap and the folder's path under home into rel ("" for home)
static bool in_backup(char snap[32], char *rel, size_t size)
{
    size_t n = strlen(backup_dest);
    if (n == 0 || strncmp(cwd, backup_dest, n) != 0 || cwd[n] != '/')
        return false;
    const char *p = cwd + n + 1, *slash = strchrnul(p, '/');
    snprintf(snap, 32, "%.*s", (int)(slash - p), p);
    snprintf(rel, size, "%s", *slash ? slash + 1 : "");
    return true;
}

// this folder as it was: the newest snapshot that has it ("../" from its top leads to the older ones)
static void show_backups(void)
{
    const char *home = getenv("HOME");
    char best[32] = "", path[PATH_MAX * 2];
    size_t hl = home ? strlen(home) : 0;
    const char *rel = home && strncmp(cwd, home, hl) == 0 && cwd[hl] == '/' ? cwd + hl : "";
    find_backups();
    DIR *d = backup_dest[0] ? opendir(backup_dest) : NULL;
    for (struct dirent *e; d && (e = readdir(d)) != NULL;)
    {
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s%s", backup_dest, e->d_name, rel);
        if (e->d_name[0] >= '0' && e->d_name[0] <= '9' && strlen(e->d_name) < sizeof(best) && strcmp(e->d_name, best) > 0 && stat(path, &st) == 0 && S_ISDIR(st.st_mode))
            strcpy(best, e->d_name);
    }
    if (d)
        closedir(d);
    snprintf(path, sizeof(path), "%s/%s%s", backup_dest, best, rel);
    if (best[0] == '\0' || chdir(path) != 0)
        vui_message_box(_("Backups"), backup_dest[0] ? _("No backup has this folder yet.") : _("No backups are set up (backup, in the manual)."));
    else
        show();
}

static void put_back(void *ctx)
{
    (void)ctx;
    int st = 1;
    pid_t pid = fork();
    if (pid == 0)
    {
        execl("/bin/backup", "backup", "restore", backup_dest, back_rel, back_snap, (char *)NULL);
        _exit(127);
    }
    waitpid(pid, &st, 0);
    char text[PATH_MAX + 80];
    bool ok = pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
    snprintf(text, sizeof(text), ok ? _("%s is back.") : _("%s was not put back."), back_rel);
    vui_message_box(_("Backups"), text);
}

static void restore_selected(void)
{
    char rel[PATH_MAX], path[PATH_MAX * 2];
    int i = vui_list_selected(list);
    struct stat st;
    find_backups();
    if (i < 0 || strcmp(vui_list_item(list, i), "../") == 0 || !in_backup(back_snap, rel, sizeof(rel)))
    {
        vui_message_box(_("Backups"), _("Open the backups and select what should come back."));
        return;
    }
    snprintf(back_rel, sizeof(back_rel), "%s%s%s", rel, rel[0] ? "/" : "", vui_list_item(list, i));
    if (back_rel[strlen(back_rel) - 1] == '/')
        back_rel[strlen(back_rel) - 1] = '\0';
    snprintf(path, sizeof(path), "%s/%s", getenv("HOME") ? getenv("HOME") : "", back_rel);
    if (lstat(path, &st) != 0)
        put_back(NULL);
    else if (S_ISDIR(st.st_mode))
        vui_message_box(_("Backups"), _("That folder is there; move it away first."));
    else
        vui_confirm(_("Backups"), _("Replace the file that is there now by the one from the backup?"), put_back, NULL);
}

// the Actions menu (M32b): trash the selected entry, empty the trash, look at it, or restore an entry from it; and backups
static void on_action(int item, void *ctx)
{
    (void)ctx;
    char dir[PATH_MAX];
    if (item == 4)
        show_backups();
    else if (item == 5)
        restore_selected();
    else if (item == 0)
    {
        int i = vui_list_selected(list);
        if (i < 0 || strcmp(vui_list_item(list, i), "../") == 0)
            return;
        char name[PATH_MAX];
        snprintf(name, sizeof(name), "%s", vui_list_item(list, i));
        if (trash_move(name) < 0)
            vui_message_box(_("Trash"), _("Cannot move that to the trash."));
        show();
    }
    else if (item == 1)
    {
        vui_confirm(_("Trash"), _("Delete everything in the trash for good?"), empty_trash, NULL);
    }
    else if (item == 3) // the selected entry of the trash folder goes back
    {
        int i = vui_list_selected(list);
        char name[PATH_MAX];
        if (i < 0 || snprintf(name, sizeof(name), "%s", vui_list_item(list, i)) < 0)
            return;
        if (trash_dir(dir, sizeof(dir)) < 0 || strcmp(cwd, dir) != 0 || trash_restore(name) < 0)
            vui_message_box(_("Trash"), _("Open the trash, select an entry that was moved there, and make sure its old place is free."));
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
    static const char *const items[] = { N_("Move to the trash"), N_("Empty the trash"), N_("Show the trash"), N_("Restore from the trash"),
                                         ("-" N_("Show the backups")), N_("Restore from the backup") };
    vui_menu(_("Actions"), items, 6, on_action, NULL);
}

int main(int argc, char **argv)
{
    bool test = argc > 1 && strcmp(argv[1], "--selftest") == 0;
    vui_window *win = vui_window_new(_("Files"), 600, 0);
    if (win == NULL)
        return 1;
    const char *home = getenv("HOME");
    if (test && argc > 2)
        home = argv[2];
    if ((test || argc < 2 || chdir(argv[1]) != 0) && home && chdir(home) != 0)
        chdir("/");
    vui_widget *root = vui_root(win);
    vui_widget *bar = vui_hbox(root);
    vui_button(bar, _("Up"), on_up, NULL);
    vui_button(bar, _("Actions"), on_actions, NULL);
    view_button = vui_button(bar, _("Grid"), on_view, NULL);
    path_label = vui_label(bar, "");
    vui_widget *body = vui_hbox(root);
    vui_box_set(body, 0, 6);
    vui_expand(body);
    places = vui_list(body, 16, on_place, NULL);
    char trash[PATH_MAX], sub[PATH_MAX];
    if (home)
    {
        add_place(_("Home"), home);
        static const char *const usual[] = { N_("Desktop"), N_("Documents"), N_("Downloads"), N_("Pictures"), N_("Music") };
        for (int i = 0; i < 5; i++)
            if (snprintf(sub, sizeof(sub), "%s/%s", home, usual[i]) < (int)sizeof(sub))
                add_place(usual[i], sub);
    }
    if (trash_dir(trash, sizeof(trash)) == 0)
        add_place(_("Trash"), trash);
    add_place(_("Computer"), "/");
    vui_widget *main_box = vui_vbox(body);
    vui_box_set(main_box, 0, 0);
    vui_expand(main_box);
    list = vui_list(main_box, 16, NULL, NULL);
    vui_expand(list);
    grid = calloc(1, sizeof(vui_widget));
    vui_widget_init(grid, main_box, &grid_ops);
    grid->flags |= VUI_FOCUSABLE | VUI_EXPAND | VUI_HIDDEN;
    vui_list_on_activate(list, on_open, NULL);
    files_win = win;
    vui_list_on_drag(list, on_drag_row, NULL);
    vui_list_on_context(list, on_actions, NULL); // right click: the same menu as Actions
    show();
    if (test) // make test: DIR holds good.png and bad.png (not an image): one thumbnail, and the places
    {
        int good = -1, bad = -1;
        for (int i = 0; i < ntiles; i++)
        {
            if (strcmp(tiles[i].name, "good.png") == 0)
                good = i;
            if (strcmp(tiles[i].name, "bad.png") == 0)
                bad = i;
        }
        bool ok = good >= 0 && bad >= 0 && make_thumb("good.png", &tiles[good]) && tiles[good].w > 0 && tiles[good].w <= THUMB
                  && !make_thumb("bad.png", &tiles[bad]) && nplaces >= 2 && strcmp(vui_list_item(places, nplaces - 1), _("Computer")) == 0;
        bool japanese = false; // M39a: a file with a Japanese name shows (its tile, its glyphs)
        for (int i = 0; i < ntiles; i++)
            japanese |= strcmp(tiles[i].name, "\u65e5\u672c\u8a9e.txt") == 0 && vui_text_covered(tiles[i].name);
        ok = ok && japanese;
        // M53d: this folder in its backup, and a file from there back (DIR/.config/vsvc/backup says where they are)
        char want[PATH_MAX];
        setenv("HOME", home, 1);
        show_backups();
        snprintf(want, sizeof(want), "%s/2027-01-15-080000", backup_dest);
        ok = ok && backup_dest[0] && strcmp(cwd, want) == 0;
        for (int i = 0; ok && i < vui_list_count(list); i++)
            if (strcmp(vui_list_item(list, i), "lost.txt") == 0)
                vui_list_select(list, i), restore_selected();
        snprintf(want, sizeof(want), "%s/lost.txt", home);
        ok = ok && access(want, F_OK) == 0;
        printf(ok ? "files-selftest: ok\n" : "files-selftest: good %d bad %d places %d\n", good, bad, nplaces);
        return !ok;
    }
    return vui_run(win);
}
