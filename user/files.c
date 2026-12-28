// File manager (M28f): the folder's entries as rows or (Grid, M37f) as tiles; a double click or Enter opens a folder,
// anything else in the program its extension is associated with (M32b, /usr/share/associations; edit by default).
// `files FOLDER` starts there. In /usr/share/apps (the place Applications) it shows the programs, the bundles too, to open
// or to drag to the dock; a bundle dropped there is installed for the user, in ~/Applications.
// Click, Ctrl or Shift and click, or Shift and the arrows select; what is selected can be cut, copied, pasted, renamed,
// moved to the trash, or dragged into a folder, a place or another window. Copies are made by a child process (cp and mv),
// so the window goes on; a name that is taken gets a number, so nothing is ever replaced.
// M37f: places on the left (home, its usual folders, the trash, the whole disk). Thumbnails come from /bin/thumb, a
// child process under a system call filter, so a bad image only loses its own thumbnail. files --selftest DIR (make test).
// shortcut: a thumbnail is made while the grid is drawn, one child at a time, and kept while the file stays the same
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <velos/vui.h>
#include "apps.h"
#include "trash.h"

#define THUMB 64
struct entry { char *name; bool dir, sel, tried; long long size; time_t mtime; uint32_t *px; int w, h; struct app *app; }; // app: a program, in APPS
static struct entry *ents;
static int nents, cur, anchor, top_row; // cur: where the keys are; anchor: where a range starts
static vui_window *files_win;
static vui_widget *view, *path_label, *status, *places;
static char cwd[PATH_MAX];
static struct timespec cwd_changed;
static bool as_grid, hidden_too;
static int jobs; // copies going on

#define APPS "/usr/share/apps"
static bool in_apps(void) { return strcmp(cwd, APPS) == 0; }

// ---- the folder's entries ----

static bool is_image(const char *name)
{
    return strcmp(vui_association(name), "view") == 0;
}

// the picture made small, on the grid's background; false if it failed (or crashed: its own problem)
static bool make_thumb(struct entry *t)
{
    t->px = vui_thumbnail(t->name, THUMB, &t->w, &t->h);
    for (int i = 0; t->px && i < t->w * t->h; i++)
    {
        uint32_t s = t->px[i], a = s >> 24, out = 0;
        for (int k = 0; k < 24; k += 8)
            out |= (((s >> k & 255) * a + (vui_theme.field >> k & 255) * (255 - a) + 127) / 255) << k;
        t->px[i] = out;
    }
    return t->px != NULL;
}

static int entry_order(const void *a, const void *b) // folders first
{
    const struct entry *x = a, *y = b;
    int r = y->dir - x->dir;
    r = r ? r : strcasecmp(x->name, y->name);
    return r ? r : strcmp(x->name, y->name);
}

static int selected(void) // how many
{
    int n = 0;
    for (int i = 0; i < nents; i++)
        n += ents[i].sel;
    return n;
}

static int only(void) // the one that is selected, or -1
{
    for (int i = 0; i < nents; i++)
        if (ents[i].sel)
            return selected() == 1 ? i : -1;
    return -1;
}

static void show_status(void)
{
    char text[64];
    int n = selected();
    if (jobs > 0)
        snprintf(text, sizeof(text), "%s", _("Copying…"));
    else
        snprintf(text, sizeof(text), n ? vui_trn("%d item selected", "%d items selected", n) : vui_trn("%d item", "%d items", nents), n ? n : nents);
    vui_label_set_text(status, text);
}

static void select_only(int i)
{
    for (int k = 0; k < nents; k++)
        ents[k].sel = k == i;
    if (i >= 0)
        cur = anchor = i;
}

static void read_folder(bool same) // same: this folder again, what was selected stays so
{
    struct entry *old = ents;
    int nold = nents, cap = 0;
    char *at = same && cur < nents ? strdup(ents[cur].name) : NULL;
    struct stat st;
    ents = NULL;
    nents = cur = anchor = 0;
    top_row = same ? top_row : 0;
    if (getcwd(cwd, sizeof(cwd)) == NULL)
        strcpy(cwd, "/");
    vui_label_set_text(path_label, cwd);
    if (stat(".", &st) == 0)
        cwd_changed = st.st_mtim;
    if (in_apps())
    {
        load_apps();
        if ((ents = calloc(MAX_APPS, sizeof(*ents))) == NULL)
            abort();
        for (; nents < napps; nents++)
            ents[nents] = (struct entry){ .name = strdup(_(apps[nents].name)), .app = &apps[nents] };
    }
    DIR *dir = in_apps() ? NULL : opendir(".");
    for (struct dirent *d; dir && (d = readdir(dir)) != NULL;)
    {
        if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0 || (d->d_name[0] == '.' && !hidden_too))
            continue;
        if (nents == cap && (ents = realloc(ents, (cap = cap ? cap * 2 : 64) * sizeof(*ents))) == NULL)
            abort();
        struct entry *e = &ents[nents++];
        *e = (struct entry){ .name = strdup(d->d_name) };
        if (stat(d->d_name, &st) == 0 || lstat(d->d_name, &st) == 0)
            e->dir = S_ISDIR(st.st_mode), e->size = st.st_size, e->mtime = st.st_mtime;
    }
    if (dir)
        closedir(dir);
    if (nents)
        qsort(ents, nents, sizeof(*ents), entry_order);
    for (int i = 0; same && i < nents; i++)
    {
        struct entry *o = nold ? bsearch(&ents[i], old, nold, sizeof(*old), entry_order) : NULL;
        if (at && strcmp(ents[i].name, at) == 0)
            cur = anchor = i;
        if (o == NULL)
            continue;
        ents[i].sel = o->sel;
        if (o->mtime == ents[i].mtime && o->size == ents[i].size)
            ents[i].px = o->px, ents[i].w = o->w, ents[i].h = o->h, ents[i].tried = o->tried, o->px = NULL;
    }
    for (int i = 0; i < nold; i++)
        free(old[i].px), free(old[i].name);
    free(old);
    free(at);
    show_status();
    vui_changed(view);
    vui_invalidate(view);
}

static void show(void) { read_folder(false); }
static void again(void) { read_folder(true); }

static void look_again(vui_window *win, void *ctx) // another program may have changed the folder
{
    struct stat st;
    (void)win, (void)ctx;
    if (stat(".", &st) == 0 && (st.st_mtim.tv_sec != cwd_changed.tv_sec || st.st_mtim.tv_nsec != cwd_changed.tv_nsec))
        again();
}

static void select_name(const char *name)
{
    for (int i = 0; i < nents; i++)
        if (strcmp(ents[i].name, name) == 0)
            select_only(i);
    show_status();
    vui_changed(view);
    vui_invalidate(view);
}

static void on_up(vui_widget *w, void *ctx) // the folder it came from is the selected one
{
    (void)w, (void)ctx;
    char from[PATH_MAX];
    const char *slash = strrchr(cwd, '/');
    snprintf(from, sizeof(from), "%s", slash ? slash + 1 : "");
    if (chdir("..") == 0)
        show(), select_name(from);
}

static void full_path(char *out, size_t size, const char *name)
{
    snprintf(out, size, "%s/%s", strcmp(cwd, "/") == 0 ? "" : cwd, name);
}

static void open_entry(int i)
{
    char path[PATH_MAX * 2 + 2];
    if (ents[i].app)
    {
        wm_spawn(ents[i].app->exec);
        return;
    }
    if (ents[i].dir)
    {
        if (chdir(ents[i].name) == 0)
            show();
        else
            vui_message_box(_("Files"), strerror(errno));
        return;
    }
    full_path(path, sizeof(path), ents[i].name);
    vui_open_file(path);
}

// ---- copying and moving ----

static void report(const char *name, const char *why) // to the window, through the child's stderr
{
    fprintf(stderr, "%s: %s\n", name, why);
}

static int run_tool(const char *tool, const char *option, const char *from, const char *to)
{
    int st = 1;
    pid_t pid = fork();
    if (pid == 0)
    {
        execl(tool, tool, option, "--", from, to, (char *)NULL);
        report(tool, strerror(errno));
        _exit(127);
    }
    return pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// dest/NAME, or with a number if that is taken: "a.txt" becomes "a (2).txt"
static bool free_name(char *out, size_t size, const char *dest, const char *name, bool dir)
{
    struct stat st;
    const char *dot = dir ? NULL : strrchr(name, '.');
    int stem = dot && dot != name ? (int)(dot - name) : (int)strlen(name);
    if (snprintf(out, size, "%s/%s", dest, name) >= (int)size)
        return false;
    for (int n = 2; lstat(out, &st) == 0; n++)
        if (n > 9999 || snprintf(out, size, "%s/%.*s (%d)%s", dest, stem, name, n, name + stem) >= (int)size)
            return false;
    return true;
}

// the paths, a line each, into the folder dest; what fails is reported. How many failed
static int transfer(bool move, const char *paths, const char *dest)
{
    int failed = 0;
    char real_dest[PATH_MAX];
    if (realpath(dest, real_dest) == NULL)
        return report(dest, strerror(errno)), 1;
    for (const char *p = paths, *end; *p; p = *end ? end + 1 : end)
    {
        char from[PATH_MAX], to[PATH_MAX], real[PATH_MAX];
        struct stat st;
        end = strchrnul(p, '\n');
        if (end == p || snprintf(from, sizeof(from), "%.*s", (int)(end - p), p) >= (int)sizeof(from))
            continue;
        const char *name = strrchr(from, '/');
        name = name ? name + 1 : from;
        if (lstat(from, &st) < 0)
        {
            report(name, strerror(errno)), failed++;
            continue;
        }
        size_t n = S_ISDIR(st.st_mode) && realpath(from, real) ? strlen(real) : 0;
        if (n && strncmp(real_dest, real, n) == 0 && (real_dest[n] == '/' || real_dest[n] == '\0'))
        {
            report(name, _("a folder can't go into itself")), failed++;
            continue;
        }
        if (!free_name(to, sizeof(to), real_dest, name, S_ISDIR(st.st_mode)))
            report(name, strerror(ENAMETOOLONG)), failed++;
        else if (!move)
        {
            if (run_tool("/usr/bin/cp", "-a", from, to) != 0)
                failed++, trash_remove_tree(to); // no half copies
        }
        else if (rename(from, to) < 0 && (errno != EXDEV ? report(name, strerror(errno)), true : run_tool("/usr/bin/mv", "-n", from, to) != 0))
            failed++;
    }
    return failed;
}

struct job { int fd; pid_t pid; size_t len; char said[600]; };

static void job_said(vui_window *win, int fd, void *ctx) // its errors, then its end
{
    struct job *j = ctx;
    char buf[256];
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0 && (errno == EINTR || errno == EAGAIN))
        return;
    if (n > 0)
    {
        size_t k = (size_t)n < sizeof(j->said) - 1 - j->len ? (size_t)n : sizeof(j->said) - 1 - j->len;
        memcpy(j->said + j->len, buf, k);
        j->len += k;
        return;
    }
    vui_unwatch_fd(win, fd);
    close(fd);
    waitpid(j->pid, NULL, 0);
    jobs--;
    if (j->len)
        vui_message_box(_("Files"), j->said);
    free(j);
    again();
}

static void start_transfer(bool move, const char *paths, const char *dest)
{
    int p[2];
    struct job *j = calloc(1, sizeof(*j));
    if (j == NULL || pipe2(p, O_CLOEXEC) < 0)
    {
        free(j);
        vui_message_box(_("Files"), strerror(errno));
        return;
    }
    j->fd = p[0];
    if (vui_watch_fd(files_win, p[0], job_said, j) < 0 || (j->pid = fork()) < 0)
    {
        vui_unwatch_fd(files_win, p[0]);
        close(p[0]), close(p[1]);
        free(j);
        vui_message_box(_("Files"), _("Too much is being copied already. Try again when some of it is done."));
        return;
    }
    if (j->pid == 0)
    {
        dup2(p[1], 2);
        for (int fd = 3; fd < 256; fd++) // the window's too: it can close while this goes on
            close(fd);
        signal(SIGPIPE, SIG_IGN);
        _exit(transfer(move, paths, dest) != 0);
    }
    close(p[1]);
    jobs++;
    show_status();
}

// the selected entries' full paths, a line each; a program's is "app:" and its file, which only the dock takes
static char *selected_paths(void)
{
    size_t len = 0, room = 1;
    for (int i = 0; i < nents; i++)
        room += ents[i].sel ? ents[i].app ? strlen(ents[i].app->file) + 5 : strlen(cwd) + strlen(ents[i].name) + 2 : 0;
    char *out = calloc(1, room);
    for (int i = 0; out && i < nents; i++)
        if (ents[i].sel && ents[i].app)
            len += snprintf(out + len, room - len, "app:%s\n", ents[i].app->file);
        else if (ents[i].sel)
            len += snprintf(out + len, room - len, "%s/%s\n", strcmp(cwd, "/") == 0 ? "" : cwd, ents[i].name);
    if (out == NULL)
        abort();
    return out;
}

#define FILES_MIME "x-vel/files" // "cut" or "copy" and the paths, a line each

static void clip(bool cut)
{
    char *paths = selected_paths(), *data = malloc(strlen(paths) + 8);
    if (paths[0] && data)
        vui_clipboard_set_data(FILES_MIME, data, sprintf(data, "%s\n%s", cut ? "cut" : "copy", paths));
    free(paths);
    free(data);
}

static void paste(void)
{
    size_t len;
    char *data = vui_clipboard_get_data(FILES_MIME, &len), *paths = data ? strchr(data, '\n') : NULL;
    if (paths && paths[1])
    {
        bool cut = strncmp(data, "cut\n", 4) == 0;
        start_transfer(cut, paths + 1, cwd);
        if (cut)
            vui_clipboard_set_data(FILES_MIME, "", 0); // they are there once
    }
    free(data);
}

// ---- names: Rename and New folder ----
static char old_name[NAME_MAX + 1]; // "": a new folder
static vui_widget *name_box;

static void name_given(vui_widget *w, void *ctx)
{
    (void)w;
    char name[NAME_MAX + 1];
    struct stat st;
    snprintf(name, sizeof(name), "%s", vui_textbox_text(name_box));
    vui_quit(ctx);
    if (strcmp(name, old_name) == 0)
        return;
    if (name[0] == '\0' || strchr(name, '/') || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        vui_message_box(_("Files"), _("That can't be a name."));
    else if (lstat(name, &st) == 0)
        vui_message_box(_("Files"), _("There is something with that name already."));
    else if (old_name[0] ? rename(old_name, name) < 0 : mkdir(name, 0777) < 0)
        vui_message_box(_("Files"), strerror(errno));
    again();
    select_name(name);
}

static void press(vui_window *win, int key, int ch, bool ctrl) // a key, as wm sends it
{
    struct wm_event mod = { .type = WM_KEY, .a = 29, .b = 1, .c = 1 }, e = { .type = WM_KEY, .a = key, .b = 1, .c = 1, .text = { (char)ch } };
    if (ctrl)
        vui_handle_event(win, &mod);
    vui_handle_event(win, &e);
    e.b = mod.b = 0;
    vui_handle_event(win, &e);
    if (ctrl)
        vui_handle_event(win, &mod);
}

static void ask_name(const char *title, const char *old, const char *suggested)
{
    snprintf(old_name, sizeof(old_name), "%s", old);
    vui_window *win = vui_window_new(title, 0, 0);
    if (win == NULL)
        return;
    name_box = vui_textbox(vui_root(win), 36);
    vui_textbox_set_text(name_box, suggested);
    vui_textbox_on_enter(name_box, name_given, win);
    vui_button_set_default(vui_button(vui_root(win), _("OK"), name_given, win));
    vui_focus(name_box);
    press(win, 30, 'a', true); // all of it is selected: typing replaces it
}

static void new_folder(void)
{
    char path[PATH_MAX];
    if (free_name(path, sizeof(path), ".", _("New folder"), true))
        ask_name(_("New folder"), "", path + 2);
}

static void delete_selected(void *ctx)
{
    (void)ctx;
    int bad = 0;
    for (int i = 0; i < nents; i++)
        bad += ents[i].sel && trash_remove_tree(ents[i].name) < 0;
    again();
    if (bad)
        vui_message_box(_("Files"), _("Some of it could not be deleted."));
}

static void to_trash(void)
{
    char dir[PATH_MAX];
    if (selected() == 0)
        return;
    bool in_trash = trash_dir(dir, sizeof(dir)) == 0 && strcmp(cwd, dir) == 0, bad = false;
    for (int i = 0; !in_trash && i < nents; i++)
        if (ents[i].sel && trash_move(ents[i].name) < 0)
            bad = true;
        else
            ents[i].sel = false;
    again();
    if (in_trash || bad) // what is on another disk can't go there
        vui_confirm(_("Files"), in_trash ? _("Delete the selected items for good?") : _("The items still selected can't go to the trash. Delete them for good?"), delete_selected, NULL);
}

// ---- the view: rows, or tiles of the thumbnail or the first letters with the name under it (M37f) ----
#define TILE_W 104
#define TILE_H 100
#define ROW_H 20

static int cols(void) { return as_grid && view->w / TILE_W > 0 ? view->w / TILE_W : 1; }
static int cell_h(void) { return as_grid ? TILE_H : ROW_H; }
static int rows_shown(void) { return (view->h - 2) / cell_h() > 0 ? (view->h - 2) / cell_h() : 1; }
static int rows_all(void) { return (nents + cols() - 1) / cols(); }

static void view_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    *pw = 4 * TILE_W + 8;
    *ph = 4 * TILE_H + 2;
}

static void view_layout(vui_widget *w)
{
    (void)w;
    int most = rows_all() - rows_shown();
    top_row = top_row > most ? most : top_row;
    top_row = top_row < 0 ? 0 : top_row;
}

static void show_cur(void)
{
    int row = cur / cols();
    top_row = row < top_row ? row : row >= top_row + rows_shown() ? row - rows_shown() + 1 : top_row;
}

static int entry_at(int x, int y) // -1: none
{
    if (x < view->x || y <= view->y || x >= view->x + view->w || y >= view->y + 1 + rows_shown() * cell_h())
        return -1;
    int c = as_grid ? (x - view->x) / TILE_W : 0, i = (top_row + (y - view->y - 1) / cell_h()) * cols() + c;
    return c < cols() && i < nents ? i : -1;
}

static void size_text(long long n, char *out, size_t size)
{
    static const char *const units[] = { "B", "KB", "MB", "GB", "TB" };
    int u = 0;
    double v = n;
    for (; v >= 1024 && u < 4; u++)
        v /= 1024;
    snprintf(out, size, u ? "%.1f %s" : "%.0f %s", v, units[u]);
    vui_decimal(out);
}

static void draw_row(vui_window *win, struct entry *t, int x, int y, int w)
{
    uint32_t colour = t->sel ? vui_theme.strong : vui_theme.field_fg;
    char text[40];
    bool rtl = vui_rtl();
    int right = 0;
    if (w > 420 && t->mtime)
    {
        struct tm tm;
        strftime(text, sizeof(text), "%Y-%m-%d %H:%M", localtime_r(&t->mtime, &tm));
        right += 116;
        vui_text(win, rtl ? x + right - vui_text_width(text) : x + w - right, y + 2, text, vui_theme.disabled);
        right += 12;
    }
    if (w > 260)
    {
        if (!t->dir && !t->app)
        {
            size_text(t->size, text, sizeof(text));
            vui_text(win, rtl ? x + right : x + w - right - vui_text_width(text), y + 2, text, vui_theme.disabled);
        }
        right += 76;
    }
    if ((t->dir || t->app) && !vui_icon(win, t->app ? t->app->file : "files", rtl ? x + w - 20 : x + 6, y + 3, 14, vui_theme.icon))
        vui_icon(win, "app", rtl ? x + w - 20 : x + 6, y + 3, 14, vui_theme.icon);
    int room = w - right - 34, wide = vui_text_width(t->name);
    vui_text_fit(win, VUI_NORMAL, rtl ? x + w - 28 - (wide < room ? wide : room) : x + 28, y + 2, t->name, room, colour);
}

static void draw_tile(vui_window *win, struct entry *t, int x, int y)
{
    if (!t->tried && !t->dir && !t->app && is_image(t->name))
    {
        t->tried = true;
        make_thumb(t);
    }
    if (t->px)
        vui_blit(win, x + (TILE_W - t->w) / 2, y + 6 + (THUMB - t->h) / 2, t->px, t->w, t->h);
    else
    {
        vui_fill_round(win, x + (TILE_W - 48) / 2, y + 14, 48, 48, 8, t->dir ? vui_theme.accent : vui_theme.button);
        char ext[8] = "";
        const char *dot = strrchr(t->name, '.');
        snprintf(ext, sizeof(ext), "%.4s", dot && dot[1] ? dot + 1 : "file");
        if (t->app && !vui_icon(win, t->app->file, x + (TILE_W - 28) / 2, y + 24, 28, vui_theme.icon))
            vui_icon(win, "app", x + (TILE_W - 28) / 2, y + 24, 28, vui_theme.icon);
        if (!t->dir && !t->app)
            vui_text(win, x + (TILE_W - vui_text_width(ext)) / 2, y + 30, ext, vui_theme.fg);
    }
    int wide = vui_text_width(t->name);
    wide = wide < TILE_W - 8 ? wide : TILE_W - 8;
    vui_text_fit(win, VUI_NORMAL, x + (TILE_W - wide) / 2, y + 6 + THUMB + 8, t->name, TILE_W - 8, vui_theme.fg);
}

static void view_draw(vui_widget *w)
{
    int bar = rows_all() > rows_shown() ? 6 : 0, n = cols(), ch = cell_h();
    vui_fill(w->win, w->x, w->y, w->w, w->h, vui_theme.field);
    vui_frame(w->win, w->x, w->y, w->w, w->h, vui_has_focus(w) ? vui_theme.accent : vui_theme.border);
    for (int i = top_row * n; i < nents && i < (top_row + rows_shown()) * n; i++)
    {
        int cw = as_grid ? TILE_W : w->w - 2 - bar;
        int x = w->x + 1 + i % n * cw, y = w->y + 1 + (i / n - top_row) * ch;
        if (ents[i].sel)
            vui_fill_round(w->win, x + 1, y, cw - 2, ch, 6, vui_theme.button_hot);
        if (i == cur && vui_has_focus(w) && !ents[i].sel)
            vui_frame(w->win, x + 1, y, cw - 2, ch, vui_theme.border);
        if (as_grid)
            draw_tile(w->win, &ents[i], x, y);
        else
            draw_row(w->win, &ents[i], x, y, cw);
    }
    if (bar)
    {
        int track = w->h - 2, thumb = track * rows_shown() / rows_all();
        thumb = thumb < 12 ? 12 : thumb;
        vui_fill(w->win, w->x + w->w - 1 - bar, w->y + 1 + (track - thumb) * top_row / (rows_all() - rows_shown()), bar, thumb, vui_theme.border);
    }
}

static void move_to(int i, int mods) // the keys: Shift selects from the anchor to there
{
    if (nents == 0)
        return;
    i = i < 0 ? 0 : i >= nents ? nents - 1 : i;
    if (mods & VUI_SHIFT)
    {
        cur = i;
        for (int k = 0; k < nents; k++)
            ents[k].sel = k >= (cur < anchor ? cur : anchor) && k <= (cur < anchor ? anchor : cur);
    }
    else
        select_only(i);
    show_cur();
    vui_say(ents[i].name, strlen(ents[i].name));
    show_status();
    vui_invalidate(view);
}

static void drag_selected(void) // the paths are the payload (the editor opens a dropped file)
{
    char *paths = selected_paths(), label[48];
    size_t n = strlen(paths);
    if (n > 0)
        paths[--n] = '\0';
    int i = only();
    if (i >= 0)
        snprintf(label, sizeof(label), "%.40s", ents[i].name);
    else
        snprintf(label, sizeof(label), vui_trn("%d item", "%d items", selected()), selected());
    if (n > 4000) // vui_drag_start's payload is short
        vui_message_box(_("Files"), _("Those are too many to drag. Copy and paste them instead."));
    else if (n > 0)
        vui_drag_start(files_win, label, paths);
    free(paths);
}

static void on_actions(vui_widget *w, void *ctx);
static void on_action(int item, void *ctx);
enum { ACT_OPEN, ACT_CUT, ACT_COPY, ACT_PASTE, ACT_RENAME, ACT_NEW, ACT_TRASH, ACT_EMPTY, ACT_SHOW_TRASH, ACT_RESTORE, ACT_BACKUPS, ACT_PUT_BACK, ACT_HIDDEN };

static int view_key(const struct vui_event *e)
{
    int page = rows_shown() * cols(), ch = e->ch >= 'A' && e->ch <= 'Z' ? e->ch + 32 : e->ch;
    if (e->mods & VUI_CTRL)
    {
        int act = ch == 'x' ? ACT_CUT : ch == 'c' ? ACT_COPY : ch == 'v' ? ACT_PASTE : ch == 'h' ? ACT_HIDDEN : ch == 'n' && e->mods & VUI_SHIFT ? ACT_NEW : -1;
        if (ch == 'a')
        {
            for (int i = 0; i < nents; i++)
                ents[i].sel = true;
            show_status();
            vui_invalidate(view);
        }
        else if (act >= 0)
            on_action(act, NULL);
        return ch == 'a' || act >= 0;
    }
    if (e->mods & VUI_ALT)
        return 0;
    switch (e->key)
    {
    case VUI_KEY_LEFT:      move_to(cur - (as_grid ? 1 : 0), e->mods); return 1;
    case VUI_KEY_RIGHT:     move_to(cur + (as_grid ? 1 : 0), e->mods); return 1;
    case VUI_KEY_UP:        move_to(cur - cols() < 0 ? cur : cur - cols(), e->mods); return 1;
    case VUI_KEY_DOWN:      move_to(selected() || e->mods & VUI_SHIFT ? cur + cols() : cur, e->mods); return 1;
    case VUI_KEY_HOME:      move_to(0, e->mods); return 1;
    case VUI_KEY_END:       move_to(nents - 1, e->mods); return 1;
    case 104:               move_to(cur - page, e->mods); return 1; // page up
    case 109:               move_to(cur + page, e->mods); return 1; // page down
    case VUI_KEY_BACKSPACE: on_up(NULL, NULL); return 1;
    case VUI_KEY_ENTER:     on_action(ACT_OPEN, NULL); return 1;
    case VUI_KEY_DELETE:    on_action(ACT_TRASH, NULL); return 1;
    case 60:                on_action(ACT_RENAME, NULL); return 1; // F2
    case 63:                again(); return 1;                     // F5
    }
    for (int k = 1; ch > 32 && ch < 127 && k <= nents; k++) // a letter: the next name that starts with it
    {
        int c = (unsigned char)ents[(cur + k) % nents].name[0];
        if ((c >= 'A' && c <= 'Z' ? c + 32 : c) == ch)
            return move_to((cur + k) % nents, 0), 1;
    }
    return 0;
}

static int view_event(vui_widget *w, const struct vui_event *e)
{
    static int down = -1, down_x, down_y; // the entry pressed
    static bool lone;                     // released without a drag, it is the only one selected
    if (e->type == VUI_KEY)
        return view_key(e);
    if (e->type == VUI_SCROLL)
    {
        int was = top_row;
        top_row -= e->delta * (as_grid ? 1 : 3);
        view_layout(w);
        vui_glide(w, w->x + 1, w->y + 1, w->w - 8, rows_shown() * cell_h(), (top_row - was) * cell_h());
        vui_invalidate(w);
        return 1;
    }
    if (e->type == VUI_POINTER_DOWN && e->button <= 1)
    {
        int i = entry_at(e->x, e->y);
        vui_focus(w);
        down = e->button == 0 ? i : -1, down_x = e->x, down_y = e->y;
        lone = false;
        if (e->button == 0 && i >= 0 && e->clicks == 2)
        {
            down = -1;
            open_entry(i);
            return 1;
        }
        if (i >= 0 && e->button == 0 && e->mods & VUI_CTRL)
            ents[i].sel = !ents[i].sel, cur = anchor = i;
        else if (i >= 0 && e->button == 0 && e->mods & VUI_SHIFT)
            move_to(i, VUI_SHIFT);
        else if (i < 0 || !ents[i].sel)
            select_only(i);
        else
            lone = e->button == 0;
        show_status();
        vui_invalidate(w);
        if (e->button == 1)
            on_actions(w, NULL);
        return 1;
    }
    if (e->type == VUI_POINTER_UP)
    {
        if (lone && down >= 0 && down < nents)
            select_only(down), show_status(), vui_invalidate(w);
        down = -1;
        return 1;
    }
    if (e->type == VUI_POINTER_MOVE && down >= 0 && (abs(e->x - down_x) >= 6 || abs(e->y - down_y) >= 6))
    {
        down = -1;
        drag_selected();
        return 1;
    }
    return 0;
}

static const struct vui_ops view_ops = { view_measure, view_layout, view_draw, view_event, NULL };

static void on_view(vui_widget *w, void *ctx) // List or Grid
{
    (void)ctx;
    as_grid = !as_grid;
    vui_button_set_text(w, as_grid ? _("List") : _("Grid"));
    show_cur();
    view_layout(view);
    vui_focus(view);
    vui_invalidate(view);
}

// ---- places (M37f) ----
static char place_path[9][PATH_MAX];
static int nplaces;

static void add_place(const char *label, const char *path)
{
    struct stat st;
    if (nplaces < 9 && stat(path, &st) == 0 && S_ISDIR(st.st_mode))
    {
        snprintf(place_path[nplaces++], PATH_MAX, "%s", path);
        vui_list_add(places, label);
        vui_list_icon(places, nplaces - 1, "files");
    }
}

static void on_place(vui_widget *w, void *ctx)
{
    (void)ctx;
    int i = vui_list_selected(w);
    if (i >= 0 && chdir(place_path[i]) == 0)
        show();
}

#define PLACE_H 26 // vui_list_sidebar's rows

// bundles (M54a) dropped on Applications go to the user's own; one that is there already stays as it is
static void install_apps(const char *paths)
{
    char dir[PATH_MAX], app[PATH_MAX], path[PATH_MAX * 2], text[PATH_MAX + 80];
    struct stat from = { 0 }, to;
    snprintf(dir, sizeof(dir), "%s/Applications", getenv("HOME") ? getenv("HOME") : "");
    mkdir(dir, 0755);
    if (stat(dir, &to) < 0)
    {
        vui_message_box(_("Applications"), strerror(errno));
        return;
    }
    for (const char *p = paths, *end; *p; p = *end ? end + 1 : end)
    {
        end = strchrnul(p, '\n');
        snprintf(app, sizeof(app), "%.*s", (int)(end - p), p);
        const char *name = strrchr(app, '/') ? strrchr(app, '/') + 1 : app;
        size_t n = strlen(name);
        snprintf(path, sizeof(path), "%s/Info", app);
        if (n < 5 || strcmp(name + n - 4, ".app") != 0 || access(path, R_OK) != 0 || stat(app, &from) < 0)
        {
            snprintf(text, sizeof(text), _("%s is not an application."), name);
            vui_message_box(_("Applications"), text);
            return;
        }
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        struct stat st;
        if (lstat(path, &st) == 0 || strncmp(app, "/Applications/", 14) == 0)
        {
            snprintf(text, sizeof(text), _("%s is in Applications already."), name);
            vui_message_box(_("Applications"), text);
            return;
        }
    }
    start_transfer(from.st_dev == to.st_dev, paths, dir);
}

// something was dropped on the window: into the folder or place under the pointer, else into this folder. On the same disk
// it moves, from another it is copied
static void on_drop(vui_window *win, int x, int y, void *ctx)
{
    (void)win, (void)ctx;
    char dest[PATH_MAX * 2 + 2], trash[PATH_MAX];
    char *paths = vui_drop_payload();
    struct stat from, to;
    int i = entry_at(x, y), p = x >= places->x && x < places->x + places->w && y > places->y ? (y - places->y - 1) / PLACE_H : nplaces;
    snprintf(dest, sizeof(dest), "%s", p < nplaces ? place_path[p] : cwd);
    if (i >= 0 && ents[i].dir && !ents[i].sel)
        full_path(dest, sizeof(dest), ents[i].name);
    char first[PATH_MAX];
    snprintf(first, sizeof(first), "%.*s", (int)strcspn(paths, "\n"), paths);
    char *slash = strrchr(first, '/');
    bool here = slash && strlen(dest) == (size_t)(slash - first) && strncmp(dest, first, slash - first) == 0;
    if (first[0] == '/' && strcmp(dest, APPS) == 0)
        install_apps(paths);
    else if (first[0] != '/' || here || lstat(first, &from) < 0 || stat(dest, &to) < 0)
        ; // text, a program, or back where it was
    else if (trash_dir(trash, sizeof(trash)) == 0 && strcmp(dest, trash) == 0)
    {
        bool bad = false;
        for (char *q = strtok(paths, "\n"); q; q = strtok(NULL, "\n"))
            bad |= trash_move(q) < 0;
        again();
        if (bad)
            vui_message_box(_("Trash"), _("Cannot move that to the trash."));
    }
    else
        start_transfer(from.st_dev == to.st_dev, paths, dest);
    free(paths);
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
    int i = only();
    struct stat st;
    find_backups();
    if (i < 0 || !in_backup(back_snap, rel, sizeof(rel)))
    {
        vui_message_box(_("Backups"), _("Open the backups and select what should come back."));
        return;
    }
    snprintf(back_rel, sizeof(back_rel), "%s%s%s", rel, rel[0] ? "/" : "", ents[i].name);
    snprintf(path, sizeof(path), "%s/%s", getenv("HOME") ? getenv("HOME") : "", back_rel);
    if (lstat(path, &st) != 0)
        put_back(NULL);
    else if (S_ISDIR(st.st_mode))
        vui_message_box(_("Backups"), _("That folder is there; move it away first."));
    else
        vui_confirm(_("Backups"), _("Replace the file that is there now by the one from the backup?"), put_back, NULL);
}

// the Actions menu (M32b), also on a right click, and the keys
static void on_action(int item, void *ctx)
{
    (void)ctx;
    char dir[PATH_MAX];
    int i = only();
    if (in_apps() && item >= ACT_CUT && item <= ACT_TRASH)
    {
        vui_message_box(_("Applications"), _("Applications can be opened from here, or dragged to the dock."));
        return;
    }
    switch (item)
    {
    case ACT_OPEN:
        if (i >= 0)
            open_entry(i);
        break;
    case ACT_CUT: case ACT_COPY: clip(item == ACT_CUT); break;
    case ACT_PASTE: paste(); break;
    case ACT_RENAME:
        if (i >= 0)
            ask_name(_("Rename"), ents[i].name, ents[i].name);
        break;
    case ACT_NEW: new_folder(); break;
    case ACT_TRASH: to_trash(); break;
    case ACT_EMPTY: vui_confirm(_("Trash"), _("Delete everything in the trash for good?"), empty_trash, NULL); break;
    case ACT_SHOW_TRASH:
        if (trash_dir(dir, sizeof(dir)) == 0 && chdir(dir) == 0)
            show();
        break;
    case ACT_RESTORE: // the selected entry of the trash folder goes back
        if (i < 0 || trash_dir(dir, sizeof(dir)) < 0 || strcmp(cwd, dir) != 0 || trash_restore(ents[i].name) < 0)
            vui_message_box(_("Trash"), _("Open the trash, select an entry that was moved there, and make sure its old place is free."));
        again();
        break;
    case ACT_BACKUPS: show_backups(); break;
    case ACT_PUT_BACK: restore_selected(); break;
    case ACT_HIDDEN: hidden_too = !hidden_too, again(); break;
    }
}

static void on_actions(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    static const char *const items[] = { N_("Open") "\tEnter", ("-" N_("Cut") "\tCtrl X"), N_("Copy") "\tCtrl C", N_("Paste") "\tCtrl V",
                                         ("-" N_("Rename…") "\tF2"), N_("New folder…") "\tCtrl Shift N",
                                         ("-" N_("Move to the trash") "\tDelete"), N_("Empty the trash"), N_("Show the trash"), N_("Restore from the trash"),
                                         ("-" N_("Show the backups")), N_("Restore from the backup"), ("-" N_("Show or hide hidden files") "\tCtrl H") };
    vui_menu(_("Actions"), items, sizeof(items) / sizeof(items[0]), on_action, NULL);
}

// ---- files --selftest DIR: what make test checks ----

static void when_copied(vui_window *win, void *ctx)
{
    (void)ctx;
    if (jobs == 0)
        vui_quit(win);
}

static int test_copying(const char *home) // the keys, a real child, and the names it gives
{
    int bad = 0;
    struct stat st;
    if (vui_modal_window()) // "lost.txt is back"
        vui_window_close(vui_modal_window());
#define FCHECK(c) do { if (!(c)) { printf("files-selftest: %s (line %d)\n", #c, __LINE__); bad++; } } while (0)
    mkdir("a folder", 0755), mkdir("a folder/deep", 0755);
    close(creat("a folder/deep/one.txt", 0640));
    FILE *f = fopen("two words.txt", "w");
    if (f)
        fputs("words", f), fclose(f);
    again();
    select_name("a folder");
    FCHECK(only() >= 0 && ents[only()].dir && only() == 0);
    press(files_win, 46, 'c', true);
    select_name("two words.txt");
    press(files_win, 47, 'v', true); // the folder beside itself
    char bundle[PATH_MAX];
    snprintf(bundle, sizeof(bundle), "%s/A test.app", home);
    mkdir(bundle, 0755);
    f = fopen("A test.app/Info", "w");
    if (f)
        fputs("id=org.velos.test\nname=A test\nexec=bin/test\n", f), fclose(f);
    FCHECK(chdir(APPS) == 0);
    show();
    vui_drag_start(files_win, "", bundle);
    on_drop(files_win, -1, -1, NULL); // installed
    FCHECK(jobs == 2);
    vui_timer(files_win, 50, true, when_copied, NULL);
    vui_run(files_win);
    bool listed = false;
    for (int i = 0; i < nents; i++)
        listed |= strcmp(ents[i].name, "A test") == 0;
    FCHECK(listed);
    FCHECK(access(bundle, F_OK) != 0);
    FCHECK(chdir(home) == 0 && access("Applications/A test.app/Info", F_OK) == 0);
    show();
    mkdir(bundle, 0755), close(creat("A test.app/Info", 0644));
    FCHECK(chdir(APPS) == 0);
    show();
    const char *refused[] = { bundle, "/etc/passwd" }; // it is there, and no application
    for (int i = 0; i < 2; i++)
    {
        vui_drag_start(files_win, "", refused[i]);
        on_drop(files_win, -1, -1, NULL);
        FCHECK(jobs == 0 && vui_modal_window() != NULL);
        if (vui_modal_window())
            vui_window_close(vui_modal_window());
    }
    FCHECK(access(bundle, F_OK) == 0 && chdir(home) == 0);
    trash_remove_tree("A test.app"), trash_remove_tree("Applications");
    show();
    FCHECK(stat("a folder (2)/deep/one.txt", &st) == 0 && (st.st_mode & 0777) == 0640);
    char paths[PATH_MAX * 2 + 40], dest[PATH_MAX + 20];
    snprintf(paths, sizeof(paths), "%s/two words.txt", home);
    snprintf(dest, sizeof(dest), "%s/a folder", home);
    FCHECK(transfer(false, paths, home) == 0 && stat("two words (2).txt", &st) == 0 && st.st_size == 5);
    FCHECK(transfer(true, paths, dest) == 0 && access("two words.txt", F_OK) != 0 && access("a folder/two words.txt", F_OK) == 0);
    snprintf(paths, sizeof(paths), "%s/a folder\n%s/two words (2).txt", home, home); // the first can't, the second still does
    snprintf(dest, sizeof(dest), "%s/a folder/deep", home);
    int err = dup(2), null = open("/dev/null", O_WRONLY);
    dup2(null, 2);
    FCHECK(transfer(true, paths, dest) == 1 && access("a folder/deep/two words (2).txt", F_OK) == 0 && access("a folder/deep/one.txt", F_OK) == 0);
    dup2(err, 2);
    close(err), close(null);
    again();
    press(files_win, 30, 'a', true);
    FCHECK(selected() == nents && nents > 3 && only() == -1);
    move_to(1, 0), move_to(3, VUI_SHIFT);
    FCHECK(selected() == 3 && !ents[0].sel);
    int before = nents;
    press(files_win, 35, 'h', true);
    FCHECK(nents > before); // .config
    press(files_win, 35, 'h', true);
    snprintf(paths, sizeof(paths), "%s/a folder/two words.txt", home); // opened by the editor, spaces and all
    vui_open_file(paths);
    bool opened = false;
    for (int t = 0; t < 100 && !opened; t++, usleep(50000))
    {
        DIR *d = opendir("/proc");
        for (struct dirent *e; d && (e = readdir(d)) != NULL && !opened;)
        {
            char p[300], line[64] = "";
            snprintf(p, sizeof(p), "/proc/%s/status", e->d_name);
            FILE *c = atoi(e->d_name) > 0 ? fopen(p, "r") : NULL;
            bool edit = c && fgets(line, sizeof(line), c) && strcmp(line, "Name:\tedit\n") == 0;
            if (c)
                fclose(c);
            if (edit)
                opened = kill(atoi(e->d_name), SIGTERM) == 0;
        }
        if (d)
            closedir(d);
    }
    FCHECK(opened);
    FCHECK(chdir(APPS) == 0);
    show();
    bool all = nents == napps && nents > 3;
    for (int i = 0; i < nents; i++)
        if (ents[i].app && strcmp(ents[i].app->file, "calc") == 0)
            select_only(i);
    char *payload = selected_paths();
    FCHECK(all && strcmp(payload, "app:calc\n") == 0);
    free(payload);
    on_action(ACT_TRASH, NULL);
    FCHECK(vui_modal_window() != NULL && access(APPS "/calc", F_OK) == 0);
    if (vui_modal_window())
        vui_window_close(vui_modal_window());
    FCHECK(chdir(home) == 0);
    show();
    trash_remove_tree("a folder"), trash_remove_tree("a folder (2)");
    again();
    return bad;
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
    vui_button(bar, _("Grid"), on_view, NULL);
    path_label = vui_label(bar, "");
    vui_widget *body = vui_hbox(root);
    vui_box_set(body, 0, 6);
    vui_expand(body);
    places = vui_list(body, 14, on_place, NULL);
    vui_list_sidebar(places);
    char trash[PATH_MAX], sub[PATH_MAX];
    if (home)
    {
        add_place(_("Home"), home);
        static const char *const usual[] = { N_("Desktop"), N_("Documents"), N_("Downloads"), N_("Pictures"), N_("Music") };
        for (int i = 0; i < 5; i++)
            if (snprintf(sub, sizeof(sub), "%s/%s", home, usual[i]) < (int)sizeof(sub))
                add_place(usual[i], sub);
    }
    add_place(_("Applications"), APPS);
    if (trash_dir(trash, sizeof(trash)) == 0)
        add_place(_("Trash"), trash);
    add_place(_("Computer"), "/");
    view = calloc(1, sizeof(vui_widget));
    vui_widget_init(view, body, &view_ops);
    view->flags |= VUI_FOCUSABLE | VUI_EXPAND;
    vui_name(view, _("Files"));
    status = vui_label(root, "");
    files_win = win;
    vui_on_drop(win, on_drop, NULL);
    show();
    vui_focus(view);
    vui_timer(win, 1000, true, look_again, NULL);
    if (test) // make test: DIR holds good.png and bad.png (not an image): one thumbnail, and the places
    {
        int good = -1, bad = -1;
        for (int i = 0; i < nents; i++)
        {
            if (strcmp(ents[i].name, "good.png") == 0)
                good = i;
            if (strcmp(ents[i].name, "bad.png") == 0)
                bad = i;
        }
        bool ok = good >= 0 && bad >= 0 && make_thumb(&ents[good]) && ents[good].w > 0 && ents[good].w <= THUMB
                  && !make_thumb(&ents[bad]) && nplaces >= 2 && strcmp(vui_list_item(places, nplaces - 1), _("Computer")) == 0;
        bool japanese = false; // M39a: a file with a Japanese name shows (its tile, its glyphs)
        for (int i = 0; i < nents; i++)
            japanese |= strcmp(ents[i].name, "\u65e5\u672c\u8a9e.txt") == 0 && vui_text_covered(ents[i].name);
        ok = ok && japanese;
        // M53d: this folder in its backup, and a file from there back (DIR/.config/vsvc/backup says where they are)
        char want[PATH_MAX];
        setenv("HOME", home, 1);
        show_backups();
        snprintf(want, sizeof(want), "%s/2027-01-15-080000", backup_dest);
        ok = ok && backup_dest[0] && strcmp(cwd, want) == 0;
        select_name("lost.txt");
        restore_selected();
        snprintf(want, sizeof(want), "%s/lost.txt", home);
        ok = ok && access(want, F_OK) == 0 && chdir(home) == 0;
        show();
        ok = test_copying(getenv("HOME")) == 0 && ok; // not cwd, which changes
        printf(ok ? "files-selftest: ok\n" : "files-selftest: good %d bad %d places %d\n", good, bad, nplaces);
        return !ok;
    }
    return vui_run(win);
}
