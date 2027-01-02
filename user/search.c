// search (M53d): finds programs, settings, files and folders by name, and documents by the words in them, and offers to look on the
// web. Alt+Space opens it over the desktop (wm runs `search --overlay`); as a program it is a window. The results follow the
// field, the best match first; the arrows pick one, Enter or a double click opens it; a program,
// file or folder can be dragged out, to the dock or Files. Files and words come from the indexes
// indexd keeps (~/.cache/index and index-text); nothing goes to the network before the web's row is opened.
// `search TEXT` prints the files that match instead. Upper and lower case are the same; a document matches when it has all the
// words, or the beginnings or parts of them.
#define _GNU_SOURCE
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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
