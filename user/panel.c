// panel (M27): the desktop's bar, a wm client docked at the top of the screen (WM_REQ_PANEL). From
// left to right: the vel menu (M37b: About, Settings, Packages, Force quit, Lock screen, and Log out, Restart and Shut
// down, which ask first and end wm with the status init acts on: wm.h, WM_REQ_QUIT), the focused window's name and its
// menus, the volume applet, the network address, the date and the clock. M37c: the program also draws the dock, a
// second surface (WM_REQ_DOCK) with a tile for each pinned program of /usr/share/apps (a file per program with Name= and
// Exec= lines; Exec is what WM_REQ_SPAWN starts), then the running ones (wm says each window's program, WM_APP),
// Settings last.
// M37b part 2: the focused window's menus (wm passes them as WM_MENU events; a pick goes back with WM_REQ_MENU_PICK),
// Ctrl+Alt+Esc opens Force quit (WM_FORCE_QUIT), and the date opens a month calendar.
// shortcut: no Recent apps submenu and no separators: libvui's menus are lists (no submenus, 200 ms opening or
// screen-edge flips); the volume and network are text, not icons
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <velos/vui.h>
#include <velos/settings.h>
#include "session.h"
#include "sound.h"
#include "wm.h"

#define MAX_APPS 48
#define MAX_WINDOWS 16

static vui_window *win;
static vui_widget *clock_label, *date_label, *app_label, *volume_label, *net_label, *menus_box;
static char clock_shown[8], date_shown[16];

static struct {
    bool open;
    bool focused, minimized;
    char title[24], app[24];
} windows[MAX_WINDOWS];
static void build_dock(void);
static vui_window *dock; // M37c
static bool autohide;
static void dock_tick(void);
static int bundles_changed; // M54a: events from the Applications folders

// the volume applet (M32b): - and + change the master volume of the sound server by 10 and say so in a notification.
// shortcut: the label is read when the panel starts and after a click, not when Settings changes it
static void refresh(void);

static void on_volume(vui_widget *w, void *step)
{
    (void)w;
    int v = sound_master();
    if (v >= 0)
    {
        v += (int)(long)step;
        v = sound_set_master(v < 0 ? 0 : v > 100 ? 100 : v); // what soundd says it is now
        char text[24];
        snprintf(text, sizeof(text), _("Volume %d%%"), v);
        wm_notify(text);
    }
    refresh();
}

// every 5 s (M32c) and on WM_RELOAD: the volume and the network address in the labels, and the time zone (timezone in the settings, a
// POSIX TZ string, e.g. CET-1CEST,M3.5.0,M10.5.0/3). shortcut: only the panel's own clock follows the zone; programs
// started later by wm don't
static void set_label(vui_widget *label, char *shown, size_t size, const char *text)
{
    if (strcmp(shown, text) != 0)
    {
        snprintf(shown, size, "%s", text);
        vui_label_set_text(label, text);
    }
}

static void refresh(void)
{
    static char vol[24], net[32], zone[64];
    int v = sound_master();
    char text[32];
    snprintf(text, sizeof(text), v < 0 ? _("vol --") : _("vol %d%%"), v);
    set_label(volume_label, vol, sizeof(vol), text);

    FILE *f = fopen("/proc/net/status", "r");
    char line[96], name[8], addr[24];
    snprintf(text, sizeof(text), "net --");
    while (f && fgets(line, sizeof(line), f))
        if (sscanf(line, "%7s %23[0-9.]/", name, addr) == 2)
        {
            snprintf(text, sizeof(text), "%s", addr);
            break;
        }
    if (f)
        fclose(f);
    set_label(net_label, net, sizeof(net), text);

    char tz[64];
    vel_setting("timezone", tz, sizeof(tz), "");
    if (strcmp(tz, zone) != 0)
    {
        snprintf(zone, sizeof(zone), "%s", tz);
        if (tz[0])
            setenv("TZ", tz, 1);
        else
            unsetenv("TZ");
        tzset();
        clock_shown[0] = '\0'; // the clock redraws with the new zone
    }
}

// ---- the vel menu (M37b) ----
enum { VEL_ABOUT, VEL_SHORTCUTS, VEL_SETTINGS, VEL_PACKAGES, VEL_FORCE_QUIT, VEL_LOCK, VEL_LOG_OUT, VEL_RESTART, VEL_SHUT_DOWN };
static char packages_item[64] = N_("Packages\u2026"), log_out_item[64] = N_("Log out\u2026");
static const char *vel_items[] = { N_("About vel-os"), N_("Keyboard shortcuts"), N_("Settings\u2026"), packages_item, N_("Force quit\u2026"), N_("Lock screen"),
                                   log_out_item, N_("Restart\u2026"), N_("Shut down\u2026") };

static void quit_with(void *status)
{
    wm_quit((uint32_t)(long)status);
}

static void kill_window(void *id)
{
    wm_kill((uint32_t)(long)id);
}

static void on_vel(int index, void *ctx)
{
    (void)ctx;
    static const char *const ask[] = { [VEL_LOG_OUT] = N_("Log out now? Unsaved work in open windows is lost."),
                                       [VEL_RESTART] = N_("Restart the computer now? Unsaved work in open windows is lost."),
                                       [VEL_SHUT_DOWN] = N_("Shut down the computer now? Unsaved work in open windows is lost.") };
    static const long status[] = { [VEL_LOG_OUT] = 0, [VEL_RESTART] = WM_EXIT_REBOOT, [VEL_SHUT_DOWN] = WM_EXIT_SHUTDOWN };
    switch (index)
    {
    case VEL_ABOUT:
    {
        char text[160] = "vel-os", line[128];
        FILE *f = fopen("/etc/os-release", "r");
        while (f && fgets(line, sizeof(line), f))
            if (strncmp(line, "PRETTY_NAME=", 12) == 0)
            {
                line[strcspn(line, "\n")] = '\0';
                snprintf(text, sizeof(text), "%s", line + 12 + (line[12] == '"'));
                text[strcspn(text, "\"")] = '\0';
            }
        if (f)
            fclose(f);
        vui_message_box(_("About vel-os"), text);
        break;
    }
    case VEL_SHORTCUTS: // M37e
        vui_message_box(_("Keyboard shortcuts"),
                        _("Super or Alt+F1: this menu\nAlt+Tab: the next window\nTab, Shift+Tab: the next control\n"
                        "Enter: the default button\nEsc: Cancel, or close a menu\nCtrl+Alt+L: lock the screen\n"
                        "Ctrl+Alt+Esc: force quit\nPrint Screen: a screenshot\n"
                        "In apps: Ctrl+N new, O open, S save, W close, Z undo, Y redo,\nX cut, C copy, V paste, A all, F find, G go to line"));
        break;
    case VEL_SETTINGS: wm_spawn("settings"); break;
    case VEL_PACKAGES: wm_spawn("store"); break;
    case VEL_FORCE_QUIT:
        for (int i = 0; i < MAX_WINDOWS; i++)
            if (windows[i].open && windows[i].focused)
            {
                char text[96];
                snprintf(text, sizeof(text), _("Force quit %s? Its unsaved work is lost."), windows[i].title);
                vui_confirm(_("Force quit"), text, kill_window, (void *)(long)i);
                return;
            }
        vui_message_box(_("Force quit"), _("No window has the keys: click the one to quit first."));
        break;
    case VEL_LOCK: wm_lock(); break;
    case VEL_LOG_OUT:
    case VEL_RESTART:
    case VEL_SHUT_DOWN:
        vui_confirm(_(vel_items[index]), ask[index], quit_with, (void *)status[index]);
        break;
    }
}

// ---- the focused window's menus (M37b) ----
static int menus_window = -1, nmenu_items;
static char menu_text[32][24];          // "Menu\tItem", as wm sent them
static const char *menu_labels[32][32]; // [menu][item]: the item's text after the tab
static int menu_ids[32][32], menu_count[32];

static void on_app_menu_pick(int item, void *menu)
{
    wm_menu_pick((uint32_t)menus_window, (uint32_t)menu_ids[(long)menu][item]);
}

static void on_app_menu(vui_widget *w, void *menu)
{
    (void)w;
    long m = (long)menu;
    vui_menu("menu", menu_labels[m], menu_count[m], on_app_menu_pick, menu);
}

// a button per menu, in the order the window gave them
static void show_menus(void)
{
    while (menus_box->first)
        vui_destroy(menus_box->first);
    int nmenus = 0;
    char names[32][24];
    for (int i = 0; i < nmenu_items; i++)
    {
        char *tab = strchr(menu_text[i], '\t');
        if (tab == NULL)
            continue;
        int m = 0, len = (int)(tab - menu_text[i]);
        while (m < nmenus && (strncmp(names[m], menu_text[i], len) != 0 || names[m][len] != '\0'))
            m++;
        if (m == nmenus)
        {
            snprintf(names[m], sizeof(names[m]), "%.*s", len, menu_text[i]);
            menu_count[m] = 0;
            nmenus++;
        }
        menu_ids[m][menu_count[m]] = i;
        menu_labels[m][menu_count[m]++] = tab + 1;
    }
    for (int m = 0; m < nmenus; m++)
        vui_button(menus_box, names[m], on_app_menu, (void *)(long)m);
    vui_changed(menus_box);
}

static vui_widget *ime_button;

static void on_ime(vui_widget *b, void *ctx)
{
    (void)b;
    (void)ctx;
    wm_send(WM_REQ_IME_TOGGLE, 2, NULL);
}

static void on_wm_event(vui_window *w, const struct wm_event *e, void *ctx)
{
    (void)w;
    (void)ctx;
    if (e->type == WM_IME) // M39b: the indicator shows the input method's state
    {
        vui_button_set_text(ime_button, e->a ? "\u62fc" : "EN");
        return;
    }
    if (e->type == WM_RELOAD) // M37d: Settings changed something
    {
        refresh();
        bool hide = vel_setting_int("dock-autohide", 0) == 1;
        if (dock && hide != autohide)
            vui_window_dock(dock, hide);
        autohide = hide;
        return;
    }
    if (e->type == WM_VEL_MENU)
    {
        vui_menu("vel", vel_items, sizeof(vel_items) / sizeof(vel_items[0]), on_vel, NULL);
        return;
    }
    if (e->type == WM_FORCE_QUIT)
    {
        on_vel(VEL_FORCE_QUIT, NULL);
        return;
    }
    if (e->type == WM_MENU)
    {
        if (e->a < 0)
            menus_window = e->b, nmenu_items = 0;
        else if (e->b == menus_window && e->a == nmenu_items && nmenu_items < 32)
            snprintf(menu_text[nmenu_items++], sizeof(menu_text[0]), "%s", e->text);
        show_menus();
        return;
    }
    if (e->a < 0 || e->a >= MAX_WINDOWS)
        return;
    if (e->type == WM_APP)
        snprintf(windows[e->a].app, sizeof(windows[e->a].app), "%s", e->text);
    if (e->type != WM_WINDOW)
        return;
    windows[e->a].open = e->b != 0;
    windows[e->a].minimized = e->b == 2;
    windows[e->a].focused = e->c != 0;
    snprintf(windows[e->a].title, sizeof(windows[e->a].title), "%s", e->text);
    build_dock();
    const char *name = _("Desktop"); // the focused window's name, or this
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].open && windows[i].focused && !windows[i].minimized)
            name = windows[i].title;
    vui_label_set_text(app_label, name);
}

// M36c: the vupdate-check service (/etc/vsvc) asks the repository every 6 hours; when its answer names a newer kernel the
// panel says so once per version
static char noticed[16];
static int warned_stale; // M46b: said once per session that the server's newest update is old

static void check_updates(void)
{
    static time_t seen;
    struct stat st;
    if (stat("/var/cache/vupdate-check/result", &st) < 0 || st.st_mtime == seen)
        return;
    FILE *f = fopen("/var/cache/vupdate-check/result", "r");
    if (f == NULL)
        return;
    seen = st.st_mtime;
    char line[64] = "";
    long signed_at = 0;
    if (fgets(line, sizeof(line), f) == NULL)
        line[0] = '\0';
    if (fscanf(f, "signed %ld", &signed_at) != 1)
        signed_at = 0;
    fclose(f);
    // M46b: a check that worked says when; a server whose newest signed update is a month old may be held back
    // (someone replaying old files keeps updates away without breaking a signature)
    if (noticed[0] == '\0')
    {
        char when[16];
        strftime(when, sizeof(when), "%H:%M", localtime(&seen));
        snprintf(packages_item, sizeof(packages_item), _("Packages\u2026  (checked %s)"), when);
    }
    if (signed_at > 0 && seen - signed_at > 30L * 86400 && !warned_stale)
    {
        warned_stale = 1;
        char text[64], day[16];
        time_t t = (time_t)signed_at;
        strftime(day, sizeof(day), "%d %b %Y", localtime(&t));
        snprintf(text, sizeof(text), _("No system update signed since %s"), day);
        wm_notify(text);
    }
    char version[16];
    if (sscanf(line, "update available: %15s", version) == 1 && strcmp(version, noticed) != 0)
    {
        snprintf(noticed, sizeof(noticed), "%s", version);
        char text[40];
        snprintf(text, sizeof(text), _("System update %s available"), version);
        wm_notify(text);
        snprintf(packages_item, sizeof(packages_item), _("Packages\u2026  (update %s)"), version); // the menu's badge
    }
}

static void tick(vui_window *w, void *ctx)
{
    (void)w;
    (void)ctx;
    static int ticks;
    if (ticks++ % 5 == 0)
    {
        refresh();
        check_updates();
    }
    dock_tick();
    time_t now = time(NULL);
    struct tm tm;

    char text[8];
    localtime_r(&now, &tm);
    strftime(text, sizeof(text), "%H:%M", &tm);
    if (strcmp(text, clock_shown) != 0) // redraw once a minute, not every tick
    {
        strcpy(clock_shown, text);
        vui_label_set_text(clock_label, text);
        char day[8], month[8], date[32];
        strftime(day, sizeof(day), "%a", &tm);
        strftime(month, sizeof(month), "%b", &tm);
        snprintf(date, sizeof(date), _("%s %d %s"), _(day), tm.tm_mday, _(month)); // "Sat 5 Dec"
        if (strcmp(date, date_shown) != 0)
        {
            strcpy(date_shown, date);
            vui_button_set_text(date_label, date);
        }
    }
}

// strftime's short names (mlibc's are English unless the program sets a locale), for tools/po-check.py:
// N_("Mon") N_("Tue") N_("Wed") N_("Thu") N_("Fri") N_("Sat") N_("Sun") N_("Jan") N_("Feb") N_("Mar") N_("Apr") N_("May")
// N_("Web browser") (ports/netsurf) N_("Jun") N_("Jul") N_("Aug") N_("Sep") N_("Oct") N_("Nov") N_("Dec")

// ---- the calendar under the date (M37b) ----
static void calendar_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    *pw = 7 * 28;
    *ph = 8 * 20;
}

static void calendar_draw(vui_widget *w)
{
    time_t now = time(NULL);
    struct tm tm, first;
    localtime_r(&now, &tm);
    first = tm;
    first.tm_mday = 1;
    mktime(&first); // its weekday
    static const int days_in[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int year = tm.tm_year + 1900, days = days_in[tm.tm_mon] + (tm.tm_mon == 1 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
    char text[32];
    vui_fill(w->win, w->x, w->y, w->w, w->h, vui_theme.bg);
    static const char *const months[] = { N_("January"), N_("February"), N_("March"), N_("April"), N_("May "), N_("June"), N_("July"),
                                         N_("August"), N_("September"), N_("October"), N_("November"), N_("December") }; // "May ": the short one is "May"
    snprintf(text, sizeof(text), "%s %d", _(months[tm.tm_mon]), year);
    vui_text(w->win, w->x + (w->w - vui_text_width(text)) / 2, w->y + 2, text, vui_theme.strong);
    static const char *const names[] = { N_("Mo"), N_("Tu"), N_("We"), N_("Th"), N_("Fr"), N_("Sa"), N_("Su") };
    for (int d = 0; d < 7; d++)
        vui_text(w->win, w->x + d * 28 + (28 - vui_text_width(_(names[d]))) / 2, w->y + 22, _(names[d]), vui_theme.disabled);
    int col = (first.tm_wday + 6) % 7; // Monday first
    for (int day = 1, row = 0; day <= days; day++)
    {
        int x = w->x + col * 28, y = w->y + 42 + row * 20;
        snprintf(text, sizeof(text), "%d", day);
        if (day == tm.tm_mday)
            vui_fill(w->win, x + 2, y, 24, 18, vui_theme.accent_on);
        vui_text(w->win, x + (28 - vui_text_width(text)) / 2, y + 1, text, day == tm.tm_mday ? vui_theme.strong : vui_theme.fg);
        if (++col == 7)
            col = 0, row++;
    }
}

static const struct vui_ops calendar_ops = { calendar_measure, NULL, calendar_draw, NULL, NULL };

static void on_date(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    vui_window *cal = vui_window_new(_("Calendar"), 0, 0);
    if (cal == NULL)
        return;
    vui_window_popup(cal);
    vui_widget *c = calloc(1, sizeof(*c));
    vui_widget_init(c, vui_root(cal), &calendar_ops);
}

// ---- the dock (M37c) ----
// ~/.config/dock: a line per pinned program (its file in /usr/share/apps); dock-autohide in the settings hides it until
// the pointer reaches the bottom. shortcut: tiles show the program's name, not an icon (there are no icons yet)
#define MAX_TILES 24
#define TILE_H 40

static vui_widget *dock_row;
static struct app { char file[256], name[64], exec[320], prog[64]; } apps[MAX_APPS]; // file: in /usr/share/apps, or a bundle's path
static int napps, npinned;
static char pinned[MAX_APPS][32];
static long long launched_ms[MAX_APPS]; // the dock started it: its dot blinks until a window shows, 10 s at most

struct tile {
    vui_widget w;
    int app;        // in apps[], or -1: a running program that has no entry
    char prog[24], label[32];
    bool pressed;
};

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static bool home_file(char *path, size_t n, const char *name)
{
    const char *home = getenv("HOME");
    return home && snprintf(path, n, "%s/.config/%s", home, name) < (int)n;
}

static int windows_of(const char *prog, int *ids) // its open windows; ids may be NULL
{
    int n = 0;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].open && strcmp(windows[i].app, prog) == 0)
        {
            if (ids)
                ids[n] = i;
            n++;
        }
    return n;
}

static bool launching(int app)
{
    return app >= 0 && launched_ms[app] && now_ms() - launched_ms[app] < 10000 && windows_of(apps[app].prog, NULL) == 0;
}

static int by_name(const void *a, const void *b)
{
    return strcmp(((const struct app *)a)->file, ((const struct app *)b)->file);
}

static void load_apps(void)
{
    napps = 0;
    DIR *dir = opendir("/usr/share/apps");
    for (struct dirent *d; dir && (d = readdir(dir)) != NULL && napps < MAX_APPS;)
    {
        if (d->d_name[0] == '.')
            continue;
        struct app *a = &apps[napps];
        memset(a, 0, sizeof(*a));
        snprintf(a->file, sizeof(a->file), "%s", d->d_name);
        char path[300], line[128];
        snprintf(path, sizeof(path), "/usr/share/apps/%s", d->d_name);
        FILE *f = fopen(path, "r");
        while (f && fgets(line, sizeof(line), f))
        {
            line[strcspn(line, "\n")] = '\0';
            if (strncmp(line, "Name=", 5) == 0)
                snprintf(a->name, sizeof(a->name), "%s", line + 5);
            else if (strncmp(line, "Exec=", 5) == 0 && a->exec[0] == '\0')
                snprintf(a->exec, sizeof(a->exec), "%s", line + 5);
        }
        if (f)
            fclose(f);
        if (a->exec[0] == '\0')
            continue;
        if (a->name[0] == '\0')
            snprintf(a->name, sizeof(a->name), "%s", a->file);
        char first[64];
        sscanf(a->exec, "%63s", first);
        const char *base = strrchr(first, '/');
        snprintf(a->prog, sizeof(a->prog), "%s", base ? base + 1 : first);
        napps++;
    }
    if (dir)
        closedir(dir);
    static struct vui_bundle bundles[MAX_APPS];
    int nb = vui_bundles(bundles, MAX_APPS - napps); // M54a
    for (int i = 0; i < nb; i++, napps++)
    {
        struct app *a = &apps[napps];
        snprintf(a->file, sizeof(a->file), "%s", bundles[i].path);
        snprintf(a->name, sizeof(a->name), "%s", bundles[i].name);
        snprintf(a->exec, sizeof(a->exec), "/bin/velrun %s", bundles[i].path); // M54c: under its permissions
        snprintf(a->prog, sizeof(a->prog), "%s", strrchr(bundles[i].exec, '/') + 1);
    }
    qsort(apps, napps, sizeof(apps[0]), by_name);
    memset(launched_ms, 0, sizeof(launched_ms));
}

static int app_named(const char *file)
{
    for (int i = 0; i < napps; i++)
        if (strcmp(apps[i].file, file) == 0)
            return i;
    return -1;
}

static int app_of_prog(const char *prog)
{
    for (int i = 0; i < napps; i++)
        if (strcmp(apps[i].prog, prog) == 0)
            return i;
    return -1;
}

static void load_pins(void)
{
    char path[PATH_MAX + 32], line[64];
    npinned = 0;
    FILE *f = home_file(path, sizeof(path), "dock") ? fopen(path, "r") : NULL;
    if (f == NULL) // the first log in
    {
        static const char *const first[] = { "terminal", "files", "browser", "edit", "calc", "calendar" }; // M37f: and the new apps, M34a: the browser
        for (int i = 0; i < (int)(sizeof(first) / sizeof(first[0])); i++)
            snprintf(pinned[npinned++], sizeof(pinned[0]), "%s", first[i]);
        return;
    }
    while (fgets(line, sizeof(line), f) && npinned < MAX_APPS)
    {
        line[strcspn(line, "\n")] = '\0';
        if (line[0])
            snprintf(pinned[npinned++], sizeof(pinned[0]), "%s", line);
    }
    fclose(f);
}

static void save_pins(void)
{
    char path[PATH_MAX + 32];
    if (!home_file(path, sizeof(path), "dock"))
        return;
    char dir[PATH_MAX + 32];
    snprintf(dir, sizeof(dir), "%s", path);
    *strrchr(dir, '/') = '\0';
    mkdir(dir, 0700);
    FILE *f = fopen(path, "w");
    if (f == NULL)
        return;
    for (int i = 0; i < npinned; i++)
        fprintf(f, "%s\n", pinned[i]);
    fclose(f);
}

static int pin_index(const char *file)
{
    for (int i = 0; i < npinned; i++)
        if (strcmp(pinned[i], file) == 0)
            return i;
    return -1;
}

// ~/.config/autostart (M32c): a command line per line
static bool at_login(const char *exec, bool toggle)
{
    char path[PATH_MAX + 32], line[128], keep[16][128];
    int n = 0;
    bool found = false;
    FILE *f = home_file(path, sizeof(path), "autostart") ? fopen(path, "r") : NULL;
    while (f && fgets(line, sizeof(line), f) && n < 16)
    {
        line[strcspn(line, "\n")] = '\0';
        if (strcmp(line, exec) == 0)
            found = true;
        else if (line[0])
            snprintf(keep[n++], sizeof(keep[0]), "%s", line);
    }
    if (f)
        fclose(f);
    if (!toggle)
        return found;
    f = path[0] ? fopen(path, "w") : NULL;
    if (f == NULL)
        return found;
    for (int i = 0; i < n; i++)
        fprintf(f, "%s\n", keep[i]);
    if (!found)
        fprintf(f, "%s\n", exec);
    fclose(f);
    return !found;
}

static void tile_measure(vui_widget *w, int *pw, int *ph)
{
    int text = vui_text_width(((struct tile *)w)->label) + 16;
    *pw = text > 48 ? text : 48;
    *ph = TILE_H + 8;
}

static void tile_draw(vui_widget *w)
{
    struct tile *t = (struct tile *)w;
    vui_fill(w->win, w->x, w->y, w->w, w->h, vui_theme.bg);
    vui_fill_round(w->win, w->x, w->y, w->w, TILE_H, 8, t->pressed ? vui_theme.button_down : vui_theme.button);
    vui_text(w->win, w->x + (w->w - vui_text_width(t->label)) / 2, w->y + (TILE_H - VUI_FONT_H) / 2, t->label, vui_theme.fg);
    bool dot = windows_of(t->prog, NULL) > 0 || (launching(t->app) && now_ms() / 500 % 2 == 0);
    if (dot)
        vui_fill_round(w->win, w->x + w->w / 2 - 2, w->y + TILE_H + 2, 4, 4, 2, vui_theme.fg);
}

// a click: starts the program, or raises (and restores) its window
static void tile_click(struct tile *t)
{
    int ids[MAX_WINDOWS];
    int n = windows_of(t->prog, ids);
    if (n > 0)
    {
        for (int i = 0; i < n; i++)
            if (windows[ids[i]].focused && !windows[ids[i]].minimized)
                return;
        wm_raise(ids[0]);
    }
    else if (t->app >= 0)
    {
        wm_spawn(apps[t->app].exec);
        launched_ms[t->app] = now_ms();
    }
}

// the right-click menu
enum { ACT_WINDOW, ACT_NEW, ACT_SHOW_ALL, ACT_PIN, ACT_LOGIN, ACT_QUIT };
static const char *menu_items[MAX_WINDOWS + 8];
static char menu_store[MAX_WINDOWS + 8][48];
static int menu_act[MAX_WINDOWS + 8], menu_arg[MAX_WINDOWS + 8];
static struct tile *menu_tile;

static void on_tile_menu(int item, void *ctx)
{
    (void)ctx;
    struct tile *t = menu_tile;
    int ids[MAX_WINDOWS], n = windows_of(t->prog, ids);
    switch (menu_act[item])
    {
    case ACT_WINDOW: wm_raise(menu_arg[item]); break;
    case ACT_NEW: wm_spawn(apps[t->app].exec); break;
    case ACT_SHOW_ALL:
        for (int i = 0; i < n; i++)
            wm_raise(ids[i]);
        break;
    case ACT_PIN:
    {
        int at = pin_index(apps[t->app].file);
        if (at >= 0)
            memmove(pinned[at], pinned[at + 1], (size_t)(--npinned - at) * sizeof(pinned[0]));
        else if (npinned < MAX_APPS)
            snprintf(pinned[npinned++], sizeof(pinned[0]), "%s", apps[t->app].file);
        save_pins();
        build_dock();
        break;
    }
    case ACT_LOGIN: at_login(apps[t->app].exec, true); break;
    case ACT_QUIT:
        for (int i = 0; i < n; i++)
            wm_close(ids[i]);
        break;
    }
}

static void tile_menu(struct tile *t)
{
    int ids[MAX_WINDOWS], n = windows_of(t->prog, ids), k = 0;
    menu_tile = t;
#define ITEM(act, arg, ...) (snprintf(menu_store[k], sizeof(menu_store[0]), __VA_ARGS__), menu_items[k] = menu_store[k], \
                             menu_act[k] = act, menu_arg[k++] = arg)
    for (int i = 0; i < n; i++) // shortcut: a minimized window is in parentheses, not muted: menus are plain lists
        ITEM(ACT_WINDOW, ids[i], windows[ids[i]].minimized ? "(%s)" : windows[ids[i]].focused ? "\u2713 %s" : "%s", windows[ids[i]].title);
    if (t->app >= 0)
        ITEM(ACT_NEW, 0, "%s", _("New window"));
    if (n > 1)
        ITEM(ACT_SHOW_ALL, 0, "%s", _("Show all windows"));
    if (t->app >= 0)
    {
        ITEM(ACT_PIN, 0, "%s", pin_index(apps[t->app].file) >= 0 ? _("\u2713 Keep in dock") : _("Keep in dock"));
        ITEM(ACT_LOGIN, 0, "%s", at_login(apps[t->app].exec, false) ? _("\u2713 Open at login") : _("Open at login"));
    }
    if (n > 0)
        ITEM(ACT_QUIT, 0, "%s", _("Quit"));
#undef ITEM
    vui_menu(t->label, menu_items, k, on_tile_menu, NULL);
}

static int tile_event(vui_widget *w, const struct vui_event *e)
{
    struct tile *t = (struct tile *)w;
    bool in = e->x >= w->x && e->x < w->x + w->w && e->y >= w->y && e->y < w->y + w->h;
    if (e->type == VUI_POINTER_DOWN && e->button == 1)
    {
        tile_menu(t);
        return 1;
    }
    if (e->type == VUI_POINTER_DOWN && e->button == 0)
        t->pressed = true;
    else if (e->type == VUI_POINTER_UP && e->button == 0)
    {
        if (t->pressed && in)
            tile_click(t);
        t->pressed = false;
    }
    else
        return 0;
    vui_invalidate(w);
    return 1;
}

static const struct vui_ops tile_ops = { tile_measure, NULL, tile_draw, tile_event, NULL };

static void add_tile(int app, const char *prog)
{
    struct tile *t = calloc(1, sizeof(*t));
    t->app = app;
    snprintf(t->prog, sizeof(t->prog), "%s", app >= 0 ? apps[app].prog : prog);
    snprintf(t->label, sizeof(t->label), "%s", app >= 0 ? _(apps[app].name) : prog);
    vui_widget_init(&t->w, dock_row, &tile_ops);
    vui_tooltip(&t->w, t->label);
}

static bool has_tile(const char *prog)
{
    for (vui_widget *w = dock_row->first; w; w = w->next)
        if (strcmp(((struct tile *)w)->prog, prog) == 0)
            return true;
    return false;
}

// the pinned programs, then the running ones, Settings last
static void build_dock(void)
{
    if (dock == NULL)
        return;
    while (dock_row->first)
        vui_destroy(dock_row->first);
    int settings = app_named("settings");
    for (int i = 0; i < npinned; i++)
    {
        int a = app_named(pinned[i]);
        if (a >= 0 && a != settings && !has_tile(apps[a].prog))
            add_tile(a, NULL);
    }
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].open && windows[i].app[0] && (settings < 0 || strcmp(windows[i].app, apps[settings].prog) != 0)
            && strcmp(windows[i].app, "panel") != 0 && !has_tile(windows[i].app))
            add_tile(app_of_prog(windows[i].app), windows[i].app);
    if (settings >= 0)
        add_tile(settings, NULL);
    vui_window_fit(dock);
}

// every second: a changed ~/.config/dock or /usr/share/apps, and the blinking dots
static void dock_tick(void)
{
    static time_t apps_seen = -1, pins_seen = -1;
    struct stat st;
    char path[PATH_MAX + 32];
    time_t apps_now = (stat("/usr/share/apps", &st) == 0 ? st.st_mtime : 0) + bundles_changed;
    time_t pins_now = home_file(path, sizeof(path), "dock") && stat(path, &st) == 0 ? st.st_mtime : 0;
    if (apps_now != apps_seen || pins_now != pins_seen)
    {
        if (apps_now != apps_seen)
            load_apps();
        apps_seen = apps_now;
        pins_seen = pins_now;
        load_pins();
        build_dock();
    }
    for (vui_widget *w = dock_row ? dock_row->first : NULL; w; w = w->next)
    {
        int a = ((struct tile *)w)->app;
        if (a >= 0 && launched_ms[a])
        {
            vui_invalidate(w); // the dot blinks, then shows the window or goes
            if (!launching(a))
                launched_ms[a] = 0;
        }
    }
}

// M53b: an app added a background item (a file in ~/.config/vsvc): say so once, as macOS does
static void on_background(vui_window *w, int fd, void *ctx)
{
    (void)w, (void)ctx;
    char buf[2048] __attribute__((aligned(8)));
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0)
        for (char *p = buf; p < buf + n;)
        {
            struct inotify_event *e = (struct inotify_event *)p;
            p += sizeof(*e) + e->len;
            size_t len = e->len ? strlen(e->name) : 0;
            if (len == 0 || e->name[0] == '.' || (len > 4 && strcmp(e->name + len - 4, ".off") == 0))
                continue;
            if (background_item_is_new(e->name))
            {
                char text[48];
                snprintf(text, sizeof(text), _("Runs in background: %.24s"), e->name);
                wm_notify(text);
            }
        }
}

// M53c: crashd wrote a report (/var/crash/NAME-PID.txt): a program of ours quit unexpectedly, said once
static void on_crash(vui_window *w, int fd, void *ctx)
{
    (void)w, (void)ctx;
    char buf[2048] __attribute__((aligned(8)));
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0)
        for (char *p = buf; p < buf + n;)
        {
            struct inotify_event *e = (struct inotify_event *)p;
            p += sizeof(*e) + e->len;
            char path[300], text[48];
            struct stat st;
            snprintf(path, sizeof(path), "/var/crash/%s", e->len ? e->name : "");
            char *dash = e->len ? strrchr(e->name, '-') : NULL;
            if (dash == NULL || stat(path, &st) < 0 || st.st_uid != getuid())
                continue;
            snprintf(text, sizeof(text), _("%.*s quit unexpectedly"), (int)(dash - e->name < 24 ? dash - e->name : 24), e->name);
            wm_notify(text);
        }
}

// M54a: a bundle copied into or moved out of /Applications or ~/Applications; the dock re-reads its apps
static void on_bundles(vui_window *w, int fd, void *ctx)
{
    (void)w, (void)ctx;
    char buf[2048] __attribute__((aligned(8)));
    while (read(fd, buf, sizeof(buf)) > 0)
        bundles_changed++;
    dock_tick();
}

static void watch_background(vui_window *w)
{
    int bundles = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    char apps_dir[300];
    snprintf(apps_dir, sizeof(apps_dir), "%s/Applications", getenv("HOME") ? getenv("HOME") : "/");
    mkdir(apps_dir, 0755);
    const unsigned changes = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO;
    if (bundles >= 0)
    {
        inotify_add_watch(bundles, "/Applications", changes);
        inotify_add_watch(bundles, apps_dir, changes);
        if (vui_watch_fd(w, bundles, on_bundles, NULL) < 0)
            close(bundles);
    }

    int crashes = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (crashes >= 0 && (inotify_add_watch(crashes, "/var/crash", IN_MOVED_TO) < 0 || vui_watch_fd(w, crashes, on_crash, NULL) < 0))
        close(crashes);

    char path[256];
    if (session_path(path, sizeof(path), ".config") == NULL)
        return;
    mkdir(path, 0755);
    session_path(path, sizeof(path), ".config/vsvc");
    mkdir(path, 0755);
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd >= 0 && (inotify_add_watch(fd, path, IN_CLOSE_WRITE | IN_MOVED_TO) < 0 || vui_watch_fd(w, fd, on_background, NULL) < 0))
        close(fd);
}

int main(void)
{
    struct { uint32_t width, height, pitch, bpp; } screen;
    int info = open("/dev/fbinfo", O_RDONLY);
    if (info < 0 || read(info, &screen, sizeof(screen)) != sizeof(screen))
    {
        fprintf(stderr, "panel: no framebuffer\n");
        return 1;
    }
    close(info);
    win = vui_window_new("panel", 0, 0);
    if (win == NULL)
    {
        fprintf(stderr, "panel: run me from wm\n");
        return 1;
    }
    vui_window_panel(win);
    vui_window_screen_width(win, (int)screen.width);
    vui_box_set(vui_root(win), 0, 0);
    vui_widget *bar = vui_hbox(vui_root(win));
    vui_box_set(bar, 4, 6);
    const char *user = getenv("USER");
    if (user)
        snprintf(log_out_item, sizeof(log_out_item), _("Log out %s\u2026"), user);
    vui_menubar_add(vui_menubar(bar), "vel", vel_items, sizeof(vel_items) / sizeof(vel_items[0]), on_vel, NULL);
    app_label = vui_label(bar, _("Desktop"));
    menus_box = vui_hbox(bar);
    vui_box_set(menus_box, 0, 4);
    vui_expand(menus_box);
    ime_button = vui_button(bar, "EN", on_ime, NULL); // M39b: the input method, on or off (Ctrl+Space too)
    volume_label = vui_label(bar, "vol 100%");
    vui_button(bar, "-", on_volume, (void *)-10L);
    vui_button(bar, "+", on_volume, (void *)10L);
    net_label = vui_label(bar, "net --");
    refresh();
    date_label = vui_button(bar, "Mon 1 Jan", on_date, NULL);
    clock_label = vui_label(bar, "00:00");
    vui_on_event(win, on_wm_event, NULL);
    load_pins();
    autohide = vel_setting_int("dock-autohide", 0) == 1;
    dock = vui_window_new("dock", 0, 0); // M37c: wm puts it at the bottom
    if (dock)
    {
        vui_window_dock(dock, autohide);
        dock_row = vui_hbox(vui_root(dock));
        vui_box_set(dock_row, 0, 6);
    }
    tick(win, NULL);
    vui_timer(win, 1000, true, tick, NULL);
    watch_background(win);
    return vui_run(win) < 0;
}
