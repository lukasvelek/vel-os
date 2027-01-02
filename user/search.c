// search (M53d): finds programs, settings, files and folders by name, and documents by the words in them, and offers to look on the
// web. Alt+Space opens it over the desktop (wm runs `search --overlay`); as a program it is a window. The results follow the
// field, the best match first; the arrows pick one, Enter or a double click opens it; a program,
// file or folder can be dragged out, to the dock or Files. Files and words come from the indexes
// indexd keeps (~/.cache/index and index-text); nothing goes to the network before the web's row is opened.
// `search --apps` (the dock's last tile, Super+A) fills the screen with all the programs instead: typing finds one of them by name.
// `search TEXT` prints the files that match instead. Upper and lower case are the same; a document matches when it has all the
// words, or the beginnings or parts of them.
#define _GNU_SOURCE
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <velos/theme.h>
#include <velos/vui.h>
#include "apps.h"
#include "fold.h"

#define SHOWN 50
#define WEB "https://lite.duckduckgo.com/lite/?q=" // plain HTML, which NetSurf shows well

// better ones first, where the names match equally well
enum kind { APP, SETTING, FILE_NAME, FILE_TEXT, WEB_PAGE };
// how a name matches; a match in a document's text, and the web, come after all of them
enum { EXACT, START, WORD, INSIDE, IN_TEXT, ON_WEB, NO_MATCH };

struct hit
{
    int match;
    enum kind kind;
    int order;       // among equals: the recently used programs first
    char *name;      // shown
    char *what;      // to open: an app's command, a settings row's name, a path, an address
    const char *icon;
};

static vui_window *win;
static vui_widget *field, *list;
static struct hit hits[SHOWN + 1]; // the list's rows; one more for the web
static int nhits, timer;
static bool overlay;
static struct setting { char arg[96], name[160], section[64]; } settings[96];
static int nsettings;

static FILE *index_file(const char *name)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/.cache/%s", getenv("HOME") ? getenv("HOME") : "", name);
    return fopen(path, "r");
}

static const char *base(const char *path)
{
    return strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
}

// text is folded
static int name_match(const char *name, const char *text)
{
    char folded[NAME_MAX * 2];
    fold(folded, sizeof(folded), name);
    int best = NO_MATCH;
    for (const char *at = folded; best > WORD && (at = strstr(at, text)) != NULL; at++)
    {
        int m = at == folded ? (at[strlen(text)] == '\0' ? EXACT : START) : strchr(" -_.(", at[-1]) ? WORD : INSIDE;
        best = m < best ? m : best;
    }
    return best;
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

// what was typed, folded, without the spaces around it; false: nothing
static bool typed(char *text, size_t size, const char *what)
{
    fold(text, size, what + strspn(what, " "));
    size_t n = strlen(text);
    while (n > 0 && text[n - 1] == ' ')
        text[--n] = '\0';
    return n > 0;
}

// calls found(path, how it matches) for the files that match text, until it returns false
// shortcut: the indexes are read from the disk (or its cache) for every search; keep them in memory when that is slow
static void find_files(const char *text, bool (*found)(const char *, int))
{
    char path[PATH_MAX];
    bool more = true;
    FILE *f = index_file("index");
    while (f != NULL && more && fgets(path, sizeof(path), f) != NULL)
    {
        path[strcspn(path, "\n")] = '\0';
        int m = name_match(base(path), text);
        if (m != NO_MATCH)
            more = found(path, m);
    }
    if (f != NULL)
        fclose(f);
    f = strlen(text) < 3 ? NULL : index_file("index-text"); // two letters are in nearly every document
    char *line = NULL;
    size_t cap = 0;
    while (f != NULL && more && fgets(path, sizeof(path), f) != NULL && getline(&line, &cap, f) > 0)
    {
        path[strcspn(path, "\n")] = '\0';
        if (name_match(base(path), text) == NO_MATCH && in_words(line, text))
            more = found(path, IN_TEXT);
    }
    free(line);
    if (f != NULL)
        fclose(f);
}

static int printed;

static bool print(const char *path, int match)
{
    (void)match;
    puts(path);
    printed++;
    return true;
}

static int compare(const struct hit *a, const struct hit *b)
{
    if (a->match != b->match)
        return a->match - b->match;
    if (a->kind != b->kind)
        return (int)a->kind - (int)b->kind;
    if (a->order != b->order)
        return a->order - b->order;
    return (int)strlen(a->name) - (int)strlen(b->name);
}

// puts a copy of h in its place; the worst one falls off a full list
static void add_hit(struct hit h)
{
    int at = nhits;
    while (at > 0 && compare(&h, &hits[at - 1]) < 0)
        at--;
    if (at == SHOWN)
        return;
    if (nhits == SHOWN)
        nhits--, free(hits[nhits].name), free(hits[nhits].what);
    memmove(&hits[at + 1], &hits[at], (size_t)(nhits - at) * sizeof(hits[0]));
    h.name = strdup(h.name);
    h.what = strdup(h.what);
    if (h.name == NULL || h.what == NULL)
        abort();
    hits[at] = h;
    nhits++;
}

static int in_text; // how many of those were found

static bool add_file(const char *path, int match)
{
    add_hit((struct hit){ .match = match, .kind = match == IN_TEXT ? FILE_TEXT : FILE_NAME, .name = (char *)base(path), .what = (char *)path });
    return match != IN_TEXT || ++in_text < SHOWN;
}

// the programs, and the settings from the program that has them (settings --rows)
static void load_names(void)
{
    load_apps();
    char line[sizeof(struct setting)];
    FILE *f = popen("/bin/settings --rows", "r");
    while (f != NULL && nsettings < (int)(sizeof(settings) / sizeof(settings[0])) && fgets(line, sizeof(line), f) != NULL)
    {
        line[strcspn(line, "\n")] = '\0';
        char *name = strchr(line, '\t'), *section = name ? strchr(name + 1, '\t') : NULL;
        if (section == NULL)
            continue;
        *name++ = *section++ = '\0';
        struct setting *s = &settings[nsettings++];
        snprintf(s->arg, sizeof(s->arg), "%s", line);
        snprintf(s->name, sizeof(s->name), "%s", name);
        snprintf(s->section, sizeof(s->section), "%s", section);
    }
    if (f != NULL)
        pclose(f);
}

static void add_web(const char *what)
{
    int browser = 0;
    while (browser < napps && strcmp(apps[browser].file, "browser") != 0)
        browser++;
    if (browser == napps)
        return;
    char name[600], url[sizeof(WEB) + 3 * 512] = WEB, cmd[sizeof(apps[0].exec) + sizeof(url) + 1];
    size_t n = strlen(url);
    for (const unsigned char *p = (const unsigned char *)what; *p && n + 4 < sizeof(url); p++)
        n += (size_t)snprintf(url + n, sizeof(url) - n, "%%%02X", *p);
    snprintf(cmd, sizeof(cmd), "%s %s", apps[browser].exec, url);
    snprintf(name, sizeof(name), _("Search the web for \"%s\""), what);
    hits[nhits++] = (struct hit){ .match = ON_WEB, .kind = WEB_PAGE, .name = strdup(name), .what = strdup(cmd), .icon = "browser" };
}

static void find_all(const char *what)
{
    static bool loaded;
    char text[512];
    while (nhits > 0)
        nhits--, free(hits[nhits].name), free(hits[nhits].what);
    if (!typed(text, sizeof(text), what))
        return;
    if (!loaded)
        load_names(), loaded = true;
    int recent[5], nrecent = recent_apps(recent);
    for (int i = 0; i < napps; i++)
    {
        int m = name_match(_(apps[i].name), text), order = 0;
        int file = apps[i].file[0] == '/' ? NO_MATCH : name_match(apps[i].file, text); // a bundle's is a path
        m = file < m ? file : m;
        while (order < nrecent && recent[order] != i)
            order++;
        if (m != NO_MATCH)
            add_hit((struct hit){ .match = m, .kind = APP, .order = order, .name = (char *)_(apps[i].name), .what = apps[i].exec, .icon = apps[i].file });
    }
    for (int i = 0; i < nsettings; i++)
    {
        int m = name_match(settings[i].name, text);
        m = m == EXACT ? START : m; // "disk": Disk utility comes before the row Disk
        char name[256];
        snprintf(name, sizeof(name), settings[i].section[0] ? "%s \u2014 %s" : "%s", settings[i].name, settings[i].section);
        if (m != NO_MATCH)
            add_hit((struct hit){ .match = m, .kind = SETTING, .name = name, .what = settings[i].arg, .icon = "settings" });
    }
    in_text = 0;
    find_files(text, add_file);
    add_web(what);
}

// "letter.odt - ~/Documents": the name first, as a long path is cut off at its end
static void file_row(char *row, size_t size, const struct hit *h)
{
    const char *home = getenv("HOME") ? getenv("HOME") : "";
    size_t len = strlen(home);
    bool mine = len > 1 && strncmp(h->what, home, len) == 0 && h->what[len] == '/';
    char line[PATH_MAX + NAME_MAX + 8];
    snprintf(line, sizeof(line), "%s \u2014 %s%.*s", h->name, mine ? "~" : "", (int)(base(h->what) - h->what - (mine ? len : 0) - 1), h->what + (mine ? len : 0));
    snprintf(row, size, h->kind == FILE_TEXT ? _("%s (in the text)") : "%s", line);
}

static void show(vui_window *w, void *ctx)
{
    (void)w, (void)ctx;
    timer = 0;
    find_all(vui_textbox_text(field));
    vui_list_clear(list);
    for (int i = 0; i < nhits; i++)
    {
        struct hit *h = &hits[i];
        char row[PATH_MAX + NAME_MAX + 64];
        struct stat st;
        if (h->kind == FILE_NAME || h->kind == FILE_TEXT)
        {
            file_row(row, sizeof(row), h);
            h->icon = stat(h->what, &st) == 0 && S_ISDIR(st.st_mode) ? "folder" : "edit";
        }
        vui_list_icon(list, vui_list_add(list, h->kind == FILE_NAME || h->kind == FILE_TEXT ? row : h->name), h->icon);
    }
    if (nhits > 0)
        vui_list_select(list, 0);
    bool hide = overlay && nhits == 0;
    if (hide != ((list->flags & VUI_HIDDEN) != 0)) // the overlay is only the field until something is typed
    {
        list->flags ^= VUI_HIDDEN;
        vui_window_fit(win);
    }
    vui_changed(list);
}

static void on_change(vui_widget *w, void *ctx) // once the typing pauses
{
    (void)w, (void)ctx;
    if (timer > 0)
        vui_timer_cancel(win, timer);
    timer = vui_timer(win, 100, false, show, NULL);
}

static void on_open(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (timer > 0) // Enter came before the results of the last letters
    {
        vui_timer_cancel(win, timer);
        show(win, NULL);
    }
    int i = vui_list_selected(list);
    if (i < 0 || i >= nhits)
        return;
    char word[2 * sizeof(settings[0].arg)], cmd[sizeof(word) + 16];
    switch (hits[i].kind)
    {
    case APP:
    case WEB_PAGE: wm_spawn(hits[i].what); break;
    case SETTING:
        snprintf(cmd, sizeof(cmd), "settings %s", wm_quote(word, sizeof(word), hits[i].what));
        wm_spawn(cmd);
        break;
    case FILE_NAME:
    case FILE_TEXT: vui_open_file(hits[i].what); break;
    }
    if (overlay)
        vui_quit(win);
}

// what a dragged result is to the dock, Files and the editor: a program or a path; false: nothing to drag
static bool payload(char *out, size_t size, const struct hit *h)
{
    if (h->kind != APP && h->kind != FILE_NAME && h->kind != FILE_TEXT)
        return false;
    return snprintf(out, size, "%s%s", h->kind == APP ? "app:" : "", h->kind == APP ? h->icon : h->what) < (int)size;
}

static void on_drag(vui_widget *w, int i, void *ctx)
{
    (void)w, (void)ctx;
    char text[PATH_MAX];
    if (i >= 0 && i < nhits && payload(text, sizeof(text), &hits[i]))
        vui_drag_start(win, hits[i].name, text);
}

static void on_key(vui_window *w, const struct vui_event *e, void *ctx) // what the field has no use for
{
    (void)ctx;
    int i = vui_list_selected(list);
    if (e->key == VUI_KEY_ESC)
        vui_quit(w);
    else if (nhits > 0 && (e->key == VUI_KEY_DOWN || e->key == VUI_KEY_UP)) // round: up from the first is the web
        vui_list_select(list, (i + (e->key == VUI_KEY_DOWN ? 1 : nhits - 1)) % nhits);
}

// ---- all the programs: search --apps ----
#define DOCK_ROOM 76 // UI.md's dock zone
#define FIELD_W 320
#define MOST_COLS 6

static vui_widget *view; // all of the window: the field is in it
static int shown[MAX_APPS], nshown, at = -1, first_row; // the programs that match, in order; the one the keys are on, and the first row in sight
static int down = -1, down_x, down_y;                   // the one the left button went down on; -2: on none

static const char *app_name(int app) { return _(apps[app].name); }

// the next letter's place in the alphabet: accents count as in Czech, where only c, r, s and z with a caron are letters of their own
static int letter(const unsigned char **p)
{
    static const struct { uint32_t c; char base; bool own; } accents[] = {
        { 0xE1, 'a', false }, { 0xE9, 'e', false }, { 0x11B, 'e', false }, { 0xED, 'i', false }, { 0xF3, 'o', false }, { 0xFA, 'u', false }, { 0x16F, 'u', false }, { 0xFD, 'y', false }, { 0x10F, 'd', false },
        { 0x165, 't', false }, { 0x148, 'n', false }, { 0x10D, 'c', true }, { 0x159, 'r', true }, { 0x161, 's', true }, { 0x17E, 'z', true },
    };
    uint32_t c = fold_next(p, *p + strlen((const char *)*p));
    for (size_t i = 0; i < sizeof(accents) / sizeof(accents[0]); i++)
        if (accents[i].c == c)
            return accents[i].base * 2 + accents[i].own;
    return (int)c * 2;
}

static int by_shown_name(const char *a, const char *b)
{
    const unsigned char *p = (const unsigned char *)a, *q = (const unsigned char *)b;
    int x, y;
    do
        x = letter(&p), y = letter(&q);
    while (x == y && x != 0);
    return x - y;
}

static void without_accents(char *out, size_t size, const char *text) // and in lower case; what is neither ASCII nor Czech is left out
{
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p && n + 1 < size;)
    {
        int c = letter(&p) / 2;
        if (c < 128)
            out[n++] = (char)c;
    }
    out[n] = '\0';
}

static int app_match(int app, const char *text) // as it is typed, or without the accents
{
    char name[sizeof(apps[0].name) * 2], plain[512];
    int m = name_match(app_name(app), text);
    without_accents(name, sizeof(name), app_name(app));
    without_accents(plain, sizeof(plain), text);
    int other = plain[0] && strlen(plain) == strlen(text) ? name_match(name, plain) : NO_MATCH; // with accents typed, they count
    return other < m ? other : m;
}

static void find_apps(const char *what)
{
    static int match[MAX_APPS];
    char text[512];
    bool some = typed(text, sizeof(text), what);
    nshown = 0;
    for (int i = 0; i < napps; i++)
    {
        int m = 0, k = nshown;
        if (some)
        {
            int file = apps[i].file[0] == '/' ? NO_MATCH : name_match(apps[i].file, text);
            m = app_match(i, text);
            m = file < m ? file : m;
        }
        if (m == NO_MATCH)
            continue;
        for (; k > 0 && (m < match[k - 1] || (m == match[k - 1] && by_shown_name(app_name(i), app_name(shown[k - 1])) < 0)); k--)
            match[k] = match[k - 1], shown[k] = shown[k - 1];
        match[k] = m, shown[k] = i, nshown++;
    }
    at = some && nshown > 0 ? 0 : -1;
    first_row = 0;
}

// the grid's measures: smaller cells where three rows of the large ones have no room
struct grid { int x, y, cell_w, cell_h, icon, cols, rows; }; // rows: in sight
static struct grid grid(void)
{
    int top = field->y + field->h + 16, room = view->h - DOCK_ROOM - top;
    struct grid g = { .cell_w = 160, .cell_h = 144, .icon = 76 };
    if (room < 3 * g.cell_h)
        g.cell_w = 112, g.cell_h = 104, g.icon = 52;
    g.cols = (view->w - 16) / g.cell_w;
    g.cols = g.cols < 1 ? 1 : g.cols < MOST_COLS ? g.cols : MOST_COLS;
    g.rows = room / g.cell_h > 0 ? room / g.cell_h : 1;
    g.x = view->x + (view->w - g.cols * g.cell_w) / 2;
    int spare = room - g.rows * g.cell_h;
    g.y = top + (spare < 0 ? 0 : spare < 28 ? spare : 28);
    return g;
}

static void cell(const struct grid *g, int i, int *x, int *y)
{
    int col = i % g->cols;
    *x = g->x + (vui_rtl() ? g->cols - 1 - col : col) * g->cell_w;
    *y = g->y + (i / g->cols - first_row) * g->cell_h;
}

static int app_at(int x, int y) // in shown, or -1
{
    struct grid g = grid();
    for (int i = first_row * g.cols; i < nshown && i < (first_row + g.rows) * g.cols; i++)
    {
        int cx, cy;
        cell(&g, i, &cx, &cy);
        if (x >= cx && x < cx + g.cell_w && y >= cy && y < cy + g.cell_h)
            return i;
    }
    return -1;
}

static void view_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    vui_measure(field);
    *pw = *ph = 0; // the window has the screen's size
}

static void view_layout(vui_widget *w)
{
    vui_place(field, w->x + (w->w - FIELD_W) / 2, w->y + THEME_PANEL_H + (w->h < 600 ? 16 : 52), FIELD_W, field->ph);
}

static void view_draw(vui_widget *w)
{
    struct grid g = grid();
    const struct vel_theme *c = vui_palette();
    for (int i = first_row * g.cols; i < nshown && i < (first_row + g.rows) * g.cols; i++)
    {
        int x, y, room = g.cell_w - 12;
        cell(&g, i, &x, &y);
        if (i == at)
            vui_fill_round(w->win, x, y, g.cell_w, g.cell_h, 10, c->hover);
        int pad = (g.cell_h - g.icon - 12 - VUI_FONT_H) / 2, wide = vui_text_width(app_name(shown[i])), in = i == down ? 2 : 0;
        vui_app_icon(w->win, apps[shown[i]].file, x + (g.cell_w - g.icon) / 2 + in, y + pad + in, g.icon - 2 * in);
        vui_text_fit(w->win, VUI_NORMAL, x + (g.cell_w - (wide < room ? wide : room)) / 2, y + pad + g.icon + 12, app_name(shown[i]), room, c->text_strong);
    }
    if (nshown == 0)
    {
        const char *none = _("No app has that name");
        vui_text(w->win, w->x + (w->w - vui_text_width(none)) / 2, g.y + 40, none, c->text_strong);
    }
    int all = (nshown + g.cols - 1) / g.cols, tall = g.rows * g.cell_h;
    if (all > g.rows)
        vui_fill_round(w->win, vui_rtl() ? g.x - 10 : g.x + g.cols * g.cell_w + 4, g.y + tall * first_row / all, 6, tall * g.rows / all, 3, c->control_off);
}

static void scroll_to(int row)
{
    struct grid g = grid();
    int most = (nshown + g.cols - 1) / g.cols - g.rows;
    row = row < most ? row : most;
    first_row = row > 0 ? row : 0;
    vui_invalidate(view);
}

static void open_app(int i)
{
    if (i < 0 || i >= nshown)
        return;
    wm_spawn(apps[shown[i]].exec);
    vui_quit(win);
}

static int view_key(const struct vui_event *e)
{
    int cols = grid().cols, rows = grid().rows, side = vui_rtl() ? -1 : 1, to = at;
    switch (e->key)
    {
    case VUI_KEY_ESC: vui_quit(win); return 1;
    case VUI_KEY_ENTER: open_app(at); return 1;
    case VUI_KEY_LEFT: to -= side; break;
    case VUI_KEY_RIGHT: to += side; break;
    case VUI_KEY_HOME: to = 0; break;
    case VUI_KEY_END: to = nshown - 1; break;
    case VUI_KEY_DOWN: to = at < 0 ? 0 : at + cols < nshown ? at + cols : at / cols < (nshown - 1) / cols ? nshown - 1 : at; break;
    case VUI_KEY_UP: to = at - cols; break;
    default: // it is for the field
        vui_focus(field);
        return field->ops->event(field, e);
    }
    if (e->key == VUI_KEY_UP && to < 0) // above the first row is the field
    {
        vui_focus(field);
        at = vui_textbox_text(field)[0] && nshown > 0 ? 0 : -1;
        vui_invalidate(view);
        return 1;
    }
    if (to < 0 || to >= nshown)
        return 1;
    at = to;
    vui_focus(view);
    int row = at / cols;
    scroll_to(row < first_row ? row : row >= first_row + rows ? row - rows + 1 : first_row);
    vui_say(app_name(shown[at]), (int)strlen(app_name(shown[at])));
    return 1;
}

static int view_event(vui_widget *w, const struct vui_event *e)
{
    int i = e->type == VUI_KEY || e->type == VUI_SCROLL || e->type == VUI_POINTER_LEAVE ? -1 : app_at(e->x, e->y);
    if (e->type == VUI_KEY)
        return view_key(e);
    if (e->type == VUI_SCROLL)
        scroll_to(first_row - e->delta);
    else if (e->type == VUI_POINTER_DOWN && e->button == 0)
        down = i < 0 ? -2 : i, down_x = e->x, down_y = e->y, at = i < 0 ? at : i;
    else if (e->type == VUI_POINTER_UP && e->button == 0)
    {
        if (i >= 0 && i == down)
            open_app(i);
        else if (i < 0 && down == -2) // beside them
            vui_quit(win);
        down = -1;
    }
    else if (e->type == VUI_POINTER_MOVE && down >= 0 && (abs(e->x - down_x) >= 6 || abs(e->y - down_y) >= 6))
    {
        char text[sizeof(apps[0].file) + 4];
        snprintf(text, sizeof(text), "app:%s", apps[shown[down]].file);
        vui_drag_start(win, app_name(shown[down]), text);
        down = -3; // its release opens nothing and closes nothing
    }
    else if (e->type == VUI_POINTER_MOVE && down == -1 && i >= 0 && i != at)
        at = i;
    else
        return e->type != VUI_POINTER_MOVE && e->type != VUI_POINTER_LEAVE;
    vui_invalidate(w);
    return 1;
}

static const struct vui_ops view_ops = { view_measure, view_layout, view_draw, view_event, NULL };

static void on_apps_change(vui_widget *w, void *ctx)
{
    (void)ctx;
    find_apps(vui_textbox_text(w));
    vui_invalidate(view);
}

static void on_apps_enter(vui_widget *w, void *ctx) { (void)w, (void)ctx; open_app(at); }
static void on_apps_key(vui_window *w, const struct vui_event *e, void *ctx) { (void)w, (void)ctx; view_key(e); } // what the field has no use for

static int all_apps(void)
{
    win = vui_window_new(_("All apps"), 0, 0);
    if (win == NULL)
        return 1;
    vui_window_full(win);
    load_apps();
    vui_box_set(vui_root(win), 0, 0);
    view = calloc(1, sizeof(*view));
    if (view == NULL)
        return 1;
    vui_widget_init(view, vui_root(win), &view_ops);
    vui_expand(view);
    vui_name(view, _("All apps"));
    field = vui_textbox(view, 20);
    view->flags |= VUI_FOCUSABLE;
    vui_textbox_placeholder(field, _("Search apps"), true);
    vui_textbox_on_change(field, on_apps_change, NULL);
    vui_textbox_on_enter(field, on_apps_enter, NULL);
    vui_focus(field);
    find_apps("");
    vui_on_key(win, on_apps_key, NULL);
    return vui_run(win);
}

// search --selftest, run by wm (make test) with an index made for it: what comes first for a few searches
static int selftest(void)
{
    static const struct { const char *text; enum kind kind; const char *what, *dragged; } want[] = {
        { "calc", APP, "calc", "app:calc" },                             // a program before calcium.txt
        { "dark mode", SETTING, "Dark mode", NULL },
        { "Network", SETTING, "Network", NULL },                   // the section
        { "disk", APP, "diskuse", "app:diskuse" },                 // programs before the row of that very name
        { "disks", APP, "disks", "app:disks" },                    // by the name of its file
        { " my trip ", FILE_NAME, "/tmp/st/My trip", "/tmp/st/My trip" },        // the whole name before the start of another
        { "zebra", FILE_TEXT, "/tmp/st/plan.txt", "/tmp/st/plan.txt" },
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++)
    {
        find_all(want[i].text);
        if (nhits == 0 || hits[0].kind != want[i].kind || strcmp(hits[0].what, want[i].what) != 0)
            printf("search-selftest: '%s' found %d, first %s\n", want[i].text, nhits, nhits ? hits[0].what : "nothing"), bad++;
        char text[PATH_MAX];
        bool some = nhits > 0 && payload(text, sizeof(text), &hits[0]);
        if (some != (want[i].dragged != NULL) || (some && strcmp(text, want[i].dragged) != 0))
            printf("search-selftest: '%s' is dragged as %s\n", want[i].text, some ? text : "nothing"), bad++;
    }
    find_all("e"); // more than fit
    for (int i = 1; i < nhits; i++)
        bad += compare(&hits[i - 1], &hits[i]) > 0;
    find_all("");
    bad += nhits != 0;
    find_apps(""); // all of them, by the alphabet; then the best match first
    for (int i = 1; i < nshown; i++)
        bad += by_shown_name(app_name(shown[i - 1]), app_name(shown[i])) > 0;
    bad += nshown != napps || at != -1;
    find_apps("disk");
    if (nshown < 2 || at != 0 || strcmp(apps[shown[0]].file, "disks") == 0)
        printf("search-selftest: 'disk' finds %d apps\n", nshown), bad++;
    strcpy(apps[0].name, "Spr\u00e1va disk\u016f");
    if (app_match(0, "sprava disku") != EXACT || app_match(0, "spr\u00e1va") != START || app_match(0, "spr\u00e9va") != NO_MATCH)
        printf("search-selftest: accents\n"), bad++;
    find_apps("no such app");
    bad += nshown != 0 || at != -1;
    if (by_shown_name("\u010casova\u010d", "Cz") <= 0 || by_shown_name("\u010casova\u010d", "Da") >= 0 || by_shown_name("\u00dalohy", "Uz") >= 0)
        printf("search-selftest: the alphabet is wrong\n"), bad++;
    napps = 1; // a browser alone: the address
    strcpy(apps[0].file, "browser"), strcpy(apps[0].name, "Web"), strcpy(apps[0].exec, "b");
    find_all("a&b \u017e");
    if (nhits == 0 || strcmp(hits[nhits - 1].what, "b " WEB "%61%26%62%20%C5%BE") != 0)
        printf("search-selftest: the web's address is %s\n", nhits ? hits[nhits - 1].what : "missing"), bad++;
    printf(bad ? "search-selftest: %d FAILED\n" : "search-selftest: ok\n", bad);
    return bad != 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return selftest();
    if (argc == 2 && strcmp(argv[1], "--apps") == 0)
        return all_apps();
    overlay = argc == 2 && strcmp(argv[1], "--overlay") == 0;
    if (argc == 2 && !overlay)
    {
        char text[512];
        if (typed(text, sizeof(text), argv[1]))
            find_files(text, print);
        return printed ? 0 : 1;
    }
    win = vui_window_new(_("Search"), 560, 0);
    if (win == NULL)
        return 1;
    if (overlay)
        vui_window_overlay(win);
    vui_widget *root = vui_root(win);
    field = vui_textbox(root, 40);
    vui_textbox_placeholder(field, _("Search"), true);
    vui_textbox_on_change(field, on_change, NULL);
    vui_textbox_on_enter(field, on_open, NULL);
    list = vui_list(root, 12, NULL, NULL);
    vui_name(list, _("Search"));
    vui_list_on_activate(list, on_open, NULL);
    vui_list_on_drag(list, on_drag, NULL);
    if (overlay)
        list->flags |= VUI_HIDDEN;
    vui_on_key(win, on_key, NULL);
    return vui_run(win);
}
