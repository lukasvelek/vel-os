// panel (M27): the desktop's bar, a wm client docked at the top of the screen (WM_REQ_PANEL), as docs/UI.md draws it.
// From left to right: the vel menu (M37b: About, Settings, Packages, Recent apps, Force quit, Lock screen, and Log out,
// Restart and Shut down, which ask first and end wm with the status init acts on: wm.h, WM_REQ_QUIT), the focused
// window's program and its menus, the input method, sound and network icons, the date and the clock, which opens a month
// calendar. M37c: the program also draws the dock, a second surface (WM_REQ_DOCK) with a tile for each pinned program of
// /usr/share/apps (a file per program with Name= and Exec= lines, whose name is also its icon's; Exec is what
// WM_REQ_SPAWN starts), then the running ones (wm says each window's program, WM_APP), Settings last.
// M37b part 2: the focused window's menus (wm passes them as WM_MENU events; a pick goes back with WM_REQ_MENU_PICK),
// and Ctrl+Alt+Esc opens Force quit (WM_FORCE_QUIT).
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
#include <velos/theme.h>
#include "session.h"
#include "sound.h"
#include "wm.h"

#define MAX_APPS 48
#define MAX_WINDOWS 16

static vui_window *win;
static vui_widget *vel_button, *app_label, *menus_box, *ime_button, *sound_button, *net_button, *date_label, *clock_button;
static char clock_shown[8], date_shown[32], net_shown[48];

static struct {
    bool open;
    bool focused, minimized;
    unsigned used; // the larger, the later it had the keys
    char title[24], app[24];
} windows[MAX_WINDOWS];
static void build_dock(void);
static vui_window *dock; // M37c
static bool autohide;
static void dock_tick(void);
static int bundles_changed; // M54a: events from the Applications folders
#define COUNT(a) (int)(sizeof(a) / sizeof((a)[0]))

// every 5 s (M32c) and on WM_RELOAD: the sound and network icons, and the time zone (timezone in the settings, a POSIX TZ
// string, e.g. CET-1CEST,M3.5.0,M10.5.0/3). shortcut: only the panel's own clock follows the zone; programs started
// later by wm don't
static void refresh(void)
{
    static char zone[64];
    vui_menu_button_set(sound_button, "", sound_master() > 0 ? "sound" : "muted");

    FILE *f = fopen("/proc/net/status", "r");
    char line[96], name[8], addr[24];
    net_shown[0] = '\0';
    while (f && fgets(line, sizeof(line), f))
        if (sscanf(line, "%7s %23[0-9.]/", name, addr) == 2)
        {
            snprintf(net_shown, sizeof(net_shown), "%s %s", name, addr);
            break;
        }
    if (f)
        fclose(f);
    vui_menu_button_set(net_button, "", net_shown[0] ? "network" : "offline");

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

// ---- the status icons ----
static void on_volume(vui_widget *w, void *ctx)
{
    (void)ctx;
    sound_set_master(vui_slider_value(w));
    refresh();
}

static vui_window *open_sound(vui_widget *w, void *ctx)
{
    (void)ctx;
    int v = sound_master();
    vui_window *pop = vui_popup_under(w);
    if (pop == NULL)
        return NULL;
    vui_label_look(vui_label(vui_root(pop), v < 0 ? _("no sound server") : _("Volume")), VUI_SMALL, VUI_COLOUR(text_muted));
    if (v >= 0)
        vui_slider(vui_root(pop), 0, 100, v, on_volume, NULL);
    return pop;
}

static void on_net(int id, void *ctx) { (void)id, (void)ctx; wm_spawn("settings Network"); }

static vui_window *open_net(vui_widget *w, void *ctx)
{
    (void)ctx;
    const struct vui_menu_item items[] = { { .text = net_shown[0] ? net_shown : _("no network"), .flags = VUI_MENU_SECTION },
                                           { .text = _("Network settings\u2026"), .icon = "settings" } };
    return vui_menu_under(w, items, COUNT(items), on_net, NULL);
}

static bool ime_on;
static void on_ime(int id, void *ctx) { (void)id, (void)ctx; wm_send(WM_REQ_IME_TOGGLE, 2, NULL); }

static vui_window *open_ime(vui_widget *w, void *ctx) // M39b
{
    (void)ctx;
    const struct vui_menu_item items[] = { { .text = _("Input method"), .flags = ime_on ? VUI_MENU_CHECKED : 0, .keys = "Ctrl Space" } };
    return vui_menu_under(w, items, COUNT(items), on_ime, NULL);
}

// ---- the vel menu (M37b) ----
enum { VEL_ABOUT, VEL_SHORTCUTS, VEL_SETTINGS, VEL_PACKAGES, VEL_FORCE_QUIT, VEL_LOCK, VEL_SWITCH, VEL_LOG_OUT, VEL_RESTART, VEL_SHUT_DOWN, VEL_RECENT };
static char updates_badge[32]; // "Update 1.2"

static void quit_with(void *status)
{
    wm_quit((uint32_t)(long)status);
}

static void kill_window(void *id)
{
    wm_kill((uint32_t)(long)id);
}

static struct app { char file[256], name[64], exec[320], prog[64]; } apps[MAX_APPS]; // file: in /usr/share/apps, or a bundle's path
static int napps;
static int recent_apps(int *out);

static void on_vel(int index, void *ctx)
{
    (void)ctx;
    static const char *const title[] = { [VEL_LOG_OUT] = N_("Log out"), [VEL_RESTART] = N_("Restart"), [VEL_SHUT_DOWN] = N_("Shut down") };
    static const char *const ask[] = { [VEL_LOG_OUT] = N_("Log out now? Unsaved work in open windows is lost."),
                                       [VEL_RESTART] = N_("Restart the computer now? Unsaved work in open windows is lost."),
                                       [VEL_SHUT_DOWN] = N_("Shut down the computer now? Unsaved work in open windows is lost.") };
    static const long status[] = { [VEL_LOG_OUT] = 0, [VEL_RESTART] = WM_EXIT_REBOOT, [VEL_SHUT_DOWN] = WM_EXIT_SHUTDOWN };
    if (index >= VEL_RECENT && index - VEL_RECENT < napps)
        wm_spawn(apps[index - VEL_RECENT].exec);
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
                        _("Super or Alt+F1: this menu\nAlt+Tab: the next window\nSuper+arrows: half of the screen, all of it, back\nAlt+F4: close the window\nTab, Shift+Tab: the next control\n"
                        "Enter: the default button\nEsc: Cancel, or close a menu\nCtrl+Alt+L: lock the screen\n"
                        "Ctrl+Alt+Esc: force quit\nPrint Screen: a screenshot\n"
                        "In apps: Ctrl+N new, O open, S save, W close, Q quit, Z undo, Y redo,\nX cut, C copy, V paste, A all, F find, G go to line"));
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
    case VEL_SWITCH: wm_switch_user(); break;
    case VEL_LOG_OUT:
    case VEL_RESTART:
    case VEL_SHUT_DOWN:
        vui_confirm(_(title[index]), ask[index], quit_with, (void *)status[index]);
        break;
    }
}

static vui_window *open_vel(vui_widget *w, void *ctx)
{
    (void)ctx;
    char log_out[64];
    const char *user = getenv("USER");
    snprintf(log_out, sizeof(log_out), _("Log out %s\u2026"), user ? user : "");
    struct vui_menu_item recent[5];
    int which[5], n = recent_apps(which);
    for (int i = 0; i < n; i++)
        recent[i] = (struct vui_menu_item){ .text = _(apps[which[i]].name), .id = VEL_RECENT + which[i], .icon = apps[which[i]].file };
    const struct vui_menu_item items[] = {
        { .text = _("About vel-os"), .id = VEL_ABOUT }, { .text = _("Keyboard shortcuts"), .id = VEL_SHORTCUTS }, { 0 },
        { .text = _("Settings\u2026"), .id = VEL_SETTINGS, .icon = "settings" },
        { .text = _("Packages\u2026"), .id = VEL_PACKAGES, .icon = "store", .badge = updates_badge[0] ? updates_badge : NULL }, { 0 },
        { .text = _("Recent apps"), .flags = n ? 0 : VUI_MENU_DISABLED, .sub = n ? recent : NULL, .nsub = n }, { 0 },
        { .text = _("Force quit\u2026"), .id = VEL_FORCE_QUIT, .keys = "Ctrl Alt Esc" }, { 0 },
        { .text = _("Lock screen"), .id = VEL_LOCK, .keys = "Ctrl Alt L" },
        { .text = _("Switch user"), .id = VEL_SWITCH, .flags = getenv("WM_CAN_SWITCH") ? 0 : VUI_MENU_DISABLED },
        { .text = log_out, .id = VEL_LOG_OUT },
        { .text = _("Restart\u2026"), .id = VEL_RESTART }, { .text = _("Shut down\u2026"), .id = VEL_SHUT_DOWN },
    };
    return vui_menu_open(w->win, w->x + (vui_rtl() ? -3 : 3), 0, w->w, THEME_PANEL_H + 5, 'b', items, COUNT(items), on_vel, NULL); // at (6, 30)
}

// ---- the focused window's menus (M37b) ----
static int menus_window = -1, nmenu_items;
static char menu_text[32][64];          // "Menu\tItem\tCtrl S", as wm sent them
static const char *menu_labels[32][32]; // [menu][item]: the item's text after the tab
static int menu_ids[32][32], menu_count[32];

static void on_app_menu_pick(int item, void *menu)
{
    wm_menu_pick((uint32_t)menus_window, (uint32_t)menu_ids[(long)menu][item]);
}

static vui_window *open_app_menu(vui_widget *w, void *menu)
{
    long m = (long)menu;
    struct vui_menu_item items[64];
    return vui_menu_under(w, items, vui_menu_items(menu_labels[m], menu_count[m], items), on_app_menu_pick, menu);
}

static int focused_window(void)
{
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].open && windows[i].focused && !windows[i].minimized)
            return i;
    return -1;
}

// the Window menu, the same for every program
enum { WINDOW_MINIMIZE = 100, WINDOW_CLOSE };

static void on_window_menu(int id, void *ctx)
{
    (void)ctx;
    if (id < MAX_WINDOWS)
        wm_raise(id);
    else if (focused_window() >= 0 && id == WINDOW_MINIMIZE)
        wm_minimize(focused_window());
    else if (focused_window() >= 0)
        wm_close(focused_window());
}

static vui_window *open_window_menu(vui_widget *w, void *ctx)
{
    (void)ctx;
    struct vui_menu_item items[MAX_WINDOWS + 3] = { { .text = _("Minimize"), .id = WINDOW_MINIMIZE },
                                                    { .text = _("Close"), .id = WINDOW_CLOSE, .keys = "Alt F4" }, { 0 } };
    int n = 3, at = focused_window();
    for (int i = 0; i < MAX_WINDOWS && at >= 0; i++)
        if (windows[i].open && strcmp(windows[i].app, windows[at].app) == 0)
            items[n++] = (struct vui_menu_item){ .text = windows[i].title, .id = i, .flags = i == at ? VUI_MENU_CHECKED : windows[i].minimized ? VUI_MENU_MUTED : 0 };
    return vui_menu_under(w, items, n, on_window_menu, NULL);
}

// a button per menu, in the order the window gave them
static int menus_timer;
static void show_menus(vui_window *w, void *ctx)
{
    (void)w, (void)ctx;
    menus_timer = 0;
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
    bool has_window = false;
    for (int m = 0; m < nmenus; m++)
    {
        vui_menu_button(menus_box, VUI_NORMAL, names[m], NULL, open_app_menu, (void *)(long)m);
        has_window |= strcmp(names[m], _("Window")) == 0;
    }
    if (!has_window && focused_window() >= 0)
        vui_menu_button(menus_box, VUI_NORMAL, _("Window"), NULL, open_window_menu, NULL);
    vui_changed(menus_box);
}

static void menus_changed(void) // the items come one by one: the buttons are made once
{
    if (menus_timer <= 0)
        menus_timer = vui_timer(win, 1, false, show_menus, NULL);
}

// UI.md: below 1024 px only the vel menu, the program and the clock; the date is a setting
static void show_items(void)
{
    bool narrow = vui_root(win)->w && vui_root(win)->w < 1024;
    struct { vui_widget *w; bool hidden; } items[] = { { menus_box, false }, { ime_button, narrow }, { sound_button, narrow }, { net_button, narrow },
                                                       { date_label, narrow || vel_setting_int("panel-date", 1) == 0 } };
    static bool was_narrow;
    if (narrow != was_narrow)
    {
        while (narrow && menus_box->first) // the box itself stays: it is the space between the two sides
            vui_destroy(menus_box->first);
        if (!narrow)
            menus_changed();
        was_narrow = narrow;
    }
    bool changed = false;
    for (int i = 0; i < COUNT(items); i++)
        if (((items[i].w->flags & VUI_HIDDEN) != 0) != items[i].hidden)
        {
            items[i].w->flags ^= VUI_HIDDEN;
            changed = true;
        }
    if (changed)
    {
        vui_box_set(menus_box, 0, 0); // laid out again
        vui_invalidate(vui_root(win));
    }
}

static int app_of_prog(const char *prog);

// the last five programs whose first window opened, `recent-apps` in the settings: their files, the newest first
static int recent_apps(int *out)
{
    char kept[512];
    int n = 0;
    vel_setting("recent-apps", kept, sizeof(kept), "");
    for (char *s = strtok(kept, ":"); s && n < 5; s = strtok(NULL, ":"))
        for (int i = 0; i < napps; i++)
            if (strcmp(apps[i].file, s) == 0)
                out[n++] = i;
    return n;
}

static void app_started(const char *prog)
{
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].open && strcmp(windows[i].app, prog) == 0)
            return; // another window of it
    int a = app_of_prog(prog), old[5];
    if (a < 0)
        return;
    int n = recent_apps(old), kept = 1;
    char list[512];
    snprintf(list, sizeof(list), "%s", apps[a].file);
    for (int i = 0; i < n && kept < 5; i++)
        if (old[i] != a && strlen(list) + strlen(apps[old[i]].file) + 2 < sizeof(list))
        {
            strcat(strcat(list, ":"), apps[old[i]].file);
            kept++;
        }
    vel_setting_set("recent-apps", list);
}

static void on_wm_event(vui_window *w, const struct wm_event *e, void *ctx)
{
    (void)w;
    (void)ctx;
    if (e->type == WM_IME) // M39b: the indicator shows the input method's state
    {
        ime_on = e->a != 0;
        vui_menu_button_set(ime_button, ime_on ? "\u62fc" : "EN", NULL);
        return;
    }
    if (e->type == WM_RELOAD) // M37d: Settings changed something
    {
        refresh();
        show_items();
        bool hide = vel_setting_int("dock-autohide", 0) == 1;
        if (dock && hide != autohide)
            vui_window_dock(dock, hide);
        autohide = hide;
        return;
    }
    if (e->type == WM_VEL_MENU)
    {
        vui_menu_button_press(vel_button);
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
        else if (e->b == menus_window && e->a == nmenu_items && nmenu_items < 32 && e->c == 0)
            snprintf(menu_text[nmenu_items++], sizeof(menu_text[0]), "%s", e->text);
        else if (e->b == menus_window && e->a == nmenu_items - 1 && e->c == 2) // the rest of a long one
            strncat(menu_text[e->a], e->text, sizeof(menu_text[0]) - 1 - strlen(menu_text[e->a]));
        if (vui_root(win)->w >= 1024)
            menus_changed();
        return;
    }
    if (e->a < 0 || e->a >= MAX_WINDOWS)
        return;
    if (e->type == WM_APP)
        snprintf(windows[e->a].app, sizeof(windows[e->a].app), "%s", e->text);
    if (e->type != WM_WINDOW)
        return;
    static unsigned uses;
    if (e->b != 0 && !windows[e->a].open)
        app_started(windows[e->a].app);
    if (e->c != 0)
        windows[e->a].used = ++uses;
    windows[e->a].open = e->b != 0;
    windows[e->a].minimized = e->b == 2;
    windows[e->a].focused = e->c != 0;
    snprintf(windows[e->a].title, sizeof(windows[e->a].title), "%s", e->text);
    build_dock();
    int at = focused_window(), app = at >= 0 ? app_of_prog(windows[at].app) : -1;
    vui_label_set_text(app_label, app >= 0 ? _(apps[app].name) : at >= 0 ? windows[at].title : _("Desktop"));
}

// M36c: the vupdate-check service (/etc/vsvc) asks the repository every 6 hours; when its answer names a newer kernel the
// panel says so once per version
static char noticed[16];
static int warned_stale; // M46b: said once per session that the server's newest update is old

// M54c: an app's update waits until it is closed (appupdate, once a day): said once, and in the vel menu while it lasts
static void check_app_updates(void)
{
    static time_t seen;
    static bool ours; // the badge is
    char path[256], name[40] = "";
    struct stat st;
    if (session_path(path, sizeof(path), ".config/vel/updates-waiting") == NULL || stat(path, &st) < 0 || st.st_mtime == seen)
        return;
    seen = st.st_mtime;
    FILE *f = fopen(path, "r");
    if (f != NULL && fgets(name, sizeof(name), f) != NULL)
        name[strcspn(name, "\n")] = '\0';
    if (f != NULL)
        fclose(f);
    if (name[0])
    {
        char text[100];
        snprintf(text, sizeof(text), _("Close %s to update it"), name);
        wm_notify(text);
    }
    if (name[0] ? !updates_badge[0] : ours)
        snprintf(updates_badge, sizeof(updates_badge), "%s", name[0] ? _("App update") : "");
    ours = name[0] && strcmp(updates_badge, _("App update")) == 0;
}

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
        snprintf(updates_badge, sizeof(updates_badge), _("Update %s"), version);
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
        check_app_updates();
    }
    dock_tick();
    show_items();
    time_t now = time(NULL);
    struct tm tm;

    char text[8];
    localtime_r(&now, &tm);
    strftime(text, sizeof(text), "%H:%M", &tm);
    if (strcmp(text, clock_shown) != 0) // redraw once a minute, not every tick
    {
        strcpy(clock_shown, text);
        vui_menu_button_set(clock_button, text, NULL);
        char day[8], month[8], date[32];
        strftime(day, sizeof(day), "%a", &tm);
        strftime(month, sizeof(month), "%b", &tm);
        snprintf(date, sizeof(date), _("%s %d %s"), _(day), tm.tm_mday, _(month)); // "Sat 5 Dec"
        if (strcmp(date, date_shown) != 0)
        {
            strcpy(date_shown, date);
            vui_label_set_text(date_label, date);
        }
    }
}

// strftime's short names (mlibc's are English unless the program sets a locale), for tools/po-check.py:
// N_("Mon") N_("Tue") N_("Wed") N_("Thu") N_("Fri") N_("Sat") N_("Sun") N_("Jan") N_("Feb") N_("Mar") N_("Apr") N_("May")
// N_("Web browser") (ports/netsurf) N_("Jun") N_("Jul") N_("Aug") N_("Sep") N_("Oct") N_("Nov") N_("Dec")

// ---- the calendar under the clock (M37b) ----
static void calendar_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    *pw = 7 * 28;
    *ph = 8 * 20;
}

static void calendar_draw(vui_widget *w)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    static const int days_in[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int year = tm.tm_year + 1900, days = days_in[tm.tm_mon] + (tm.tm_mon == 1 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
    char text[32];
    static const char *const months[] = { N_("January"), N_("February"), N_("March"), N_("April"), N_("May "), N_("June"), N_("July"),
                                         N_("August"), N_("September"), N_("October"), N_("November"), N_("December") }; // "May ": the short one is "May"
    snprintf(text, sizeof(text), "%s %d", _(months[tm.tm_mon]), year);
    vui_text(w->win, w->x + (w->w - vui_text_width(text)) / 2, w->y + 2, text, vui_theme.strong);
    static const char *const names[] = { N_("Mo"), N_("Tu"), N_("We"), N_("Th"), N_("Fr"), N_("Sa"), N_("Su") };
    for (int d = 0; d < 7; d++)
    {
        const char *name = _(names[(d + 7 - vui_week_sunday()) % 7]);
        vui_text(w->win, w->x + d * 28 + (28 - vui_text_width(name)) / 2, w->y + 22, name, vui_theme.disabled);
    }
    int col = (tm.tm_wday + 6 + vui_week_sunday() + 35 - (tm.tm_mday - 1)) % 7; // the 1st's (mlibc's mktime gives no weekday)
    for (int day = 1, row = 0; day <= days; day++)
    {
        int x = w->x + col * 28, y = w->y + 42 + row * 20;
        snprintf(text, sizeof(text), "%d", day);
        if (day == tm.tm_mday)
            vui_fill_round(w->win, x + 2, y, 24, 18, THEME_RADIUS_ITEM, vui_theme.accent_on);
        vui_text(w->win, x + (28 - vui_text_width(text)) / 2, y + 1, text, day == tm.tm_mday ? vui_theme.strong : vui_theme.fg);
        if (++col == 7)
            col = 0, row++;
    }
}

static const struct vui_ops calendar_ops = { calendar_measure, NULL, calendar_draw, NULL, NULL };

static vui_window *open_calendar(vui_widget *w, void *ctx)
{
    (void)ctx;
    vui_window *cal = vui_popup_under(w);
    if (cal)
        vui_widget_init(calloc(1, sizeof(vui_widget)), vui_root(cal), &calendar_ops);
    return cal;
}

// ---- the dock (M37c) ----
// ~/.config/dock: a line per pinned program (its file in /usr/share/apps); dock-autohide in the settings hides it until
// the pointer reaches the bottom
#define TILE 38 // and 8 px under it for the dot

static vui_widget *dock_row;
static int npinned;
static char pinned[MAX_APPS][32];
static long long launched_ms[MAX_APPS]; // the dock started it: its dot blinks until a window shows, 10 s at most

struct tile {
    vui_widget w;
    int app;        // in apps[], or -1: a running program that has no entry
    char prog[24], label[32];
    bool pressed;
};
static vui_window *tile_menu_win; // the open right-click menu, and the program it is for
static char tile_menu_prog[24];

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
    (void)w;
    *pw = TILE;
    *ph = TILE + 8;
}

static void tile_draw(vui_widget *w)
{
    struct tile *t = (struct tile *)w;
    const struct vel_theme *c = vui_palette();
    bool held = t->pressed || (tile_menu_win && strcmp(tile_menu_prog, t->prog) == 0);
    vui_fill_round(w->win, w->x, w->y, TILE, TILE, 10, held ? c->tile_pressed : c->tile);
    const char *icon = t->app >= 0 ? apps[t->app].file : t->prog;
    uint32_t tint = strcmp(icon, "files") == 0 ? c->sand : strcmp(icon, "edit") == 0 ? c->accent : c->icon;
    if (!vui_icon(w->win, icon, w->x + 9, w->y + 9, 20, tint))
        vui_icon(w->win, "app", w->x + 9, w->y + 9, 20, tint);
    if (windows_of(t->prog, NULL) > 0 || (launching(t->app) && now_ms() / 400 % 2 == 0))
        vui_fill_round(w->win, w->x + TILE / 2 - 2, w->y + TILE + 3, 4, 4, 2, c->dot);
}

static void blink(vui_window *w, void *ctx) // while a program starts: its dot, then its window's or none
{
    (void)w, (void)ctx;
    static int timer;
    bool any = false;
    for (int a = 0; a < napps; a++)
        if (launched_ms[a] && !launching(a))
            launched_ms[a] = 0;
        else
            any |= launched_ms[a] != 0;
    vui_invalidate(dock_row);
    if (any && timer <= 0)
        timer = vui_timer(dock, 400, true, blink, NULL);
    else if (!any && timer > 0)
    {
        vui_timer_cancel(dock, timer);
        timer = 0;
    }
}

static void launch(int app)
{
    wm_spawn(apps[app].exec);
    launched_ms[app] = now_ms();
    blink(dock, NULL);
}

static void raise_all(int *ids, int n) // the most recent one last, so on top
{
    for (int done = 0; done < n; done++)
    {
        int first = -1;
        for (int i = 0; i < n; i++)
            if (ids[i] >= 0 && (first < 0 || windows[ids[i]].used < windows[ids[first]].used))
                first = i;
        wm_raise(ids[first]);
        ids[first] = -1;
    }
}

// a click: starts the program, or raises its most recent window (all of them if all are minimized)
static void tile_click(struct tile *t)
{
    int ids[MAX_WINDOWS], n = windows_of(t->prog, ids), best = -1;
    for (int i = 0; i < n; i++)
        if (!windows[ids[i]].minimized && (best < 0 || windows[ids[i]].used > windows[best].used))
            best = ids[i];
    if (best >= 0)
        wm_raise(best);
    else if (n > 0)
        raise_all(ids, n);
    else if (t->app >= 0)
        launch(t->app);
}

// the right-click menu
enum { ACT_NEW = MAX_WINDOWS, ACT_SHOW_ALL, ACT_PIN, ACT_LOGIN, ACT_QUIT }; // below them: raise that window

static void on_tile_menu(int id, void *ctx)
{
    (void)ctx;
    int ids[MAX_WINDOWS], n = windows_of(tile_menu_prog, ids), app = app_of_prog(tile_menu_prog);
    if (id < MAX_WINDOWS)
        wm_raise(id);
    else if (id == ACT_SHOW_ALL)
        raise_all(ids, n);
    else if (id == ACT_QUIT)
        for (int i = 0; i < n; i++)
            wm_close(ids[i]);
    else if (app < 0)
        return; // it went away meanwhile
    else if (id == ACT_NEW)
        n ? (void)wm_spawn(apps[app].exec) : launch(app);
    else if (id == ACT_LOGIN)
        at_login(apps[app].exec, true);
    else
    {
        int at = pin_index(apps[app].file);
        if (at >= 0)
            memmove(pinned[at], pinned[at + 1], (size_t)(--npinned - at) * sizeof(pinned[0]));
        else if (npinned < MAX_APPS)
            snprintf(pinned[npinned++], sizeof(pinned[0]), "%s", apps[app].file);
        save_pins();
        build_dock();
    }
}

static void tile_menu_closed(vui_window *menu, void *ctx)
{
    (void)menu, (void)ctx;
    tile_menu_win = NULL;
    vui_invalidate(dock_row);
}

static void tile_menu(struct tile *t)
{
    int ids[MAX_WINDOWS], n = windows_of(t->prog, ids), k = 0;
    struct vui_menu_item items[MAX_WINDOWS + 12];
#define ITEM(...) (items[k++] = (struct vui_menu_item){ __VA_ARGS__ })
    if (n > 0)
        ITEM(.text = _("Windows"), .flags = VUI_MENU_SECTION);
    for (int i = 0; i < n; i++)
        ITEM(.text = windows[ids[i]].title, .id = ids[i], .flags = windows[ids[i]].minimized ? VUI_MENU_MUTED : windows[ids[i]].focused ? VUI_MENU_CHECKED : 0);
    if (n > 0)
        ITEM(.text = NULL);
    if (t->app >= 0)
    {
        if (n > 0)
            ITEM(.text = _("New window"), .id = ACT_NEW, .keys = "Ctrl N");
        else
            ITEM(.text = _("Open"), .id = ACT_NEW);
    }
    if (n > 0)
        ITEM(.text = _("Show all windows"), .id = ACT_SHOW_ALL);
    if (t->app >= 0)
    {
        bool pin = pin_index(apps[t->app].file) >= 0;
        ITEM(.text = NULL);
        ITEM(.text = _("Keep in dock"), .id = ACT_PIN, .icon = pin ? "pin" : NULL);
        ITEM(.text = _("Open at login"), .id = ACT_LOGIN, .flags = at_login(apps[t->app].exec, false) ? VUI_MENU_CHECKED : 0);
    }
    if (n > 0)
    {
        ITEM(.text = NULL);
        ITEM(.text = _("Quit"), .id = ACT_QUIT, .keys = "Ctrl Q");
    }
#undef ITEM
    snprintf(tile_menu_prog, sizeof(tile_menu_prog), "%s", t->prog);
    // 6 px over the dock, whose outline is 1 px outside its window, as the menu's is
    vui_window *menu = vui_menu_open(dock, t->w.x, -8, TILE, 0, 'a', items, k, on_tile_menu, NULL);
    if (menu)
        vui_menu_on_close(menu, tile_menu_closed, NULL);
    tile_menu_win = menu;
}

static int tile_event(vui_widget *w, const struct vui_event *e)
{
    struct tile *t = (struct tile *)w;
    bool in = e->x >= w->x && e->x < w->x + w->w && e->y >= w->y && e->y < w->y + w->h;
    if (e->type == VUI_POINTER_DOWN && e->button == 1)
    {
        tile_menu(t);
        vui_invalidate(w);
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

// the pinned programs, then the running ones, Settings last
static void build_dock(void)
{
    if (dock == NULL)
        return;
    int want[MAX_APPS + MAX_WINDOWS], n = 0; // an app's index, or -1 - a window's of a program without an entry
    int settings = app_named("settings");
    for (int i = 0; i < npinned; i++)
        if (app_named(pinned[i]) >= 0 && app_named(pinned[i]) != settings)
            want[n++] = app_named(pinned[i]);
    for (int i = 0; i < MAX_WINDOWS; i++)
    {
        int a = windows[i].open ? app_of_prog(windows[i].app) : -1;
        bool have = !windows[i].open || windows[i].app[0] == '\0' || strcmp(windows[i].app, "panel") == 0 || (a >= 0 && a == settings);
        for (int k = 0; k < n && !have; k++)
            have = want[k] >= 0 ? want[k] == a || strcmp(apps[want[k]].prog, windows[i].app) == 0
                                : strcmp(windows[-1 - want[k]].app, windows[i].app) == 0;
        if (!have)
            want[n++] = a >= 0 ? a : -1 - i;
    }
    if (settings >= 0)
        want[n++] = settings;
    int k = 0; // the same tiles: only their dots may have changed, and one may be pressed
    for (vui_widget *w = dock_row->first; w && k <= n; w = w->next, k++)
        if (k == n || strcmp(((struct tile *)w)->prog, want[k] >= 0 ? apps[want[k]].prog : windows[-1 - want[k]].app) != 0
            || ((struct tile *)w)->app != (want[k] >= 0 ? want[k] : -1))
            k = n + 1;
    if (k == n)
        return vui_invalidate(dock_row);
    while (dock_row->first)
        vui_destroy(dock_row->first);
    for (int i = 0; i < n; i++)
        add_tile(want[i] >= 0 ? want[i] : -1, want[i] >= 0 ? NULL : windows[-1 - want[i]].app);
    vui_window_fit(dock);
}

// every second: a changed ~/.config/dock or /usr/share/apps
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
    int screen_w = getenv("WM_SCREEN") ? atoi(getenv("WM_SCREEN")) : 0; // "WIDTHxHEIGHT", from wm
    win = vui_window_new("panel", 0, THEME_PANEL_H);
    if (win == NULL)
    {
        fprintf(stderr, "panel: run me from wm\n");
        return 1;
    }
    vui_window_panel(win);
    vui_window_screen_width(win, screen_w > 0 ? screen_w : 1024);
    vui_box_set(vui_root(win), 0, 0);
    vui_widget *bar = vui_hbox(vui_root(win)); // 12 px at each end, 16 between items: a menu button has 8 on each side
    vui_line(vui_root(win), VUI_COLOUR(outline));
    vui_expand(bar);
    vui_box_colour(bar, VUI_COLOUR(chrome));
    vui_box_set(bar, 0, 0);
    vui_gap(bar, 4);
    vel_button = vui_menu_button(bar, VUI_STRONG, "vel", NULL, open_vel, NULL);
    vui_gap(bar, 8);
    app_label = vui_label(bar, _("Desktop"));
    vui_label_look(app_label, VUI_STRONG, VUI_COLOUR(text_strong));
    vui_gap(bar, 8);
    menus_box = vui_hbox(bar);
    vui_box_colour(menus_box, VUI_COLOUR(chrome));
    vui_box_set(menus_box, 0, 0);
    vui_expand(menus_box);
    ime_button = vui_menu_button(bar, VUI_NORMAL, "EN", NULL, open_ime, NULL); // M39b: the input method (Ctrl+Space too)
    sound_button = vui_menu_button(bar, VUI_NORMAL, "", "sound", open_sound, NULL);
    net_button = vui_menu_button(bar, VUI_NORMAL, "", "network", open_net, NULL);
    vui_gap(bar, 8);
    date_label = vui_label(bar, "Mon 1 Jan");
    vui_label_look(date_label, VUI_NORMAL, VUI_COLOUR(text_secondary));
    vui_gap(bar, 8);
    clock_button = vui_menu_button(bar, VUI_STRONG, "00:00", NULL, open_calendar, NULL);
    vui_gap(bar, 4);
    refresh();
    vui_on_event(win, on_wm_event, NULL);
    load_pins();
    autohide = vel_setting_int("dock-autohide", 0) == 1;
    dock = vui_window_new("dock", 0, 0); // M37c: wm puts it at the bottom
    if (dock)
    {
        vui_window_dock(dock, autohide);
        vui_widget *root = vui_root(dock), *middle;
        vui_box_set(root, 0, 0);
        vui_box_colour(root, VUI_COLOUR(chrome));
        vui_gap(root, 6); // UI.md's padding, 7 and 9, less the outline wm draws
        middle = vui_hbox(root);
        vui_box_set(middle, 0, 0);
        vui_box_colour(middle, VUI_COLOUR(chrome));
        vui_gap(middle, 8);
        dock_row = vui_hbox(middle);
        vui_box_set(dock_row, 0, 9);
        vui_box_colour(dock_row, VUI_COLOUR(chrome));
        vui_gap(middle, 8);
    }
    tick(win, NULL);
    vui_timer(win, 1000, true, tick, NULL);
    watch_background(win);
    return vui_run(win) < 0;
}
