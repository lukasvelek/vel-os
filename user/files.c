// File manager (M28f): the folder's entries as rows or (Grid, M37f) as tiles; a double click or Enter opens a folder,
// anything else in the program its extension is associated with (M32b, /usr/share/associations; edit by default).
// `files FOLDER` starts there. In /usr/share/apps (the place Applications) it shows the programs, the bundles too, to open
// or to drag to the dock; a bundle dropped there is installed for the user, in ~/Applications.
// Click, Ctrl or Shift and click, or Shift and the arrows select; what is selected can be cut, copied, pasted, renamed,
// moved to the trash, or dragged into a folder, a place or another window. Copies are made by a child process (cp and mv),
// so the window goes on; a name that is taken gets a number, so nothing is ever replaced. Compress makes a ZIP archive of what is
// selected (libarchive's bsdtar), Extract unpacks archives into folders beside them (/bin/archive), in such a child too.
// A drag that begins beside the names selects what its net touches.
// M37f: places on the left, the user's favorite folders (home, its usual folders, the trash and the whole disk, until they are
// changed). Thumbnails come from /bin/thumb, a
// child process under a system call filter, so a bad image only loses its own thumbnail. files --selftest DIR (make test).
// files --desktop: the icons on the desktop, ~/Desktop on the wallpaper (wm.h WM_REQ_DESKTOP); wm starts it with a session.
// A link to a program in APPS or to an installed bundle is that app, with its icon: opening it starts the app. Apps dropped on
// the desktop become such links.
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
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <velos/theme.h>
#include <velos/vui.h>
#include "apps.h"
#include "trash.h"
#include "places.h"

#define THUMB 64
struct entry { char *name; bool dir, sel, tried; long long size; time_t mtime; uint32_t *px; int w, h; struct app *app; int cell; }; // app: a program, in APPS, or what a link starts; cell: on the desktop, -1 without one
static struct entry *ents;
static int nents, cur, anchor, top_row; // cur: where the keys are; anchor: where a range starts
static vui_window *files_win;
static vui_widget *view, *path_bar, *status, *places, *back_button, *forward_button;
static char cwd[PATH_MAX];
static struct timespec cwd_changed;
static bool as_grid = true, hidden_too;
static int jobs; // copies and archives going on
static bool archiving; // the last one that began is an archive
static bool desk; // this is the desktop
static void desk_arrange(void);
static void places_mark(void);
static void places_load(void);
static void favorite_renamed(const char *from, const char *to);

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
            out |= (((s >> k & 255) * a + (vui_theme.bg >> k & 255) * (255 - a) + 127) / 255) << k;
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

static void size_text(long long n, char *out, size_t size);

static void show_status(void)
{
    char text[100], room[32];
    struct statvfs disk;
    int n = selected();
    if (desk)
        return;
    if (jobs > 0)
        snprintf(text, sizeof(text), "%s", archiving ? _("Working…") : _("Copying…"));
    else
        snprintf(text, sizeof(text), n ? vui_trn("%d item selected", "%d items selected", n) : vui_trn("%d item", "%d items", nents), n ? n : nents);
    if (jobs == 0 && n == 0 && statvfs(".", &disk) == 0 && disk.f_blocks > 0) // /proc has no size
    {
        size_t len = strlen(text);
        size_text((long long)disk.f_bavail * (long long)disk.f_frsize, room, sizeof(room));
        snprintf(text + len, sizeof(text) - len, _(", %s free"), room);
    }
    vui_label_set_text(status, text);
}

// ---- the folders shown before, as in a web browser ----
static char *trail[64];
static int trail_n, trail_at = -1; // trail_at: this folder

static void trail_add(void) // the folder shown now
{
    if (trail_at < 0 || strcmp(trail[trail_at], cwd) != 0)
    {
        while (trail_n > trail_at + 1)
            free(trail[--trail_n]);
        if (trail_n == (int)(sizeof(trail) / sizeof(trail[0])))
            free(trail[0]), memmove(trail, trail + 1, --trail_n * sizeof(trail[0]));
        if ((trail[trail_n] = strdup(cwd)) == NULL)
            abort();
        trail_at = trail_n++;
    }
    vui_enable(back_button, trail_at > 0);
    vui_enable(forward_button, trail_at < trail_n - 1);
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
    if (!desk)
        vui_pathbar_set(path_bar, cwd), places_mark(), trail_add();
    if (stat(".", &st) == 0)
        cwd_changed = st.st_mtim;
    if (labs((long)(time(NULL) - cwd_changed.tv_sec)) <= 1) // times are in seconds: what changes after this may get the same one
        cwd_changed.tv_nsec = -1; // no folder's: look_again reads it once more
    if (in_apps())
    {
        load_apps();
        if ((ents = calloc(MAX_APPS, sizeof(*ents))) == NULL)
            abort();
        for (; nents < napps; nents++)
            ents[nents] = (struct entry){ .name = strdup(_(apps[nents].name)), .app = &apps[nents] };
    }
    DIR *dir = in_apps() ? NULL : opendir(".");
    bool loaded = false;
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
        if (lstat(d->d_name, &st) == 0 && S_ISLNK(st.st_mode))
        {
            if (!loaded)
                load_apps(), loaded = true;
            int app = app_link(d->d_name);
            if (app >= 0)
                e->app = &apps[app], e->dir = false;
        }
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
    if (desk)
        desk_arrange();
    show_status();
    vui_changed(view);
    vui_invalidate(view);
}

static void show(void) { read_folder(false); }
static void again(void) { read_folder(true); }

static void on_trail(vui_widget *w, void *step) // one that is gone is passed over
{
    (void)w;
    int by = (int)(intptr_t)step, i = trail_at + by;
    while (i >= 0 && i < trail_n && chdir(trail[i]) != 0)
        i += by;
    if (i >= 0 && i < trail_n)
        trail_at = i, show();
}

static void look_again(vui_window *win, void *ctx) // another program may have changed the folder
{
    struct stat st;
    (void)win, (void)ctx;
    if (desk && access(cwd, F_OK) != 0 && mkdir(cwd, 0755) == 0) // someone deleted ~/Desktop
        chdir(cwd);
    if (!desk)
        places_load(); // another window's change, or a favorite was deleted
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
    struct stat st;
    if (!in_apps() && lstat(ents[i].name, &st) == 0 && S_ISLNK(st.st_mode)) // its app may have come or gone since
    {
        snprintf(path, sizeof(path), "%s", ents[i].name);
        again();
        for (i = 0; i < nents && strcmp(ents[i].name, path) != 0; i++)
            ;
        if (i == nents)
            return;
    }
    if (!in_apps() && access(ents[i].name, F_OK) != 0)
    {
        vui_message_box(_("Files"), strerror(errno));
        return;
    }
    if (ents[i].app)
    {
        wm_spawn(ents[i].app->exec);
        return;
    }
    if (ents[i].dir && !desk) // the desktop opens a window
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

// the paths, a line each and all in the folder dest, into one new ZIP archive there. How many failed
static int compress(const char *paths, const char *dest)
{
    char name[NAME_MAX + 8], to[PATH_MAX];
    int st = 1;
    const char *end = strchrnul(paths, '\n');
    size_t at = strcmp(dest, "/") == 0 ? 1 : strlen(dest) + 1; // where the names begin
    if (*end && end[1])
        snprintf(name, sizeof(name), "%s.zip", _("Archive"));
    else
        snprintf(name, sizeof(name), "%.*s.zip", (int)(end - paths - at), paths + at);
    FILE *names = tmpfile(); // not arguments: there bsdtar takes "@name" for an archive, and too many would not fit
    if (names == NULL || !free_name(to, sizeof(to), dest, name, false))
        return report(_("Archive"), strerror(names ? ENAMETOOLONG : errno)), 1;
    for (const char *p = paths; *p; p = *end ? end + 1 : end)
    {
        end = strchrnul(p, '\n');
        fwrite(p + at, 1, end - p - at, names), fputc('\0', names);
    }
    rewind(names);
    pid_t pid = fork();
    if (pid == 0)
    {
        dup2(fileno(names), 0);
        setenv("LC_ALL", "C.UTF-8", 1); // or the names would not be marked as UTF-8
        execl("/usr/bin/bsdtar", "bsdtar", "--format", "zip", "-cf", to, "-C", dest, "--null", "-T", "-", (char *)NULL);
        report("bsdtar", strerror(errno));
        _exit(127);
    }
    if (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0)
        return 0;
    unlink(to); // no half archives
    return 1;
}

static int unpack(const char *paths) // each into a folder beside it. How many failed
{
    int failed = 0;
    for (const char *p = paths, *end; *p; p = *end ? end + 1 : end)
    {
        char path[PATH_MAX];
        end = strchrnul(p, '\n');
        snprintf(path, sizeof(path), "%.*s", (int)(end - p), p);
        failed += run_tool("/bin/archive", "--extract", path, NULL) != 0;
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

enum work { COPY, MOVE, COMPRESS, UNPACK };
static void start_work(enum work what, const char *paths, const char *dest)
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
        _exit((what == COMPRESS ? compress(paths, dest) : what == UNPACK ? unpack(paths) : transfer(what == MOVE, paths, dest)) != 0);
    }
    close(p[1]);
    jobs++;
    archiving = what >= COMPRESS;
    show_status();
}

// the selected entries' full paths, a line each; a program's is "app:" and its file, which the dock and the desktop take
static char *selected_paths(void)
{
    size_t len = 0, room = 1;
    for (int i = 0; i < nents; i++)
        room += ents[i].sel ? in_apps() ? strlen(ents[i].app->file) + 5 : strlen(cwd) + strlen(ents[i].name) + 2 : 0;
    char *out = calloc(1, room);
    for (int i = 0; out && i < nents; i++)
        if (ents[i].sel && in_apps())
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
        start_work(cut ? MOVE : COPY, paths + 1, cwd);
        if (cut)
            vui_clipboard_set_data(FILES_MIME, "", 0); // they are there once
    }
    free(data);
}

static void archive_selected(enum work what)
{
    for (int i = 0; what == UNPACK && i < nents; i++)
        if (ents[i].sel && (ents[i].dir || strcmp(vui_association(ents[i].name), "archive") != 0))
        {
            vui_message_box(_("Files"), _("Only archives can be extracted."));
            return;
        }
    char *paths = selected_paths();
    if (paths[0])
        start_work(what, paths, cwd);
    free(paths);
}

// ---- names: Rename and New folder ----
static char old_name[NAME_MAX + 1]; // "": a new folder
static vui_widget *name_box;
static void desk_renamed(const char *from, const char *to);

static bool naming_file; // a new file's name is asked for, not a new folder's

static int make_named(const char *name)
{
    if (!naming_file)
        return mkdir(name, 0777);
    int fd = open(name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    return fd < 0 ? -1 : close(fd);
}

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
    else if (old_name[0] ? rename(old_name, name) < 0 : make_named(name) < 0)
        vui_message_box(_("Files"), strerror(errno));
    else if (old_name[0])
    {
        char from[PATH_MAX * 2], to[PATH_MAX * 2];
        full_path(from, sizeof(from), old_name);
        full_path(to, sizeof(to), name);
        favorite_renamed(from, to);
        if (desk)
            desk_renamed(old_name, name);
    }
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

static void new_entry(bool file)
{
    char path[PATH_MAX];
    naming_file = file;
    if (free_name(path, sizeof(path), ".", file ? _("New file.txt") : _("New folder"), !file))
        ask_name(file ? _("New file") : _("New folder"), "", path + 2);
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
        vui_confirm(_("Files"), in_trash ? _("Delete the selected items for good?") : _("The items still selected can't go to the trash. Delete them for good?"), _("Delete"), delete_selected, NULL);
}

// ---- the view: rows, or tiles of the thumbnail or the first letters with the name under it (M37f) ----
#define TILE_W 104
#define TILE_H 100
#define ROW_H 22

static int cols(void) { return as_grid && view->w / TILE_W > 0 ? view->w / TILE_W : 1; }
static int cell_h(void) { return as_grid ? TILE_H : ROW_H; }
static int rows_shown(void) { return (view->h - 2) / cell_h() > 0 ? (view->h - 2) / cell_h() : 1; }
static int rows_all(void) { return (nents + cols() - 1) / cols(); }

// ---- the desktop's cells ----
// Nothing is sorted there: an entry has a cell of its own, a column (from the right; from the left in a right-to-left
// language) and a row, kept in ~/.config/desktop-icons. A new one gets the first free cell, down and then to the next column;
// what goes away leaves its cell empty. On a smaller screen an icon whose cell is outside is shown in a free one, and its own
// stays kept. When there are more entries than cells, the last cell says how many.
#define DESK_EDGE 8 // beside the first column
#define DOCK_ZONE 64
static struct spot { char *name; int c, r; } *spots;
static int nspots, more;    // more: the entries without a cell
static bool spots_changed;
static char grabbed[NAME_MAX + 1]; // the entry a drag began on

static int desk_rows(void)
{
    int n = (view->h - THEME_PANEL_H - DOCK_ZONE) / TILE_H;
    return n > 0 ? n : 1;
}

static int desk_cells(void)
{
    int n = (view->w - 2 * DESK_EDGE) / TILE_W;
    return (n > 0 ? n : 1) * desk_rows();
}

static void cell_xy(int cell, int *x, int *y)
{
    int c = cell / desk_rows();
    *x = vui_rtl() ? view->x + DESK_EDGE + c * TILE_W : view->x + view->w - DESK_EDGE - (c + 1) * TILE_W;
    *y = view->y + THEME_PANEL_H + cell % desk_rows() * TILE_H;
}

static int cell_at(int x, int y, bool nearest) // -1: none, unless the nearest one is wanted
{
    int rows = desk_rows(), cols = desk_cells() / rows;
    x = vui_rtl() ? x - view->x - DESK_EDGE : view->x + view->w - DESK_EDGE - 1 - x;
    y -= view->y + THEME_PANEL_H;
    if (!nearest && (x < 0 || y < 0 || x >= cols * TILE_W || y >= rows * TILE_H))
        return -1;
    int c = x < 0 ? 0 : x / TILE_W, r = y < 0 ? 0 : y / TILE_H;
    return (c < cols ? c : cols - 1) * rows + (r < rows ? r : rows - 1);
}

static struct spot *spot_of(const char *name)
{
    for (int i = 0; i < nspots; i++)
        if (strcmp(spots[i].name, name) == 0)
            return &spots[i];
    return NULL;
}

static void spot_set(const char *name, int c, int r)
{
    struct spot *s = spot_of(name);
    if (s == NULL)
    {
        if ((spots = realloc(spots, (nspots + 1) * sizeof(*spots))) == NULL)
            abort();
        s = &spots[nspots++];
        *s = (struct spot){ .name = strdup(name) };
    }
    s->c = c, s->r = r;
    spots_changed = true;
}

static void desk_renamed(const char *from, const char *to) // it stays where it is
{
    struct spot *s = spot_of(from);
    if (s)
        spot_set(to, s->c, s->r);
}

static bool spots_path(char *out, size_t size, const char *end)
{
    const char *home = getenv("HOME");
    if (home == NULL || snprintf(out, size, "%s/.config", home) >= (int)size)
        return false;
    mkdir(out, 0755);
    return snprintf(out, size, "%s/.config/desktop-icons%s", home, end) < (int)size;
}

static void spots_load(void)
{
    char path[PATH_MAX], line[NAME_MAX + 40];
    FILE *f = spots_path(path, sizeof(path), "") ? fopen(path, "r") : NULL;
    while (f && fgets(line, sizeof(line), f))
    {
        int c, r, at = 0;
        line[strcspn(line, "\n")] = '\0';
        if (sscanf(line, "%d %d %n", &c, &r, &at) == 2 && at && line[at] && c >= 0 && r >= 0 && c < 1000 && r < 1000)
            spot_set(line + at, c, r);
    }
    if (f)
        fclose(f);
    spots_changed = false;
}

static void spots_save(void) // a column, a row and the name, a line each
{
    char path[PATH_MAX], tmp[PATH_MAX];
    FILE *f = spots_path(path, sizeof(path), "") && spots_path(tmp, sizeof(tmp), ".new") ? fopen(tmp, "w") : NULL;
    spots_changed = false;
    if (f == NULL)
        return;
    for (int i = 0; i < nspots; i++)
        if (strchr(spots[i].name, '\n') == NULL)
            fprintf(f, "%d %d %s\n", spots[i].c, spots[i].r, spots[i].name);
    if (fclose(f) == 0) // a full disk leaves the old ones
        rename(tmp, path);
}

static void desk_thumb(vui_window *win, void *ctx) // one picture at a time, the desktop is there already
{
    static bool waiting;
    if (ctx) // desk_arrange: begin, if that is not under way
    {
        if (!waiting)
            waiting = vui_timer(win, 1, false, desk_thumb, NULL) >= 0;
        return;
    }
    waiting = false;
    for (int i = 0; i < nents; i++)
        if (ents[i].cell >= 0 && !ents[i].tried && !ents[i].dir && !ents[i].app && is_image(ents[i].name))
        {
            ents[i].tried = true;
            if (make_thumb(&ents[i]))
                vui_invalidate(view);
            waiting = vui_timer(win, 1, false, desk_thumb, NULL) >= 0;
            return;
        }
}

static void desk_arrange(void) // a cell for every entry
{
    if (view->w == 0) // not laid out yet
        return;
    int all = desk_cells(), rows = desk_rows(), cols = all / rows, room = nents > all ? all - 1 : all, next = 0;
    char *taken = calloc(all, 1);
    if (taken == NULL)
        abort();
    more = nents - room > 0 ? nents - room : 0;
    for (int i = 0; i < nents; i++)
    {
        struct spot *s = spot_of(ents[i].name);
        int cell = s && s->c < cols && s->r < rows ? s->c * rows + s->r : -1;
        ents[i].cell = cell >= 0 && cell < room && !taken[cell] ? cell : -1;
        if (ents[i].cell >= 0)
            taken[cell] = 1;
    }
    for (int i = 0; i < nents; i++)
    {
        if (ents[i].cell >= 0)
            continue;
        while (next < room && taken[next])
            next++;
        if (next == room) // what isn't seen isn't selected
        {
            ents[i].sel = false;
            continue;
        }
        taken[next] = 1;
        ents[i].cell = next;
        if (spot_of(ents[i].name) == NULL)
            spot_set(ents[i].name, next / rows, next % rows);
    }
    free(taken);
    if (nents > 0 && jobs == 0) // the cells of what is gone; during a copy some wait for what comes
    {
        int kept = 0;
        for (int i = 0; i < nspots; i++)
        {
            bool there = false;
            for (int k = 0; k < nents && !there; k++)
                there = strcmp(ents[k].name, spots[i].name) == 0;
            if (there)
                spots[kept++] = spots[i];
            else
                free(spots[i].name), spots_changed = true;
        }
        nspots = kept;
    }
    if (spots_changed)
        spots_save();
    desk_thumb(files_win, view);
}

// what was dropped at (x, y) takes the free cells nearest to there. here: they are the desktop's own and stay as they were
// around the one that was grabbed; else they are coming, under the names transfer will give them
static void desk_put(const char *paths, int x, int y, bool here)
{
    int all = desk_cells(), rows = desk_rows(), room = more ? all - 1 : all, to = cell_at(x, y, true), from = -1;
    char *taken = calloc(all, 1), *comes = calloc(nents + 1, 1);
    if (taken == NULL || comes == NULL)
        abort();
    for (const char *p = paths, *end; here && *p; p = *end ? end + 1 : end)
    {
        end = strchrnul(p, '\n');
        const char *name = end;
        while (name > p && name[-1] != '/')
            name--;
        for (int i = 0; i < nents; i++)
            if (strlen(ents[i].name) == (size_t)(end - name) && strncmp(ents[i].name, name, end - name) == 0)
            {
                comes[i] = 1;
                if (from < 0 || strcmp(ents[i].name, grabbed) == 0)
                    from = ents[i].cell;
            }
    }
    for (int i = 0; i < nents; i++)
        if (ents[i].cell >= 0 && !comes[i])
            taken[ents[i].cell] = 1;
    int k = 0;
    for (const char *p = paths; here ? k < nents : *p != '\0'; k++)
    {
        char path[PATH_MAX], name[PATH_MAX];
        int c = to / rows, r = to % rows, best = -1, far = 0;
        if (here)
        {
            if (!comes[k])
                continue;
            snprintf(name, sizeof(name), "%s", ents[k].name);
            if (from >= 0 && ents[k].cell >= 0)
                c += ents[k].cell / rows - from / rows, r += ents[k].cell % rows - from % rows;
        }
        else
        {
            const char *end = strchrnul(p, '\n');
            snprintf(path, sizeof(path), "%.*s", (int)(end - p), p);
            p = *end ? end + 1 : end;
            struct stat st;
            const char *slash = strrchr(path, '/');
            if (slash == NULL || lstat(path, &st) < 0 || !free_name(name, sizeof(name), ".", slash + 1, S_ISDIR(st.st_mode)))
                continue;
            memmove(name, name + 2, strlen(name) - 1); // without "./"
        }
        for (int i = 0; i < room; i++)
        {
            int dc = i / rows - c, dr = i % rows - r, d = dc * dc + dr * dr;
            if (!taken[i] && (best < 0 || d < far))
                best = i, far = d;
        }
        if (best < 0)
            break; // full
        taken[best] = 1;
        spot_set(name, best / rows, best % rows);
    }
    free(taken);
    free(comes);
    if (here)
        desk_arrange(), vui_invalidate(view);
}

static int desk_next(int dx, int dy) // the entry that way from cur, the nearest and the least aside; cur if there is none
{
    int x, y, x0, y0, best = cur, score = 0;
    if (cur >= nents)
        return 0;
    cell_xy(ents[cur].cell < 0 ? 0 : ents[cur].cell, &x0, &y0);
    for (int i = 0; i < nents; i++)
    {
        if (ents[i].cell < 0)
            continue;
        cell_xy(ents[i].cell, &x, &y);
        int along = (x - x0) * dx + (y - y0) * dy, aside = abs((x - x0) * dy) + abs((y - y0) * dx);
        if (along > 0 && (best == cur || along + 3 * aside < score))
            best = i, score = along + 3 * aside;
    }
    return best;
}

static void view_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    *pw = 4 * TILE_W + 8;
    *ph = 4 * TILE_H + 2;
}

static void view_layout(vui_widget *w)
{
    (void)w;
    if (desk) // the screen may have another size
    {
        desk_arrange();
        return;
    }
    int most = rows_all() - rows_shown();
    top_row = top_row > most ? most : top_row;
    top_row = top_row < 0 ? 0 : top_row;
}

static void show_cur(void)
{
    if (desk)
        return;
    int row = cur / cols();
    top_row = row < top_row ? row : row >= top_row + rows_shown() ? row - rows_shown() + 1 : top_row;
}

static int entry_at(int x, int y) // -1: none
{
    if (desk)
    {
        int cell = cell_at(x, y, false);
        for (int i = 0; i < nents; i++)
            if (cell >= 0 && ents[i].cell == cell)
                return i;
        return -1;
    }
    if (x < view->x || y <= view->y || x >= view->x + view->w || y >= view->y + 1 + rows_shown() * cell_h())
        return -1;
    int c = as_grid ? (x - view->x) / TILE_W : 0, i = (top_row + (y - view->y - 1) / cell_h()) * cols() + c;
    return c < cols() && i < nents ? i : -1;
}

// ---- the net: a drag that begins beside the names selects what it touches ----
static struct { bool pressed, on; int x0, y0, x, y, timer; } net; // from (x0, y0), whose y goes along when it scrolls, to the pointer

static int scrolled(void) { return desk ? 0 : top_row * cell_h(); }

static bool entry_box(int i, int *x, int *y, int *w, int *h) // a row, or a tile without its margin; false: it isn't shown
{
    if (desk && ents[i].cell < 0)
        return false;
    if (desk)
        cell_xy(ents[i].cell, x, y);
    else
        *x = view->x + 1 + (as_grid ? i % cols() * TILE_W : 0), *y = view->y + 1 + (i / cols() - top_row) * cell_h();
    *w = view->w - 2, *h = ROW_H;
    if (desk || as_grid)
        *x += 12, *y += 6, *w = TILE_W - 24, *h = TILE_H - 12;
    return true;
}

static bool on_entry(int i, int x, int y) // on its picture or name, where a drag takes it
{
    int ex, ey, w, h;
    if (!entry_box(i, &ex, &ey, &w, &h))
        return false;
    if (!desk && !as_grid)
        return (vui_rtl() ? ex + w - x : x - ex) < 28 + vui_text_width(ents[i].name) + 8;
    return x >= ex && x < ex + w && y >= ey && y < ey + h;
}

static void net_box(int *x, int *y, int *w, int *h)
{
    int y0 = net.y0 - scrolled();
    *x = net.x0 < net.x ? net.x0 : net.x, *w = abs(net.x - net.x0) + 1;
    *y = y0 < net.y ? y0 : net.y, *h = abs(net.y - y0) + 1;
}

static void net_dirty(void) // and the tiles or the whole rows it touches
{
    int x, y, w, h;
    net_box(&x, &y, &w, &h);
    if (desk || as_grid)
        vui_invalidate_rect(view, x - TILE_W, y - TILE_H, w + 2 * TILE_W, h + 2 * TILE_H);
    else
        vui_invalidate(view);
}

static void net_to(int x, int y)
{
    int nx, ny, nw, nh, ex, ey, w, h, first = -1;
    net_dirty();
    net.x = x, net.y = y;
    net_dirty();
    net_box(&nx, &ny, &nw, &nh);
    for (int i = 0; i < nents; i++)
    {
        ents[i].sel = entry_box(i, &ex, &ey, &w, &h) && ex < nx + nw && nx < ex + w && ey < ny + nh && ny < ey + h;
        if (ents[i].sel && first < 0)
            first = i;
    }
    if (first >= 0)
        cur = anchor = first;
    show_status();
}

static void net_scroll(vui_window *win, void *ctx) // while the pointer is above or below the folder
{
    (void)win, (void)ctx;
    int above = view->y - net.y, below = net.y - (view->y + view->h), was = top_row;
    int step = 1 + (as_grid ? 0 : (above > 0 ? above : below) / ROW_H);
    top_row += below > 0 ? step : above > 0 ? -step : 0;
    view_layout(view);
    if (top_row != was)
        net_to(net.x, net.y), vui_invalidate(view);
}

static void net_end(void)
{
    if (net.on)
        net_dirty();
    if (net.on && net.timer > 0)
        vui_timer_cancel(files_win, net.timer);
    net.on = net.pressed = false;
}

static void net_draw(void)
{
    int x, y, w, h;
    if (!net.on)
        return;
    net_box(&x, &y, &w, &h);
    int x1 = x + w, y1 = y + h, right = view->x + view->w - 1, bottom = view->y + view->h - 1;
    x = x > view->x ? x : view->x + 1, y = y > view->y ? y : view->y + 1;
    x1 = x1 < right ? x1 : right, y1 = y1 < bottom ? y1 : bottom;
    if (x1 <= x || y1 <= y)
        return;
    vui_tint(view->win, x, y, x1 - x, y1 - y, vui_theme.accent, 64);
    vui_frame(view->win, x, y, x1 - x, y1 - y, vui_theme.accent);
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
    if (t->dir || t->app)
        vui_app_icon(win, t->app ? t->app->file : "folder", rtl ? x + w - 23 : x + 5, y + 2, 18);
    int room = w - right - 34, wide = vui_text_width(t->name);
    vui_text_fit(win, VUI_NORMAL, rtl ? x + w - 28 - (wide < room ? wide : room) : x + 28, y + 2, t->name, room, colour);
}

static void desk_text(vui_window *win, int x, int y, const char *text) // white in a dark outline: any wallpaper may be under it
{
    static const int8_t around[4][2] = { { 0, 1 }, { 1, 0 }, { 0, -1 }, { -1, 0 } };
    for (int i = 0; i < 4; i++)
        vui_text_fit(win, VUI_NORMAL, x + around[i][0], y + around[i][1], text, TILE_W - 8, 0x000000);
    vui_text_fit(win, VUI_NORMAL, x, y, text, TILE_W - 8, 0xFFFFFF);
}

static void draw_tile(vui_window *win, struct entry *t, int x, int y)
{
    if (!desk && !t->tried && !t->dir && !t->app && is_image(t->name))
    {
        t->tried = true;
        make_thumb(t);
    }
    if (t->px)
        vui_blit(win, x + (TILE_W - t->w) / 2, y + 6 + (THUMB - t->h) / 2, t->px, t->w, t->h);
    else if (t->dir || t->app)
        vui_app_icon(win, t->app ? t->app->file : "folder", x + (TILE_W - 56) / 2, y + 10, 56);
    else
    {
        vui_fill_round(win, x + (TILE_W - 48) / 2, y + 14, 48, 48, 8, vui_theme.button);
        char ext[8] = "";
        const char *dot = strrchr(t->name, '.');
        snprintf(ext, sizeof(ext), "%.4s", dot && dot[1] ? dot + 1 : "file");
        vui_text(win, x + (TILE_W - vui_text_width(ext)) / 2, y + 30, ext, vui_theme.fg);
    }
    int wide = vui_text_width(t->name);
    wide = wide < TILE_W - 8 ? wide : TILE_W - 8;
    if (desk && !t->sel)
        desk_text(win, x + (TILE_W - wide) / 2, y + 6 + THUMB + 8, t->name);
    else
        vui_text_fit(win, VUI_NORMAL, x + (TILE_W - wide) / 2, y + 6 + THUMB + 8, t->name, TILE_W - 8, vui_theme.fg);
}

static void desk_draw(vui_widget *w) // the window's root has drawn the wallpaper
{
    int x, y;
    for (int i = 0; i < nents; i++)
    {
        if (ents[i].cell < 0)
            continue;
        cell_xy(ents[i].cell, &x, &y);
        if (ents[i].sel)
            vui_fill_round(w->win, x + 1, y, TILE_W - 2, TILE_H, 6, vui_theme.button_hot);
        draw_tile(w->win, &ents[i], x, y);
    }
    if (more)
    {
        char text[64];
        snprintf(text, sizeof(text), vui_trn("%d more…", "%d more…", more), more);
        cell_xy(desk_cells() - 1, &x, &y);
        int wide = vui_text_width(text);
        desk_text(w->win, x + (TILE_W - (wide < TILE_W - 8 ? wide : TILE_W - 8)) / 2, y + TILE_H / 2 - 8, text);
    }
    net_draw();
}

static void view_draw(vui_widget *w)
{
    if (desk)
    {
        desk_draw(w);
        return;
    }
    int bar = rows_all() > rows_shown() ? 6 : 0, n = cols(), ch = cell_h();
    if (vui_has_focus(w) && nents == 0) // as vui_list's
        vui_fill_round(w->win, w->x, w->y, w->w, w->h, 8, vui_theme.accent), vui_fill_round(w->win, w->x + 1, w->y + 1, w->w - 2, w->h - 2, 7, vui_theme.bg);
    for (int i = top_row * n; i < nents && i < (top_row + rows_shown()) * n; i++)
    {
        int cw = as_grid ? TILE_W : w->w - 2 - bar;
        int x = w->x + 1 + i % n * cw, y = w->y + 1 + (i / n - top_row) * ch;
        bool keys = i == cur && vui_has_focus(w);
        if (keys)
            vui_fill_round(w->win, x + 1, y, cw - 2, ch, 6, vui_theme.accent);
        if (keys || ents[i].sel)
            vui_fill_round(w->win, x + 1 + keys, y + keys, cw - 2 - 2 * keys, ch - 2 * keys, 6 - keys, ents[i].sel ? vui_theme.button_hot : vui_theme.bg);
        if (as_grid)
            draw_tile(w->win, &ents[i], x, y);
        else
            draw_row(w->win, &ents[i], x, y, cw);
    }
    net_draw();
    if (bar)
    {
        int track = w->h - 8, thumb = track * rows_shown() / rows_all();
        thumb = thumb < 12 ? 12 : thumb;
        vui_fill_round(w->win, w->x + w->w - 2 - bar, w->y + 4 + (track - thumb) * top_row / (rows_all() - rows_shown()), bar, thumb, bar / 2, vui_theme.border);
    }
}

static void move_to(int i, int mods) // the keys: Shift selects from the anchor to there
{
    if (nents == 0)
        return;
    i = i < 0 ? 0 : i >= nents ? nents - 1 : i;
    if (desk && ents[i].cell < 0) // it isn't seen
        return;
    if (desk && mods & VUI_SHIFT) // no order, so no range: one more
        cur = i, ents[i].sel = true;
    else if (mods & VUI_SHIFT)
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
enum { ACT_OPEN, ACT_CUT, ACT_COPY, ACT_PASTE, ACT_RENAME, ACT_NEW, ACT_NEW_FILE, ACT_COMPRESS, ACT_UNPACK, ACT_TRASH, ACT_EMPTY, ACT_SHOW_TRASH, ACT_RESTORE, ACT_BACKUPS, ACT_PUT_BACK, ACT_HIDDEN, ACT_FAVORITE };

static int view_key(const struct vui_event *e)
{
    int page = rows_shown() * cols(), ch = e->ch >= 'A' && e->ch <= 'Z' ? e->ch + 32 : e->ch;
    if (e->mods & VUI_CTRL)
    {
        int act = ch == 'x' ? ACT_CUT : ch == 'c' ? ACT_COPY : ch == 'v' ? ACT_PASTE : ch == 'h' ? ACT_HIDDEN : ch == 'n' && e->mods & VUI_SHIFT ? ACT_NEW : -1;
        if (ch == 'a')
        {
            for (int i = 0; i < nents; i++)
                ents[i].sel = ents[i].cell >= 0;
            show_status();
            vui_invalidate(view);
        }
        else if (act >= 0)
            on_action(act, NULL);
        return ch == 'a' || act >= 0;
    }
    if (!desk && e->mods & VUI_ALT && (e->key == VUI_KEY_LEFT || e->key == VUI_KEY_RIGHT))
        return on_trail(NULL, (void *)(intptr_t)(e->key == VUI_KEY_LEFT ? -1 : 1)), 1;
    if (e->mods & VUI_ALT)
        return 0;
    int dx = (e->key == VUI_KEY_RIGHT) - (e->key == VUI_KEY_LEFT), dy = (e->key == VUI_KEY_DOWN) - (e->key == VUI_KEY_UP);
    if (desk && (dx || dy))
        return move_to(selected() ? desk_next(dx, dy) : cur, e->mods), 1;
    if (desk && (e->key == VUI_KEY_BACKSPACE || e->key == 104 || e->key == 109))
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
        if (desk)
            return 0;
        int was = top_row;
        top_row -= e->delta * (as_grid ? 1 : 3);
        view_layout(w);
        if (net.on)
            net_to(net.x, net.y);
        else
            vui_glide(w, w->x + 1, w->y + 1, w->w - 8, rows_shown() * cell_h(), (top_row - was) * cell_h());
        vui_invalidate(w);
        return 1;
    }
    if (e->type == VUI_POINTER_DOWN && e->button <= 1)
    {
        int i = entry_at(e->x, e->y);
        vui_focus(w);
        bool more_keys = e->mods & (VUI_CTRL | VUI_SHIFT), takes = i >= 0 && (more_keys || ents[i].sel || on_entry(i, e->x, e->y));
        net_end();
        net.pressed = e->button == 0 && e->clicks < 2 && !more_keys && !takes;
        down = e->button == 0 && takes ? i : -1, down_x = e->x, down_y = e->y;
        lone = false;
        if (desk && more && e->button == 0 && e->clicks == 2 && cell_at(e->x, e->y, false) == desk_cells() - 1)
            vui_open_file(cwd); // all of them, in a window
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
        net_end();
        return 1;
    }
    if (e->type == VUI_POINTER_MOVE && net.pressed && !net.on && (abs(e->x - down_x) >= 6 || abs(e->y - down_y) >= 6))
    {
        net.on = true;
        net.x = net.x0 = down_x, net.y = down_y, net.y0 = down_y + scrolled();
        net.timer = desk ? -1 : vui_timer(files_win, 100, true, net_scroll, NULL);
    }
    if (e->type == VUI_POINTER_MOVE && net.on)
        return net_to(e->x, e->y), 1;
    if (e->type == VUI_POINTER_MOVE && down >= 0 && (abs(e->x - down_x) >= 6 || abs(e->y - down_y) >= 6))
    {
        snprintf(grabbed, sizeof(grabbed), "%s", ents[down].name);
        down = -1;
        drag_selected();
        return 1;
    }
    return 0;
}

static const struct vui_ops view_ops = { view_measure, view_layout, view_draw, view_event, NULL };

static bool on_path(const char *dir, const char *name, void *ctx) // from the path bar
{
    (void)ctx;
    bool same = strcmp(dir, cwd) == 0;
    if (chdir(dir) != 0)
        return false;
    hidden_too |= name && name[0] == '.';
    read_folder(same);
    if (name)
        select_name(name), show_cur(), view_layout(view);
    vui_focus(view);
    return true;
}

static void on_view(vui_widget *w, void *ctx) // List or Grid
{
    (void)ctx;
    as_grid = !as_grid;
    vui_button_set_text(w, as_grid ? _("List") : _("Grid"));
    vui_button_icon(w, as_grid ? "list" : "grid");
    show_cur();
    view_layout(view);
    vui_focus(view);
    vui_invalidate(view);
}

// ---- places (M37f): the favorite folders ----
// ~/.config/favorites, a path on each line; without that file they are the usual ones. One that is deleted leaves the file too,
// unless the disk it was on is only away.
static struct paths shown; // the places, the favorites first
static int nfavorites;     // how many of them are under that heading; the others are under Locations

static int place_row(int i) { return i + (nfavorites > 0) + (i >= nfavorites); } // in the list, with its headings

static int place_of(int row) // or -1
{
    for (int i = 0; i < shown.n; i++)
        if (place_row(i) == row)
            return i;
    return -1;
}

static bool is_location(const char *path)
{
    const char *icon = place_icon(place_label(path));
    return strcmp(icon, "disks") == 0 || strcmp(icon, "trash") == 0 || strncmp(path, "/media/", 7) == 0 || strncmp(path, "/mnt/", 5) == 0;
}

static int locations_last(struct paths *p) // each part keeps its order; how many are before them
{
    int n = 0;
    for (int i = 0; i < p->n; i++)
        if (!is_location(p->path[i]))
        {
            char *path = p->path[i];
            memmove(p->path + n + 1, p->path + n, (i - n) * sizeof(*p->path));
            p->path[n++] = path;
        }
    return n;
}

static void favorites_write(const struct paths *p)
{
    char path[PATH_MAX], tmp[PATH_MAX];
    FILE *f = favorites_path(path, sizeof(path), "") && favorites_path(tmp, sizeof(tmp), ".new") ? fopen(tmp, "w") : NULL;
    for (int i = 0; f && i < p->n; i++)
        fprintf(f, "%s\n", p->path[i]);
    if (f == NULL || fclose(f) != 0 || rename(tmp, path) < 0) // a full disk leaves the old ones
        vui_message_box(_("Files"), strerror(errno));
}

static bool deleted(const char *path) // not only away, as a disk that is not plugged in
{
    char parent[PATH_MAX];
    struct stat st;
    if (stat(path, &st) == 0 ? S_ISDIR(st.st_mode) : errno != ENOENT)
        return false;
    snprintf(parent, sizeof(parent), "%s", path);
    char *slash = strrchr(parent, '/');
    slash[slash == parent] = '\0';
    return strcmp(parent, "/media") != 0 && strcmp(parent, "/mnt") != 0 && is_folder(parent);
}

static void places_mark(void) // the open folder's row; another one can be clicked again
{
    int at = -1;
    for (int i = 0; i < shown.n; i++)
        if (strcmp(shown.path[i], cwd) == 0)
            at = place_row(i);
    if (at != vui_list_selected(places))
        vui_list_select(places, at);
}

static void places_load(void)
{
    bool own, same = true;
    struct paths p = favorites_read(&own);
    int before = p.n;
    for (int i = p.n - 1; own && i >= 0; i--)
        if (deleted(p.path[i]))
            paths_drop(&p, i);
    if (p.n != before)
        favorites_write(&p);
    for (int i = p.n - 1; i >= 0; i--)
        if (!is_folder(p.path[i]))
            paths_drop(&p, i);
    int first = locations_last(&p);
    for (int i = 0; i < p.n && same; i++)
        same = i < shown.n && strcmp(p.path[i], shown.path[i]) == 0;
    if (same && p.n == shown.n)
    {
        paths_free(&p);
        return;
    }
    paths_free(&shown);
    shown = p;
    nfavorites = first;
    vui_list_clear(places);
    for (int i = 0; i < shown.n; i++)
    {
        const char *label = place_label(shown.path[i]);
        if (i == 0 && nfavorites > 0)
            vui_list_heading(places, _("Favorites"));
        if (i == nfavorites)
            vui_list_heading(places, _("Locations"));
        vui_list_icon(places, vui_list_add(places, label), place_icon(label));
    }
    places_mark();
}

static bool favorites_add(const char *paths) // the folders among them, a line each; false: there is none
{
    bool own, any = false;
    struct paths p = favorites_read(&own);
    for (const char *s = paths, *end; *s; s = *end ? end + 1 : end)
    {
        char path[PATH_MAX];
        end = strchrnul(s, '\n');
        if (*s != '/' || snprintf(path, sizeof(path), "%.*s", (int)(end - s), s) >= (int)sizeof(path) || !is_folder(path))
            continue;
        any = true;
        paths_add(&p, path);
    }
    if (any)
        favorites_write(&p);
    paths_free(&p);
    if (any && !desk)
        places_load();
    return any;
}

static void favorite_remove(const char *path)
{
    bool own;
    struct paths p = favorites_read(&own);
    for (int i = p.n - 1; i >= 0; i--)
        if (strcmp(p.path[i], path) == 0)
            paths_drop(&p, i);
    favorites_write(&p);
    paths_free(&p);
    places_load();
}

static void favorite_renamed(const char *from, const char *to) // it, or a folder it is in
{
    bool own, any = false;
    size_t n = strlen(from);
    struct paths p = favorites_read(&own), now = { 0 };
    for (int i = 0; i < p.n; i++)
    {
        char path[PATH_MAX * 3];
        bool in = strncmp(p.path[i], from, n) == 0 && (p.path[i][n] == '/' || p.path[i][n] == '\0');
        snprintf(path, sizeof(path), "%s%s", in ? to : p.path[i], in ? p.path[i] + n : "");
        any |= in && is_folder(path); // the usual ones may not be there
        paths_add(&now, path);
    }
    if (any)
        favorites_write(&now);
    paths_free(&p);
    paths_free(&now);
    if (any && !desk)
        places_load();
}

static void favorites_reset(void *ctx)
{
    (void)ctx;
    char path[PATH_MAX];
    if (favorites_path(path, sizeof(path), ""))
        unlink(path);
    places_load();
}

static char picked[PATH_MAX]; // the place the menu is for, "": beside them

static void on_place_menu(int item, void *ctx)
{
    (void)ctx;
    if (item == 0 && picked[0])
        favorite_remove(picked);
    else
        vui_confirm(_("Files"), _("Replace the favorites by the usual folders?"), _("Replace"), favorites_reset, NULL);
}

static const struct vui_ops *list_ops;

static int places_event(vui_widget *w, const struct vui_event *e) // a list, whose right click opens a menu but not the folder
{
    static const char *const items[] = { N_("Remove from the favorites") "\tDelete", ("-" N_("The usual folders again")) };
    int i = place_of(vui_list_selected(w));
    if (e->type == VUI_KEY && e->key == VUI_KEY_DELETE && i >= 0 && i < shown.n)
    {
        snprintf(picked, sizeof(picked), "%s", shown.path[i]);
        favorite_remove(picked);
        return 1;
    }
    if (e->type != VUI_POINTER_DOWN || e->button != 1)
        return list_ops->event(w, e);
    i = place_of(vui_list_at(w, e->y));
    snprintf(picked, sizeof(picked), "%s", i >= 0 ? shown.path[i] : "");
    vui_menu(_("Favorites"), i >= 0 ? items : items + 1, i >= 0 ? 2 : 1, on_place_menu, NULL);
    return 1;
}

static void on_place(vui_widget *w, void *ctx)
{
    (void)ctx;
    int i = place_of(vui_list_selected(w));
    if (i >= 0 && chdir(shown.path[i]) == 0)
        show();
}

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
    start_work(from.st_dev == to.st_dev ? MOVE : COPY, paths, dir);
}

// the apps among what was dropped on the desktop ("app:" and a program's file, or an installed bundle's path) become links in
// dest, by the pointer if that is the desktop itself, where an app that has one already gets no second. paths keeps the others
static void link_apps(char *paths, const char *dest, int x, int y)
{
    char *kept = paths;
    bool loaded = false;
    for (char *p = paths, *end; *p; p = end)
    {
        end = strchrnul(p, '\n');
        size_t n = end - p;
        end += *end != '\0';
        char line[PATH_MAX], path[PATH_MAX * 2], name[sizeof(apps[0].name)];
        snprintf(line, sizeof(line), "%.*s", (int)n, p);
        bool named = strncmp(line, "app:", 4) == 0;
        if (!loaded && (named || (line[0] == '/' && n > 4 && strcmp(line + n - 4, ".app") == 0)))
            load_apps(), again(), loaded = true; // again: the entries point into apps
        int app = loaded ? app_named(named ? line + 4 : line) : -1;
        if (app < 0)
        {
            if (!named)
                memmove(kept, p, end - p), kept += end - p;
            continue;
        }
        bool bundle = apps[app].file[0] == '/';
        snprintf(line, sizeof(line), "%s%s", bundle ? "" : APPS "/", apps[app].file);
        int have = 0;
        while (have < nents && ents[have].app != &apps[app])
            have++;
        if (strcmp(dest, cwd) == 0 && have < nents)
            full_path(path, sizeof(path), ents[have].name);
        else
        {
            snprintf(name, sizeof(name), "%s", _(apps[app].name));
            for (char *c = name; (c = strchr(c, '/')) != NULL;)
                *c = '-';
            errno = ENAMETOOLONG;
            if (!free_name(path, sizeof(path), dest, name, true) || symlink(line, path) < 0)
            {
                vui_message_box(_("Desktop"), strerror(errno));
                continue;
            }
        }
        if (strcmp(dest, cwd) == 0)
        {
            again();
            desk_put(path, x, y, true);
        }
    }
    *kept = '\0';
}

// something was dropped on the window: into the folder or place under the pointer, else into this folder; a folder under the
// places becomes one. On the same disk
// it moves, from another it is copied
static void on_drop(vui_window *win, int x, int y, void *ctx)
{
    (void)win, (void)ctx;
    char dest[PATH_MAX * 2 + 2], trash[PATH_MAX];
    char *paths = vui_drop_payload();
    struct stat from, to;
    bool side = !desk && x >= places->x && x < places->x + places->w && y > places->y;
    int i = entry_at(x, y), p = side ? place_of(vui_list_at(places, y)) : -1;
    if (side && p < 0 && favorites_add(paths)) // folders, under the places
    {
        free(paths);
        return;
    }
    snprintf(dest, sizeof(dest), "%s", p >= 0 ? shown.path[p] : cwd);
    if (i >= 0 && ents[i].dir && !ents[i].sel)
        full_path(dest, sizeof(dest), ents[i].name);
    if (desk)
        link_apps(paths, dest, x, y);
    char first[PATH_MAX];
    snprintf(first, sizeof(first), "%.*s", (int)strcspn(paths, "\n"), paths);
    char *slash = strrchr(first, '/');
    bool here = slash && strlen(dest) == (size_t)(slash - first) && strncmp(dest, first, slash - first) == 0;
    if (desk && here && strcmp(dest, cwd) == 0)
        desk_put(paths, x, y, true);
    else if (first[0] == '/' && strcmp(dest, APPS) == 0)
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
    {
        if (desk && strcmp(dest, cwd) == 0)
            desk_put(paths, x, y, false);
        start_work(from.st_dev == to.st_dev ? MOVE : COPY, paths, dest);
    }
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
        vui_confirm(_("Backups"), _("Replace the file that is there now by the one from the backup?"), _("Replace"), put_back, NULL);
}

// the Actions menu (M32b), also on a right click, and the keys
static void on_action(int item, void *ctx)
{
    (void)ctx;
    char dir[PATH_MAX];
    int i = only();
    if (in_apps() && item >= ACT_CUT && item <= ACT_TRASH)
    {
        vui_message_box(_("Applications"), _("Applications can be opened from here, or dragged to the dock or the desktop."));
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
    case ACT_NEW: case ACT_NEW_FILE: new_entry(item == ACT_NEW_FILE); break;
    case ACT_COMPRESS: case ACT_UNPACK: archive_selected(item == ACT_COMPRESS ? COMPRESS : UNPACK); break;
    case ACT_TRASH: to_trash(); break;
    case ACT_EMPTY: vui_confirm(_("Trash"), _("Delete everything in the trash for good?"), _("Delete"), empty_trash, NULL); break;
    case ACT_SHOW_TRASH:
        if (desk && trash_dir(dir, sizeof(dir)) == 0)
            vui_open_file(dir);
        else if (trash_dir(dir, sizeof(dir)) == 0 && chdir(dir) == 0)
            show();
        break;
    case ACT_RESTORE: // the selected entry of the trash folder goes back
        if (i < 0 || trash_dir(dir, sizeof(dir)) < 0 || strcmp(cwd, dir) != 0 || trash_restore(ents[i].name) < 0)
            vui_message_box(_("Trash"), _("Open the trash, select an entry that was moved there, and make sure its old place is free."));
        again();
        break;
    case ACT_BACKUPS: show_backups(); break;
    case ACT_PUT_BACK: restore_selected(); break;
    case ACT_HIDDEN: hidden_too = !desk && !hidden_too, again(); break;
    case ACT_FAVORITE: // the selected folders, or this one
    {
        char *paths = selected() ? selected_paths() : strdup(cwd);
        if (paths && !favorites_add(paths))
            vui_message_box(_("Files"), _("Only a folder can be a favorite."));
        free(paths);
        break;
    }
    }
}

static void desk_action(int item, void *ctx) { on_action(((const int *)ctx)[item], NULL); }

static void on_actions(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    static const char *const icon[] = { N_("Open") "\tEnter", ("-" N_("Cut") "\tCtrl X"), N_("Copy") "\tCtrl C",
                                        ("-" N_("Rename…") "\tF2"), ("-" N_("Compress")), N_("Extract"), ("-" N_("Move to the trash") "\tDelete") };
    static const int icon_acts[] = { ACT_OPEN, ACT_CUT, ACT_COPY, ACT_RENAME, ACT_COMPRESS, ACT_UNPACK, ACT_TRASH };
    static const char *const ground[] = { N_("New folder…") "\tCtrl Shift N", N_("New file…"), N_("Paste") "\tCtrl V", ("-" N_("Show the trash")) };
    static const int ground_acts[] = { ACT_NEW, ACT_NEW_FILE, ACT_PASTE, ACT_SHOW_TRASH };
    if (desk) // on an icon, or beside them
    {
        bool any = selected() > 0;
        vui_menu(_("Actions"), any ? icon : ground, any ? 7 : 4, desk_action, (void *)(any ? icon_acts : ground_acts));
        return;
    }
    static const char *const items[] = { N_("Open") "\tEnter", ("-" N_("Cut") "\tCtrl X"), N_("Copy") "\tCtrl C", N_("Paste") "\tCtrl V",
                                         ("-" N_("Rename…") "\tF2"), N_("New folder…") "\tCtrl Shift N", N_("New file…"),
                                         ("-" N_("Compress")), N_("Extract"),
                                         ("-" N_("Move to the trash") "\tDelete"), N_("Empty the trash"), N_("Show the trash"), N_("Restore from the trash"),
                                         ("-" N_("Show the backups")), N_("Restore from the backup"), ("-" N_("Show or hide hidden files") "\tCtrl H"), N_("Add to the favorites") };
    vui_menu(_("Actions"), items, sizeof(items) / sizeof(items[0]), on_action, NULL);
}

static void panel_menu(void) // the File menu in the panel; without a panel there are the Actions button and the right click
{
    static const char *const items[] = { N_("New folder…") "\tCtrl Shift N", N_("New file…"), ("-" N_("Open") "\tEnter"), N_("Rename…") "\tF2",
                                         ("-" N_("Move to the trash") "\tDelete"), N_("Show the trash") };
    static const int acts[] = { ACT_NEW, ACT_NEW_FILE, ACT_OPEN, ACT_RENAME, ACT_TRASH, ACT_SHOW_TRASH };
    vui_widget *bar = vui_menubar(vui_root(files_win));
    bar->flags |= VUI_HIDDEN;
    vui_menubar_add(bar, N_("File"), items, 6, desk_action, (void *)acts);
}

// ---- files --selftest DIR: what make test checks ----

static void when_copied(vui_window *win, void *ctx)
{
    (void)ctx;
    if (jobs == 0)
        vui_quit(win);
}

#define FCHECK(c) do { if (!(c)) { printf("files-selftest: %s (line %d)\n", #c, __LINE__); bad++; } } while (0)

static void type_path(const char *text) // Ctrl+L, the text and Enter
{
    press(files_win, 38, 'l', true);
    for (; *text; text++)
        press(files_win, 0, *text, false);
    press(files_win, VUI_KEY_ENTER, 0, false);
}

static int test_path(const char *home) // typed and clicked, in a folder of its own
{
    int bad = 0;
    if (vui_modal_window()) // "lost.txt is back"
        vui_window_close(vui_modal_window());
    char deep[PATH_MAX], at[PATH_MAX], real[PATH_MAX];
    snprintf(deep, sizeof(deep), "%s/paths", home);
    FCHECK(mkdir(deep, 0755) == 0 && mkdir("paths/sub", 0755) == 0 && realpath(deep, real) != NULL);
    close(creat("paths/sub/.seen", 0644));
    vui_update(files_win);
    type_path("~/paths");
    FCHECK(strcmp(cwd, real) == 0 && vui_has_focus(view));
    type_path("sub/.seen"); // a file: its folder, and it is selected, hidden or not
    FCHECK(strcmp(strrchr(cwd, '/'), "/sub") == 0 && only() >= 0 && strcmp(ents[only()].name, ".seen") == 0);
    hidden_too = false;
    snprintf(at, sizeof(at), "%s", cwd);
    press(files_win, 38, 'l', true); // typed text stays while the folder changes, and until it is right
    press(files_win, 0, 'n', false), press(files_win, 0, 'o', false);
    close(creat("new.txt", 0644));
    again();
    press(files_win, VUI_KEY_ENTER, 0, false);
    FCHECK(vui_modal_window() != NULL && strcmp(cwd, at) == 0 && !vui_has_focus(view));
    if (vui_modal_window())
        vui_window_close(vui_modal_window());
    press(files_win, VUI_KEY_BACKSPACE, 0, false), press(files_win, VUI_KEY_BACKSPACE, 0, false);
    press(files_win, 0, '.', false), press(files_win, 0, '.', false), press(files_win, VUI_KEY_ENTER, 0, false);
    FCHECK(vui_modal_window() == NULL && strcmp(cwd, real) == 0);
    // what is typed has suggestions: folders first, hidden ones only after a dot
    FCHECK(mkdir("Song", 0755) == 0 && mkdir("song", 0755) == 0 && mkdir("song/deep", 0755) == 0);
    close(creat("sad", 0644)), close(creat("song/deep/.dot", 0644));
#define SUGGESTS(i, name) (vui_pathbar_suggested(path_bar, i) && strcmp(vui_pathbar_suggested(path_bar, i), name) == 0)
    press(files_win, 38, 'l', true);
    FCHECK(vui_pathbar_popup(path_bar) == NULL); // not before something is typed
    press(files_win, 0, 's', false);
    vui_window *popup = vui_pathbar_popup(path_bar);
    FCHECK(popup != NULL && vui_update(popup) == 0 && strcasecmp(vui_pathbar_suggested(path_bar, 0), "song") == 0 && SUGGESTS(2, "sub") && SUGGESTS(3, "sad")
           && vui_pathbar_suggested(path_bar, 4) == NULL);
    press(files_win, 0, 'u', false);
    FCHECK(SUGGESTS(0, "sub") && vui_pathbar_suggested(path_bar, 1) == NULL && vui_pathbar_popup(path_bar) == popup && vui_update(popup) == 0);
    press(files_win, VUI_KEY_TAB, 0, false); // completed, and what is in it, without the hidden one
    FCHECK(SUGGESTS(0, "new.txt") && vui_pathbar_suggested(path_bar, 1) == NULL && !vui_has_focus(view));
    press(files_win, 0, '.', false);
    FCHECK(SUGGESTS(0, ".seen"));
    press(files_win, VUI_KEY_ESC, 0, false);
    FCHECK(vui_pathbar_popup(path_bar) == NULL && strcmp(cwd, real) == 0 && vui_has_focus(view));
    press(files_win, 38, 'l', true), press(files_win, 0, 's', false); // Up: the last one, a file, which Enter selects
    press(files_win, VUI_KEY_UP, 0, false), press(files_win, VUI_KEY_ENTER, 0, false);
    FCHECK(vui_pathbar_popup(path_bar) == NULL && strcmp(cwd, real) == 0 && only() >= 0 && strcmp(ents[only()].name, "sad") == 0);
    press(files_win, 38, 'l', true); // Tab goes on into the folder, and a click opens
    for (const char *c = "song/"; *c; c++)
        press(files_win, 0, *c, false);
    popup = vui_pathbar_popup(path_bar);
    FCHECK(SUGGESTS(0, "deep") && popup != NULL && vui_update(popup) == 0);
    if (popup)
    {
        struct wm_event on = { .type = WM_POINTER, .a = 40, .b = 15, .c = 1 };
        vui_handle_event(popup, &on);
        on.c = 0;
        vui_handle_event(popup, &on);
    }
    FCHECK(vui_pathbar_popup(path_bar) == NULL && strcmp(strrchr(cwd, '/'), "/deep") == 0 && vui_has_focus(view));
    FCHECK(chdir(deep) == 0 && trash_remove_tree("song") == 0 && rmdir("Song") == 0 && unlink("sad") == 0);
    show();
    press(files_win, 38, 'l', true), press(files_win, 0, 'x', false), press(files_win, VUI_KEY_ESC, 0, false);
    FCHECK(strcmp(cwd, real) == 0 && vui_has_focus(view));
    vui_update(files_win);
    struct wm_event click = { .type = WM_POINTER, .a = path_bar->x + (vui_rtl() ? path_bar->w - 9 : 9), .b = path_bar->y + 13, .c = 1 };
    vui_handle_event(files_win, &click); // the first piece
    click.c = 0;
    vui_handle_event(files_win, &click);
    FCHECK(strcmp(cwd, "/") == 0 && vui_has_focus(view));
    char name[201]; // a folder whose name alone is too long for the bar: the first piece is "…", the folder it is in
    memset(name, 'w', 200), name[200] = '\0';
    FCHECK(chdir(deep) == 0 && mkdir(name, 0755) == 0);
    type_path(deep), type_path(name);
    FCHECK(strcmp(strrchr(cwd, '/') + 1, name) == 0);
    vui_update(files_win);
    click.c = 1;
    vui_handle_event(files_win, &click);
    click.c = 0;
    vui_handle_event(files_win, &click);
    FCHECK(strcmp(cwd, real) == 0);
    rmdir(name), unlink("sub/.seen"), unlink("sub/new.txt"), rmdir("sub");
    FCHECK(chdir(home) == 0 && rmdir(deep) == 0);
    show();
    return bad;
}

static void point(int type, int x, int y) // the left button in the view
{
    struct vui_event e = { .type = type, .x = x, .y = y, .clicks = 1 };
    view_event(view, &e);
}

static bool place_is(int i, const char *label)
{
    return i < shown.n && vui_list_count(places) == place_row(shown.n - 1) + 1 && strcmp(vui_list_item(places, place_row(i)), label) == 0;
}

static int test_favorites(const char *home)
{
    int bad = 0, usual_ones = shown.n;
    char path[PATH_MAX + 40], file[PATH_MAX];
    FCHECK(favorites_path(file, sizeof(file), "") && access(file, F_OK) != 0 && place_is(0, _("Home")) && place_is(usual_ones - 1, _("Computer")));
    FCHECK(vui_list_selected(places) == 1); // the open folder, under a heading
    int n = nfavorites; // a new one comes after these, before the locations
    FCHECK(n > 0 && n < usual_ones && strcmp(vui_list_item(places, 0), _("Favorites")) == 0 && strcmp(vui_list_item(places, n + 1), _("Locations")) == 0);
    struct vui_event last = { .type = VUI_KEY, .key = VUI_KEY_END }, first = { .type = VUI_KEY, .key = VUI_KEY_HOME };
    struct vui_event heading = { .type = VUI_POINTER_DOWN, .x = places->x + 20, .y = places->y + 11, .clicks = 1 };
    places->ops->event(places, &last);
    FCHECK(strcmp(cwd, "/") == 0);
    places->ops->event(places, &first); // the keys go over a heading, a click on it does nothing
    FCHECK(strcmp(cwd, home) == 0 && vui_list_selected(places) == 1);
    places->ops->event(places, &heading);
    FCHECK(strcmp(cwd, home) == 0 && vui_list_selected(places) == 1);
    mkdir("fav", 0755), mkdir("fav/in", 0755), close(creat("fav.txt", 0644));
    mkdir("gone", 0755), chdir("gone"), show(), chdir("../fav"), show(); // back and forward, over a folder that is gone
    rmdir("../gone"), on_trail(NULL, (void *)(intptr_t)-1);
    FCHECK(strcmp(cwd, home) == 0 && trail_at < trail_n - 1);
    on_trail(NULL, (void *)(intptr_t)1);
    FCHECK(strcmp(strrchr(cwd, '/'), "/fav") == 0 && trail_at == trail_n - 1);
    chdir(home), show();
    FCHECK(trail_at == trail_n - 1);
    again();
    select_name("fav.txt");
    on_action(ACT_FAVORITE, NULL); // no folder
    FCHECK(vui_modal_window() != NULL && shown.n == usual_ones && access(file, F_OK) != 0);
    if (vui_modal_window())
        vui_window_close(vui_modal_window());
    select_name("fav");
    on_action(ACT_FAVORITE, NULL), on_action(ACT_FAVORITE, NULL); // once
    FCHECK(place_is(n, "fav") && shown.n == usual_ones + 1 && place_is(usual_ones, _("Computer")));
    vui_update(files_win);
    snprintf(path, sizeof(path), "%s/fav/in\n%s/fav.txt", home, home); // dropped under the places
    vui_drag_start(files_win, "", path);
    on_drop(files_win, places->x + 20, places->y + 1 + 30 * (place_row(shown.n - 1) + 1) + 10, NULL);
    FCHECK(place_is(n + 1, "in") && shown.n == usual_ones + 2 && access("fav/in", F_OK) == 0 && jobs == 0);
    // a right click does not open the place; what the menu says goes away
    char was[PATH_MAX];
    strcpy(was, cwd);
    vui_update(files_win);
    struct vui_event right = { .type = VUI_POINTER_DOWN, .button = 1, .x = places->x + 20, .y = places->y + 1 + 30 * place_row(shown.n - 1) + 10, .clicks = 1 };
    places->ops->event(places, &right);
    FCHECK(strcmp(cwd, was) == 0 && strcmp(picked, "/") == 0);
    on_place_menu(0, NULL);
    FCHECK(shown.n == usual_ones + 1 && !place_is(usual_ones, _("Computer")) && place_is(n, "fav"));
    // renamed here they follow, deleted they are gone
    ask_name("Rename", "fav", "best");
    name_given(name_box, name_box->win);
    snprintf(path, sizeof(path), "%s/best/in", home);
    FCHECK(place_is(n, "best") && strcmp(shown.path[n + 1], path) == 0);
    rmdir("best/in"), look_again(files_win, NULL);
    FCHECK(shown.n == usual_ones && place_is(n, "best"));
    mkdir("best/in", 0755), look_again(files_win, NULL); // not back by itself
    FCHECK(shown.n == usual_ones);
    snprintf(path, sizeof(path), "%s/nowhere/x", home); // its folder is away: kept in the file, not shown
    bool own;
    struct paths p = favorites_read(&own);
    paths_add(&p, path), paths_add(&p, "/media/stick"), favorites_write(&p), paths_free(&p);
    places_load();
    p = favorites_read(&own);
    FCHECK(own && shown.n == usual_ones && p.n == usual_ones + 2);
    paths_free(&p);
    while (shown.n)
    {
        snprintf(path, sizeof(path), "%s", shown.path[0]);
        favorite_remove(path);
    }
    FCHECK(vui_list_count(places) == 0 && access(file, F_OK) == 0); // none is a choice too
    favorites_reset(NULL);
    FCHECK(shown.n == usual_ones && access(file, F_OK) != 0 && place_is(usual_ones - 1, _("Computer")));
    trash_remove_tree("best"), unlink("fav.txt");
    again();
    return bad;
}

static int test_net(void) // in rows, in tiles, and a folder longer than the window
{
    int bad = 0;
    char name[40];
    FCHECK(mkdir("net", 0755) == 0 && chdir("net") == 0);
    for (int i = 0; i < 60; i++)
        snprintf(name, sizeof(name), "n%02d", i), close(creat(name, 0644));
    as_grid = false;
    show();
    vui_update(files_win);
    int blank = vui_rtl() ? view->x + 20 : view->x + view->w - 20, y0 = view->y + 1, seen = rows_shown();
    point(VUI_POINTER_DOWN, blank, y0 + ROW_H + 10); // beside a name: a click selects the row, a drag the ones it touches
    FCHECK(only() == 1);
    point(VUI_POINTER_MOVE, blank - 2, y0 + ROW_H + 12);
    FCHECK(!net.on);
    point(VUI_POINTER_MOVE, blank - 40, y0 + 3 * ROW_H + 10);
    vui_update(files_win); // drawn
    FCHECK(net.on && selected() == 3 && ents[1].sel && ents[3].sel);
    point(VUI_POINTER_MOVE, blank - 40, y0 + 5);
    FCHECK(selected() == 2 && ents[0].sel && ents[1].sel);
    point(VUI_POINTER_MOVE, blank - 40, view->y + view->h + 30); // below: it scrolls, what is above stays in the net
    for (int i = 0; i < 60; i++)
        net_scroll(files_win, NULL);
    FCHECK(top_row == 60 - seen && selected() == 59 && !ents[0].sel && ents[59].sel);
    point(VUI_POINTER_MOVE, blank - 40, view->y - 30);
    for (int i = 0; i < 60; i++)
        net_scroll(files_win, NULL);
    FCHECK(top_row == 0 && selected() == 2);
    point(VUI_POINTER_UP, blank - 40, view->y - 30);
    FCHECK(!net.on && selected() == 2);
    point(VUI_POINTER_MOVE, blank, y0 + 5 * ROW_H); // the button is up
    FCHECK(selected() == 2);
    snprintf(grabbed, sizeof(grabbed), "none");
    point(VUI_POINTER_DOWN, vui_rtl() ? view->x + view->w - 40 : view->x + 40, y0 + 4 * ROW_H + 10); // on a name: it is dragged
    point(VUI_POINTER_MOVE, view->x + view->w / 2, y0 + 7 * ROW_H);
    FCHECK(!net.on && only() == 4 && strcmp(grabbed, "n04") == 0);
    point(VUI_POINTER_UP, blank, y0);
    as_grid = true;
    vui_changed(view), vui_update(files_win);
    int n = cols();
    point(VUI_POINTER_DOWN, view->x + 4, y0 + 2); // the corner between the tiles, to the middle of the second row's second
    point(VUI_POINTER_MOVE, view->x + 1 + TILE_W * 3 / 2, y0 + TILE_H * 3 / 2);
    vui_update(files_win);
    FCHECK(n > 2 && selected() == 4 && ents[0].sel && ents[1].sel && ents[n].sel && ents[n + 1].sel);
    point(VUI_POINTER_UP, view->x, y0);
    as_grid = false;
    FCHECK(chdir("..") == 0 && trash_remove_tree("net") == 0);
    show();
    return bad;
}

static void archive_ends(void) // vui_run runs only once in a window, and test_copying has had it
{
    while (wait(NULL) > 0)
        ;
    jobs = 0;
    again();
}

static int test_archives(const char *home) // Compress and Extract, with names that bsdtar or a shell could take for something else
{
    int bad = 0;
    static const char *const names[] = { "@at.txt", "-C", "P\u0159\u00edli\u0161 \u65e5\u672c.txt" };
    char out[80], text[8] = "";
    FCHECK(mkdir("zips", 0755) == 0 && chdir("zips") == 0);
    mkdir("in", 0755);
    for (int i = 0; i < 3; i++)
    {
        char path[80];
        snprintf(path, sizeof(path), "%s%s", i == 1 ? "in/" : "", names[i]);
        FILE *f = fopen(path, "w");
        if (f)
            fputs("zipped", f), fclose(f);
    }
    show();
    press(files_win, 30, 'a', true);
    on_action(ACT_UNPACK, NULL);
    FCHECK(jobs == 0 && vui_modal_window() != NULL); // no archives
    if (vui_modal_window())
        vui_window_close(vui_modal_window());
    on_action(ACT_COMPRESS, NULL);
    FCHECK(jobs == 1);
    archive_ends();
    select_name("Archive.zip");
    FCHECK(only() >= 0);
    for (int i = 0; i < 2; i++) // the second one gets a number
    {
        on_action(ACT_UNPACK, NULL);
        archive_ends();
    }
    FCHECK(access("Archive/@at.txt", F_OK) == 0 && access("Archive/in/-C", F_OK) == 0 && access("Archive (2)/in/-C", F_OK) == 0);
    snprintf(out, sizeof(out), "Archive/%s", names[2]);
    FILE *f = fopen(out, "r");
    FCHECK(f && fgets(text, sizeof(text), f) && strcmp(text, "zipped") == 0);
    if (f)
        fclose(f);
    select_name("in");
    on_action(ACT_COMPRESS, NULL);
    archive_ends();
    FCHECK(access("in.zip", F_OK) == 0);
    f = fopen("broken.zip", "w");
    if (f)
        fputs("no archive", f), fclose(f);
    again();
    select_name("broken.zip");
    on_action(ACT_UNPACK, NULL);
    archive_ends();
    FCHECK(access("broken.zip", F_OK) == 0 && access("broken", F_OK) != 0); // no folder is left
    FCHECK(chdir(home) == 0);
    trash_remove_tree("zips");
    show();
    return bad;
}

static int test_copying(const char *home) // the keys, a real child, and the names it gives
{
    int bad = 0;
    struct stat st;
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

static bool cell_is(const char *name, int cell)
{
    for (int i = 0; i < nents; i++)
        if (strcmp(ents[i].name, name) == 0)
            return ents[i].cell == cell;
    return false;
}

static void drop_on(int cell, const char *path)
{
    int x, y;
    cell_xy(cell, &x, &y);
    vui_drag_start(files_win, "", path);
    on_drop(files_win, x + TILE_W / 2, y + TILE_H / 2, NULL);
}

static int test_desktop(const char *home) // files --desktop --selftest, run by wm with an empty home
{
    int bad = 0, x, y;
    char path[PATH_MAX], name[40];
    vui_update(files_win); // laid out
    int all = desk_cells(), rows = desk_rows();
    FCHECK(all > 40 && rows > 4);
    close(creat("b.txt", 0644)), close(creat("c.txt", 0644)), mkdir("a folder", 0755);
    again();
    FCHECK(nents == 3 && cell_is("a folder", 0) && cell_is("b.txt", 1) && cell_is("c.txt", 2));
    close(creat("late.txt", 0644)), look_again(files_win, NULL); // in the second in which the folder was read
    FCHECK(nents == 4 && cell_is("late.txt", 3));
    unlink("late.txt"), look_again(files_win, NULL);
    FCHECK(nents == 3);
    snprintf(path, sizeof(path), "%s/b.txt", cwd);
    drop_on(10, path); // moved; the others stay, and so does what comes: the first free cell
    FCHECK(cell_is("a folder", 0) && cell_is("b.txt", 10) && cell_is("c.txt", 2));
    drop_on(2, path); // taken: beside it
    FCHECK(cell_is("c.txt", 2) && (cell_is("b.txt", 1) || cell_is("b.txt", 3)));
    drop_on(10, path);
    FCHECK(trash_remove_tree("c.txt") == 0);
    again();
    close(creat("0.txt", 0644)); // it would be the first if they were sorted
    again();
    FCHECK(cell_is("0.txt", 1) && cell_is("a folder", 0) && cell_is("b.txt", 10));
    // two together keep their places to each other
    for (int i = 0; i < nents; i++)
        ents[i].sel = !ents[i].dir;
    char *both = selected_paths();
    strcpy(grabbed, "0.txt");
    drop_on(3, both);
    free(both);
    FCHECK(cell_is("0.txt", 3) && cell_is("b.txt", 12));
    // a rename keeps the cell, and all of it is in the file
    ask_name("Rename", "b.txt", "z.txt");
    name_given(name_box, name_box->win);
    FCHECK(cell_is("z.txt", 12) && access("z.txt", F_OK) == 0);
    for (int i = 0; i < nspots; i++)
        free(spots[i].name);
    nspots = 0;
    spots_load();
    again();
    FCHECK(nspots == 3 && cell_is("z.txt", 12) && cell_is("0.txt", 3) && cell_is("a folder", 0));
    // a cell outside this screen is kept, the icon shown in another
    spot_set("z.txt", 99, 1);
    again();
    FCHECK(cell_is("z.txt", 1) && spot_of("z.txt") && spot_of("z.txt")->c == 99);
    // a click selects, one beside them none; the arrows go by the places
    cell_xy(3, &x, &y);
    struct vui_event e = { .type = VUI_POINTER_DOWN, .x = x + 50, .y = y + 40, .clicks = 1 };
    view_event(view, &e);
    e.type = VUI_POINTER_UP;
    view_event(view, &e);
    FCHECK(only() >= 0 && strcmp(ents[only()].name, "0.txt") == 0);
    press(files_win, 103, 0, false); // up
    FCHECK(only() >= 0 && strcmp(ents[only()].name, "z.txt") == 0);
    cell_xy(20, &x, &y);
    e = (struct vui_event){ .type = VUI_POINTER_DOWN, .x = x + 50, .y = y + 40, .clicks = 1 };
    view_event(view, &e);
    FCHECK(selected() == 0);
    // the net, from there over the first column's icons
    int x1, y1;
    cell_xy(0, &x1, &y1);
    e.type = VUI_POINTER_MOVE, e.x = x1 + TILE_W / 2, e.y = y1 + TILE_H / 2;
    view_event(view, &e);
    vui_update(files_win);
    FCHECK(net.on && selected() == nents && nents == 3);
    e.y = y1 + TILE_H + TILE_H / 2; // not the first one
    view_event(view, &e);
    FCHECK(selected() == (y + 40 > y1 + TILE_H ? 2 : 3));
    e.type = VUI_POINTER_UP;
    view_event(view, &e);
    FCHECK(!net.on);
    select_only(-1);
    // from another folder: to the cell under the pointer; onto a folder: into it
    snprintf(path, sizeof(path), "%s/from.txt", home);
    close(creat(path, 0644));
    drop_on(20, path);
    FCHECK(jobs == 1);
    vui_timer(files_win, 50, true, when_copied, NULL);
    vui_run(files_win);
    FCHECK(cell_is("from.txt", 20) && access(path, F_OK) != 0);
    snprintf(path, sizeof(path), "%s/from.txt", cwd);
    drop_on(0, path);
    for (int t = 0; t < 100 && access("a folder/from.txt", F_OK) != 0; t++)
        usleep(50000);
    FCHECK(access("a folder/from.txt", F_OK) == 0 && access("from.txt", F_OK) != 0);
    select_name("0.txt");
    on_action(ACT_TRASH, NULL);
    snprintf(path, sizeof(path), "%s/.trash/0.txt", home);
    FCHECK(access("0.txt", F_OK) != 0 && access(path, F_OK) == 0 && cell_is("a folder", 0));
    // apps: links by the pointer, one for each app; an installed bundle stays where it is; the other files still come
    char hello[] = "/Applications/Hello.app";
    drop_on(20, "app:calc\napp:edit\napp:no-such-app");
    int calc = nents, edit = nents, bundle = nents, plain = nents;
    #define FIND(var, test) for (var = 0; var < nents && !(test); var++)
    FIND(calc, ents[calc].app && strcmp(ents[calc].app->file, "calc") == 0);
    FIND(edit, ents[edit].app && strcmp(ents[edit].app->file, "edit") == 0);
    FCHECK(nents == 4 && calc < nents && edit < nents && (ents[calc].cell == 20 || ents[edit].cell == 20)
           && (abs(ents[calc].cell - ents[edit].cell) == 1 || abs(ents[calc].cell - ents[edit].cell) == rows));
    FCHECK(calc < nents && readlink(ents[calc].name, path, sizeof(path)) == (ssize_t)strlen(APPS "/calc"));
    snprintf(path, sizeof(path), "%s/plain.txt", home);
    close(creat(path, 0644));
    char mixed[PATH_MAX + 64];
    snprintf(mixed, sizeof(mixed), "%s\n%s\napp:calc", hello, path);
    drop_on(25, mixed);
    for (int t = 0; t < 100 && access(path, F_OK) == 0; t++)
        usleep(50000);
    again();
    FIND(calc, ents[calc].app && strcmp(ents[calc].app->file, "calc") == 0);
    FIND(bundle, ents[bundle].app && strcmp(ents[bundle].app->file, hello) == 0);
    FIND(plain, strcmp(ents[plain].name, "plain.txt") == 0);
    FCHECK(nents == 6 && calc < nents && bundle < nents && plain < nents && access("/Applications/Hello.app/Info", R_OK) == 0);
    FCHECK(abs(ents[bundle].cell - 25) <= rows && abs(ents[calc].cell - 25) <= rows && !ents[bundle].dir);
    drop_on(0, "app:calc"); // into a folder
    FIND(calc, ents[calc].app && strcmp(ents[calc].app->file, "calc") == 0);
    snprintf(path, sizeof(path), "a folder/%s", calc < nents ? ents[calc].name : "");
    FCHECK(nents == 6 && app_link(path) >= 0);
    snprintf(path, sizeof(path), "%s", bundle < nents ? ents[bundle].name : ""); // to the trash goes the link
    select_name(path);
    on_action(ACT_TRASH, NULL);
    FCHECK(access(path, F_OK) != 0 && access("/Applications/Hello.app/Info", R_OK) == 0);
    for (int i = nents - 1; i >= 0; i--)
        if (ents[i].app || strcmp(ents[i].name, "plain.txt") == 0)
            unlink(ents[i].name);
    again();
    // more than there are cells
    for (int i = 0; i < all; i++)
        snprintf(name, sizeof(name), "many%d", i), close(creat(name, 0644));
    again();
    int shown = 0;
    for (int i = 0; i < nents; i++)
        shown += ents[i].cell >= 0 && ents[i].cell < all - 1;
    FCHECK(nents == all + 2 && more == 3 && shown == all - 1);
    // a new file is empty, and the next one gets another name
    struct stat st;
    on_action(ACT_NEW_FILE, NULL);
    name_given(name_box, name_box->win);
    FCHECK(stat(_("New file.txt"), &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 0);
    on_action(ACT_NEW_FILE, NULL);
    FCHECK(strcmp(vui_textbox_text(name_box), _("New file.txt")) != 0);
    vui_quit(name_box->win);
    vui_update(files_win);
    return bad;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--desktop") == 0)
    {
        const char *home = getenv("HOME");
        snprintf(cwd, sizeof(cwd), "%s/Desktop", home ? home : "");
        mkdir(cwd, 0755);
        if (home == NULL || chdir(cwd) != 0 || (files_win = vui_window_new(_("Desktop"), 0, 0)) == NULL)
            return 1;
        desk = true;
        vui_window_desktop(files_win);
        vui_box_set(vui_root(files_win), 0, 0);
        view = calloc(1, sizeof(vui_widget));
        vui_widget_init(view, vui_root(files_win), &view_ops);
        view->flags |= VUI_FOCUSABLE | VUI_EXPAND;
        vui_name(view, _("Desktop"));
        vui_on_drop(files_win, on_drop, NULL);
        panel_menu();
        spots_load();
        show();
        vui_focus(view);
        vui_timer(files_win, 1000, true, look_again, NULL);
        if (argc > 2 && strcmp(argv[2], "--selftest") == 0)
        {
            int bad = test_desktop(home);
            close(creat("/tmp/deskhome/done", 0644));
            printf(bad ? "desktop-selftest: %d bad\n" : "desktop-selftest: ok\n", bad);
            return bad != 0;
        }
        return vui_run(files_win);
    }
    if (argc > 1 && strcmp(argv[1], "--desktop-wait") == 0) // make test: wm does not go on for a desktop alone
    {
        for (int i = 0; i < 600 && access("/tmp/deskhome/done", F_OK) != 0; i++)
            usleep(100000);
        return 0;
    }
    bool test = argc > 1 && strcmp(argv[1], "--selftest") == 0;
    vui_window *win = vui_window_new(_("Files"), 760, 480);
    if (win == NULL)
        return 1;
    const char *home = getenv("HOME");
    if (test && argc > 2)
        setenv("HOME", home = argv[2], 1);
    if ((test || argc < 2 || chdir(argv[1]) != 0) && home && chdir(home) != 0)
        chdir("/");
    vui_widget *bar = vui_toolbar(win), *root = vui_root(win);
    back_button = vui_tool(bar, _("Back"), "left", on_trail, (void *)(intptr_t)-1);
    forward_button = vui_tool(bar, _("Forward"), "right", on_trail, (void *)(intptr_t)1);
    path_bar = vui_pathbar(bar, false, on_path, NULL);
    vui_tool(bar, _("List"), "list", on_view, NULL);
    vui_tool(bar, _("Actions"), "more", on_actions, NULL);
    vui_gap(bar, 20); // where the window can be taken to drag it
    vui_widget *body = vui_hbox(root);
    vui_box_set(root, 0, 0);
    vui_box_set(body, 0, 0);
    vui_expand(body);
    places = vui_list(body, 14, on_place, NULL);
    vui_list_sidebar(places);
    static struct vui_ops places_ops;
    list_ops = places->ops, places_ops = *list_ops, places_ops.event = places_event;
    places->ops = &places_ops;
    places_load();
    vui_widget *right = vui_vbox(body);
    vui_box_set(right, 8, 4);
    vui_expand(right);
    view = calloc(1, sizeof(vui_widget));
    vui_widget_init(view, right, &view_ops);
    view->flags |= VUI_FOCUSABLE | VUI_EXPAND;
    vui_name(view, _("Files"));
    status = vui_label(right, "");
    vui_label_look(status, VUI_SMALL, VUI_COLOUR(text_secondary));
    vui_label_centre(status);
    files_win = win;
    panel_menu();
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
                  && !make_thumb(&ents[bad]) && shown.n >= 2 && strcmp(vui_list_item(places, place_row(shown.n - 1)), _("Computer")) == 0;
        bool japanese = false; // M39a: a file with a Japanese name shows (its tile, its glyphs)
        for (int i = 0; i < nents; i++)
            japanese |= strcmp(ents[i].name, "\u65e5\u672c\u8a9e.txt") == 0 && vui_text_covered(ents[i].name);
        ok = ok && japanese;
        // M53d: this folder in its backup, and a file from there back (DIR/.config/vsvc/backup says where they are)
        char want[PATH_MAX];
        show_backups();
        snprintf(want, sizeof(want), "%s/2027-01-15-080000", backup_dest);
        ok = ok && backup_dest[0] && strcmp(cwd, want) == 0;
        select_name("lost.txt");
        restore_selected();
        snprintf(want, sizeof(want), "%s/lost.txt", home);
        ok = ok && access(want, F_OK) == 0 && chdir(home) == 0;
        show();
        ok = test_path(getenv("HOME")) == 0 && ok;
        ok = test_favorites(getenv("HOME")) == 0 && ok;
        ok = test_net() == 0 && ok;
        ok = test_copying(getenv("HOME")) == 0 && ok; // not cwd, which changes
        ok = test_archives(getenv("HOME")) == 0 && ok;
        printf(ok ? "files-selftest: ok\n" : "files-selftest: good %d bad %d places %d\n", good, bad, shown.n);
        return !ok;
    }
    return vui_run(win);
}
