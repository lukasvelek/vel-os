// Package store (M28g): the packages of the last index the service vpkg-index fetched (/var/cache/vpkg/index, every 6 hours),
// with what is installed and what has another version. The buttons run `vpkg ...` through vauth (M53c), which asks for the
// administrator password in a window. Every 2 seconds it looks whether the index or the installed packages have changed,
// so a finished install shows; an app a package puts in /usr/share/apps then appears in the panel.
#define _GNU_SOURCE // strcasestr
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <velos/vui.h>
#include <velos/wm.h>

#define MAX_PKGS 256

static vui_widget *list, *status, *system_status, *search, *install_button, *remove_button, *update_button;
static const char *index_path = "/var/cache/vpkg/index", *installed_dir = "/var/lib/vpkg";
enum { ABSENT, INSTALLED, OLDER };
static struct package { char name[64], version[64], desc[160]; int state; } pkgs[MAX_PKGS];
static int npkgs, rows[MAX_PKGS]; // rows: the package in each row of the list
static bool system_news;

static int state_of(const char *name, const char *version) // is it installed, and in this version?
{
    char path[160], line[300], have[64] = "";
    snprintf(path, sizeof(path), "%s/%s/PKGINFO", installed_dir, name);
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return ABSENT;
    while (fgets(line, sizeof(line), f) && sscanf(line, "version = %63s", have) != 1)
        ;
    fclose(f);
    return strcmp(have, version) == 0 ? INSTALLED : OLDER;
}

// M36c: what the vupdate-check service found (/var/cache/vupdate-check/result): "update available: N" or "up to date: N"
static const char *system_line(char *buf, size_t size)
{
    char line[64] = "";
    FILE *f = fopen("/var/cache/vupdate-check/result", "r");
    system_news = false;
    if (f == NULL || fgets(line, sizeof(line), f) == NULL)
        snprintf(buf, size, "%s", _("System: not checked yet"));
    else
    {
        line[strcspn(line, "\n")] = '\0';
        int version = 0;
        system_news = sscanf(line, "update available: %d", &version) == 1;
        if (system_news)
            snprintf(buf, size, _("System: version %d is available"), version);
        else
            snprintf(buf, size, "%s", strncmp(line, "up to date", 10) == 0 ? _("System: up to date") : line);
    }
    if (f)
        fclose(f);
    return buf;
}

static struct package *chosen(void)
{
    int i = vui_list_selected(list);
    return i >= 0 ? &pkgs[rows[i]] : NULL;
}

static void enable(void)
{
    const struct package *p = chosen();
    bool news = system_news;
    for (int i = 0; i < npkgs; i++)
        news |= pkgs[i].state == OLDER;
    bool system = p && strcmp(p->name, "base") == 0; // which only Update changes
    vui_enable(install_button, p && p->state != INSTALLED && !system);
    vui_enable(remove_button, p && p->state != ABSENT && !system);
    vui_enable(update_button, news);
}

static void read_index(void) // blocks of `key = value` lines, a blank line after each package
{
    FILE *f = fopen(index_path, "r");
    char line[300];
    struct package p = { 0 };
    npkgs = 0;
    while (f && npkgs < MAX_PKGS)
    {
        bool got = fgets(line, sizeof(line), f) != NULL;
        if (got)
            line[strcspn(line, "\n")] = '\0';
        if (got && line[0] != '\0')
        {
            sscanf(line, "name = %63s", p.name);
            sscanf(line, "version = %63s", p.version);
            if (strncmp(line, "desc = ", 7) == 0)
                snprintf(p.desc, sizeof(p.desc), "%s", line + 7);
            continue;
        }
        if (p.name[0])
        {
            p.state = state_of(p.name, p.version);
            pkgs[npkgs++] = p;
        }
        memset(&p, 0, sizeof(p));
        if (!got)
            break;
    }
    if (f)
        fclose(f);
}

static void show(void) // what the search finds; the selected package stays selected
{
    const char *want = vui_textbox_text(search);
    int keep = chosen() ? (int)(chosen() - pkgs) : -1, n = 0;
    vui_list_clear(list);
    for (int i = 0; i < npkgs; i++)
    {
        const struct package *p = &pkgs[i];
        if (want[0] && !strcasestr(p->name, want) && !strcasestr(p->desc, want))
            continue;
        char row[400];
        snprintf(row, sizeof(row), "%s\t%s\t%s\t%s", p->name, p->desc, p->version, p->state == INSTALLED ? _("Installed") : p->state == OLDER ? _("Update") : "");
        vui_list_icon(list, vui_list_add(list, row), p->state == ABSENT ? "store" : p->state == OLDER ? "update" : "check");
        rows[n] = i;
        if (i == keep)
            vui_list_select(list, n);
        n++;
    }
    char text[80];
    snprintf(text, sizeof(text), vui_trn("%d package", "%d packages", n), n);
    vui_label_set_text(status, npkgs ? text : _("The list comes by itself a moment after the start, when there is a network. Reload fetches it now."));
    enable();
}

static void look(vui_window *win, void *ctx)
{
    (void)win, (void)ctx;
    static struct timespec seen;
    struct stat index = { 0 };
    char sys[80];
    vui_label_set_text(system_status, system_line(sys, sizeof(sys)));
    stat(index_path, &index);
    bool news = memcmp(&seen, &index.st_mtim, sizeof(seen)) != 0;
    for (int i = 0; i < npkgs && !news; i++)
        news = state_of(pkgs[i].name, pkgs[i].version) != pkgs[i].state;
    if (!news && npkgs)
        return enable();
    seen = index.st_mtim;
    read_index();
    show();
}

static void run(const char *what, const char *name)
{
    char cmd[200];
    snprintf(cmd, sizeof(cmd), "vauth /bin/%s %s", what, name);
    wm_spawn(cmd);
}

static void on_search(vui_widget *w, void *ctx) { (void)w, (void)ctx; show(); }
static void on_select(vui_widget *w, void *ctx) { (void)w, (void)ctx; enable(); }
static void on_reload(vui_widget *w, void *ctx) { (void)w, (void)ctx; run("vpkg index", ""); }
static void on_install(vui_widget *w, void *ctx) { (void)w, (void)ctx; if (chosen()) run("vpkg install", chosen()->name); }
static void on_remove(vui_widget *w, void *ctx) { (void)w, (void)ctx; if (chosen()) run("vpkg remove", chosen()->name); }
static void on_update(vui_widget *w, void *ctx) { (void)w, (void)ctx; run(system_news ? "vupdate fetch" : "vpkg update", ""); } // the system goes first

static int selftest(vui_window *win)
{
    char dir[] = "/tmp/store-test-XXXXXX", path[3][64];
    bool ok = mkdtemp(dir) != NULL;
    snprintf(path[0], sizeof(path[0]), "%s/index", dir), snprintf(path[1], sizeof(path[1]), "%s/one", dir), snprintf(path[2], sizeof(path[2]), "%s/one/PKGINFO", dir);
    index_path = path[0], installed_dir = dir;
    for (int version = 1; version < 3; version++)
    {
        mkdir(path[1], 0755);
        FILE *f = fopen(path[2], "w"), *i = fopen(path[0], "w");
        if (f == NULL || i == NULL)
            return printf("store-selftest: no files\n"), 1;
        fprintf(f, "name = one\nversion = %d\n", version);
        fprintf(i, "name = one\nversion = 2\ndesc = The first\n\nname = two\nversion = 5\ndesc = Another\n\n");
        fclose(f), fclose(i);
        read_index(), show();
        vui_list_select(list, 0), enable();
        ok = ok && npkgs == 2 && pkgs[0].state == (version == 1 ? OLDER : INSTALLED) && pkgs[1].state == ABSENT && !(remove_button->flags & VUI_DISABLED)
             && !(install_button->flags & VUI_DISABLED) == (version == 1) && (system_news || !(update_button->flags & VUI_DISABLED) == (version == 1));
    }
    vui_textbox_set_text(search, "ANOTH");
    show();
    ok = ok && vui_list_count(list) == 1 && rows[0] == 1 && vui_list_selected(list) < 0 && (install_button->flags & VUI_DISABLED);
    vui_update(win);
    ok = ok && vui_cut_off(vui_root(win)) == 0;
    unlink(path[2]), rmdir(path[1]), unlink(path[0]), rmdir(dir);
    printf(ok ? "store-selftest: ok\n" : "store-selftest: FAILED\n");
    return !ok;
}

int main(int argc, char **argv)
{
    vui_window *win = vui_window_new(_("Store"), 720, 0);
    if (win == NULL)
        return 1;
    vui_widget *bar = vui_toolbar(win), *root = vui_root(win);
    vui_toolbar_title(bar);
    install_button = vui_tool(bar, _("Install"), "installer", on_install, NULL);
    remove_button = vui_tool(bar, _("Remove"), "trash", on_remove, NULL);
    update_button = vui_tool(bar, _("Update the system and the packages"), "update", on_update, NULL);
    vui_tool(bar, _("Reload"), "reload", on_reload, NULL);
    search = vui_textbox(bar, 18);
    vui_textbox_placeholder(search, _("Search"), true);
    vui_name(search, _("Search"));
    vui_textbox_on_change(search, on_search, NULL);
    static const struct vui_column columns[] = { { N_("Name"), 150, false }, { N_("Description"), 0, false }, { N_("Version"), 110, false }, { N_("State"), 90, false } };
    list = vui_list(root, 16, on_select, NULL);
    vui_expand(list);
    vui_list_columns(list, columns, 4);
    vui_name(list, _("Store"));
    status = vui_label(root, "");
    system_status = vui_label(root, "");
    look(win, NULL);
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
        return selftest(win);
    vui_focus(search);
    vui_timer(win, 2000, true, look, NULL);
    return vui_run(win);
}
