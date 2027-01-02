// panel (M27): the desktop's bar, a wm client docked at the top of the screen (WM_REQ_PANEL), as docs/UI.md draws it.
// From left to right: the vel menu (M37b: About, Settings, Packages, Recent apps, Force quit, Lock screen, and Log out,
// Restart and Shut down, which ask first and end wm with the status init acts on: wm.h, WM_REQ_QUIT), the focused
// window's program and its menus, the input method, sound and network icons (the control center), the date and the clock, which opens a month
// calendar. M37c: the program also draws the dock, a second surface (WM_REQ_DOCK) with a tile for each pinned program of
// /usr/share/apps (a file per program with Name= and Exec= lines, whose name is also its icon's; Exec is what
// WM_REQ_SPAWN starts), then the running ones (wm says each window's program, WM_APP), Settings last.
// M37b part 2: the focused window's menus (wm passes them as WM_MENU events; a pick goes back with WM_REQ_MENU_PICK),
// and Ctrl+Alt+Esc opens Force quit (WM_FORCE_QUIT).
#define _GNU_SOURCE // struct ucred
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <velos/vui.h>
#include <velos/settings.h>
#include <velos/theme.h>
#include "apps.h"
#include "session.h"
#include "sound.h"
#include "wm.h"

#define MAX_WINDOWS 16

static vui_window *win;
static vui_widget *vel_button, *app_label, *menus_box, *ime_button, *sound_button, *net_button, *clock_button, *bell_button;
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
#include "notices.h"
#include "events.h"
#include "activities.h"

// every 5 s (M32c) and on WM_RELOAD: the sound and network icons
static void refresh(void)
{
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
}

// ---- the status icons ----
static void on_volume(vui_widget *w, void *ctx)
{
    (void)ctx;
    sound_set_master(vui_slider_value(w));
    refresh();
}

static void on_dark(vui_widget *w, void *ctx) { (void)ctx; vui_theme_set(vui_checkbox_checked(w) ? "dark" : "light"); }

static vui_widget *control_row(vui_window *pop, const char *text)
{
    vui_widget *row = vui_hbox(vui_root(pop));
    vui_box_set(row, 0, 8);
    vui_box_colour(row, VUI_COLOUR(menu));
    vui_expand(vui_label(row, text));
    return row;
}

static void on_net(vui_widget *w, void *ctx)
{
    (void)ctx;
    wm_spawn("settings Network");
    vui_quit(w->win);
}

// the control center: one popup for the network, the volume, silent mode and dark mode, under either icon
static vui_window *open_controls(vui_widget *w, void *ctx)
{
    (void)ctx;
    int v = sound_master();
    char theme[16];
    vel_setting("theme", theme, sizeof(theme), "dark");
    vui_window *pop = vui_popup_under(w);
    if (pop == NULL)
        return NULL;
    vui_box_set(vui_root(pop), 12, 10);
    vui_tool(control_row(pop, net_shown[0] ? net_shown : _("no network")), _("Network settings\u2026"), "settings", on_net, NULL);
    vui_line(vui_root(pop), VUI_COLOUR(separator));
    vui_widget *row = control_row(pop, v < 0 ? _("no sound server") : _("Volume"));
    if (v >= 0)
        vui_name(vui_slider(row, 0, 100, v, on_volume, NULL), _("Volume"));
    vui_line(vui_root(pop), VUI_COLOUR(separator));
    vui_name(vui_checkbox(control_row(pop, _("Silent mode")), "", silent_now(), on_silent, NULL), _("Silent mode"));
    vui_name(vui_checkbox(control_row(pop, _("Dark mode")), "", strcmp(theme, "light") != 0, on_dark, NULL), _("Dark mode"));
    return pop;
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
enum { VEL_ABOUT, VEL_SHORTCUTS, VEL_SEARCH, VEL_APPS, VEL_SETTINGS, VEL_PACKAGES, VEL_FORCE_QUIT, VEL_LOCK, VEL_SWITCH, VEL_LOG_OUT, VEL_RESTART, VEL_SHUT_DOWN, VEL_RECENT };
static char updates_badge[32]; // "Update 1.2"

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
                        _("Super or Alt+F1: this menu\nAlt+Space: search\nSuper+A: all apps\nAlt+Tab: the next window\nSuper+arrows: half of the screen, all of it, back\nAlt+F4: close the window\nTab, Shift+Tab: the next control\n"
                        "Enter: the default button\nEsc: Cancel, or close a menu\nCtrl+Alt+L: lock the screen\n"
                        "Ctrl+Alt+Esc: force quit\nPrint Screen: a screenshot\n"
                        "In apps: Ctrl+N new, O open, S save, W close, Q quit, Z undo, Y redo,\nX cut, C copy, V paste, A all, F find, G go to line"));
        break;
    case VEL_SEARCH: wm_spawn("search --overlay"); break;
    case VEL_APPS: wm_spawn("search --apps"); break;
    case VEL_SETTINGS: wm_spawn("settings"); break;
    case VEL_PACKAGES: wm_spawn("store"); break;
    case VEL_FORCE_QUIT:
        for (int i = 0; i < MAX_WINDOWS; i++)
            if (windows[i].open && windows[i].focused)
            {
                char text[96];
                snprintf(text, sizeof(text), _("Force quit %s? Its unsaved work is lost."), windows[i].title);
                vui_confirm(_("Force quit"), text, _("Force quit"), kill_window, (void *)(long)i);
                return;
            }
        vui_message_box(_("Force quit"), _("No window has the keys: click the one to quit first."));
        break;
    case VEL_LOCK: wm_lock(); break;
    case VEL_SWITCH: wm_switch_user(); break;
    case VEL_LOG_OUT:
    case VEL_RESTART:
    case VEL_SHUT_DOWN:
        vui_confirm(_(title[index]), _(ask[index]), _(title[index]), quit_with, (void *)status[index]);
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
        { .text = _("Search"), .id = VEL_SEARCH, .icon = "search", .keys = "Alt Space" },
        { .text = _("All apps"), .id = VEL_APPS, .icon = "grid", .keys = "Super A" },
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

// UI.md: below 1024 px only the vel menu, the program, the sound icon (the control center) and the clock; the date is a setting
static void show_items(void)
{
    bool narrow = vui_root(win)->w && vui_root(win)->w < 1024;
    struct { vui_widget *w; bool hidden; } items[] = { { menus_box, false }, { ime_button, narrow }, { sound_button, false }, { net_button, narrow }, { bell_button, narrow } };
    vui_menu_button_lead(clock_button, narrow || vel_setting_int("panel-date", 1) == 0 ? "" : date_shown);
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
        clock_shown[0] = '\0'; // the time zone, perhaps
        refresh();
        show_items();
        bell_update();
        center_changed();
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
        notify_system(text, "", NOTIFY_NORMAL, "");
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
        notify_system(text, "", NOTIFY_NORMAL, "store");
    }
    char version[16];
    if (sscanf(line, "update available: %15s", version) == 1 && strcmp(version, noticed) != 0)
    {
        snprintf(noticed, sizeof(noticed), "%s", version);
        char text[80];
        snprintf(text, sizeof(text), _("System update %s available"), version);
        notify_system(text, "", NOTIFY_NORMAL, "store");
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
        bell_update(); // the silent hours
        check_updates();
        check_app_updates();
    }
    dock_tick();
    calendar_tick();
    time_t now = time(NULL);
    struct tm tm;

    char text[8];
    localtime_r(&now, &tm);
    strftime(text, sizeof(text), "%H:%M", &tm);
    if (strcmp(text, clock_shown) != 0) // redraw once a minute, not every tick
    {
        strcpy(clock_shown, text);
        vui_menu_button_set(clock_button, text, NULL);
        char day[8], month[8];
        strftime(day, sizeof(day), "%a", &tm);
        strftime(month, sizeof(month), "%b", &tm);
        snprintf(date_shown, sizeof(date_shown), _("%s %d %s"), _(day), tm.tm_mday, _(month)); // "Sat 5 Dec"
    }
    show_items();
}

// strftime's short names (mlibc's are English unless the program sets a locale), for tools/po-check.py:
// N_("Mon") N_("Tue") N_("Wed") N_("Thu") N_("Fri") N_("Sat") N_("Sun") N_("Jan") N_("Feb") N_("Mar") N_("Apr") N_("May")
// N_("Web browser") (ports/netsurf) N_("Jun") N_("Jul") N_("Aug") N_("Sep") N_("Oct") N_("Nov") N_("Dec")

// ---- the calendar under the clock (M37b) ----
static uint32_t calendar_dots; // the days that have events

static void calendar_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    *pw = 7 * 28;
    *ph = 8 * 20;
}

static void calendar_dot(const struct occurrence *o, void *ctx)
{
    long first = *(long *)ctx, last = floor_div(o->end > o->start ? o->end - 1 : o->start, DAY_MIN);
    for (long d = floor_div(o->start, DAY_MIN); d <= last; d++)
        if (d >= first && d < first + 31)
            calendar_dots |= 1u << (d - first);
}

static void calendar_draw(vui_widget *w)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    int year = tm.tm_year + 1900, days = month_length(year, tm.tm_mon + 1);
    long first = day_number(year, tm.tm_mon + 1, 1);
    calendar_dots = 0;
    events_between(first * DAY_MIN, (first + days) * DAY_MIN, calendar_dot, &first);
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
    int col = (day_weekday(first) + vui_week_sunday()) % 7;
    for (int day = 1, row = 0; day <= days; day++)
    {
        int x = w->x + col * 28, y = w->y + 42 + row * 20;
        snprintf(text, sizeof(text), "%d", day);
        if (day == tm.tm_mday)
            vui_fill_round(w->win, x + 2, y, 24, 18, THEME_RADIUS_ITEM, vui_theme.accent_on);
        vui_text(w->win, x + (28 - vui_text_width(text)) / 2, y + 1, text, day == tm.tm_mday ? 0xFFFFFF : vui_theme.fg);
        if (calendar_dots >> (day - 1) & 1)
            vui_fill_round(w->win, x + 12, y + 14, 4, 4, 2, day == tm.tm_mday ? 0xFFFFFF : vui_theme.accent);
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
// the pointer reaches the bottom. A tile dragged along the dock changes places, dragged off it is unpinned, but one
// dropped on the desktop is linked there and stays; an app dragged here from Files is pinned
#define TILE tile_size() // and 8 px under it for the dot

static int tile_size(void) // smaller where the screen has little room for them
{
    const char *size = getenv("WM_SCREEN");
    return size && atoi(size) * 100 / vui_scale() < 1000 ? 38 : 50;
}

static vui_widget *dock_row;
static int npinned;
static char pinned[MAX_APPS][sizeof(apps[0].file)];
static long long launched_ms[MAX_APPS]; // the dock started it: its dot blinks until a window shows, 10 s at most

struct tile {
    vui_widget w;
    int app;        // in apps[], or -1: a running program that has no entry
    char prog[24], label[32];
    bool pressed, dragged;
};
static vui_window *tile_menu_win; // the open right-click menu, and the program it is for
static char tile_menu_prog[24];
static int mark_x = -1; // where the app that is dragged over the dock would go; -1: none is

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

static int app_of_prog(const char *prog)
{
    for (int i = 0; i < napps; i++)
        if (strcmp(apps[i].prog, prog) == 0)
            return i;
    return -1;
}

static void load_pins(void)
{
    char path[PATH_MAX + 32], line[sizeof(pinned[0]) + 1];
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

// pins file (again) before the pin that is number `at` now; -1: unpins it
static void set_pin(const char *file, int at)
{
    int old = pin_index(file);
    if (old >= 0)
        memmove(pinned[old], pinned[old + 1], (size_t)(--npinned - old) * sizeof(pinned[0]));
    if (old >= 0 && old < at)
        at--;
    if (at >= 0 && npinned < MAX_APPS)
    {
        memmove(pinned[at + 1], pinned[at], (size_t)(npinned++ - at) * sizeof(pinned[0]));
        snprintf(pinned[at], sizeof(pinned[0]), "%s", file);
    }
    save_pins();
    build_dock();
}

// ~/.config/autostart (M32c): a command line per line
static bool at_login(const char *exec, bool toggle)
{
    char path[PATH_MAX + 32], line[sizeof(apps[0].exec) + 1], keep[16][sizeof(line)];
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

static int dots(const char *prog) // one for each open window, three at most
{
    int n = windows_of(prog, NULL);
    return n < 3 ? n : 3;
}

static void tile_draw(vui_widget *w)
{
    struct tile *t = (struct tile *)w;
    const struct vel_theme *c = vui_palette();
    bool held = t->pressed || (tile_menu_win && strcmp(tile_menu_prog, t->prog) == 0);
    int in = held ? 2 : 0; // pressed it is a little smaller
    vui_app_icon(w->win, t->app >= 0 ? apps[t->app].file : t->prog, w->x + in, w->y + in, TILE - 2 * in);
    int n = launching(t->app) ? now_ms() / 400 % 2 == 0 : dots(t->prog);
    for (int i = 0; i < n; i++) // 3 px apart, in the middle
        vui_fill_round(w->win, w->x + TILE / 2 - (7 * n - 3) / 2 + 7 * i, w->y + TILE + 3, 4, 4, 2, c->dot);
    if (mark_x >= 0 && w == dock_row->first) // in the gap beside a tile
        vui_fill_round(w->win, mark_x, w->y, 3, TILE, 1, c->accent);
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

// starts the program, or raises its most recent window (all of them if all are minimized)
static void show_app(const char *prog, int app)
{
    int ids[MAX_WINDOWS], n = windows_of(prog, ids), best = -1;
    for (int i = 0; i < n; i++)
        if (!windows[ids[i]].minimized && (best < 0 || windows[ids[i]].used > windows[best].used))
            best = ids[i];
    if (best >= 0)
        wm_raise(best);
    else if (n > 0)
        raise_all(ids, n);
    else if (app >= 0)
        launch(app);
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
        set_pin(apps[app].file, pin_index(apps[app].file) >= 0 ? -1 : npinned);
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

static bool can_pin(int app) { return app >= 0 && strcmp(apps[app].file, "settings") != 0; } // Settings is always there, last

// what is dragged is "app:" and an app's file (from a tile, search or Files' Applications), or the path of a bundle or of a link
// to an app (from the desktop); a line each
static int dragged_app(const char *line) // in apps[], or -1
{
    int app = app_named(strncmp(line, "app:", 4) == 0 ? line + 4 : line);
    app = app < 0 && line[0] == '/' ? app_link(line) : app;
    return can_pin(app) ? app : -1;
}

static int drop_place(int x, int *mark) // among the pins; mark: the x of the gap there
{
    vui_widget *before = NULL, *last = NULL;
    int at = npinned;
    for (vui_widget *c = dock_row->first; c && !before; c = c->next)
    {
        int app = ((struct tile *)c)->app, pin = can_pin(app) ? pin_index(apps[app].file) : -1;
        if (pin >= 0 && (vui_rtl() ? x > c->x + TILE / 2 : x < c->x + TILE / 2))
            before = c, at = pin;
        else if (pin >= 0)
            last = c;
    }
    vui_widget *beside = before ? before : last ? last : dock_row->first;
    *mark = beside == NULL ? -1 : (beside == last) != vui_rtl() ? beside->x + TILE + 3 : beside->x - 6;
    return at;
}

static bool on_desktop; // the tile that is dragged was dropped there: a link to its app, and it stays pinned

static void on_dock_event(vui_window *w, const struct wm_event *e, void *ctx)
{
    (void)ctx;
    if (e->type != WM_DROP)
        return;
    if (e->c == 2)
    {
        on_desktop = true;
        return;
    }
    int old = mark_x;
    mark_x = -1;
    char *text = e->a >= 0 ? vui_drop_payload() : NULL;
    for (char *line = text ? strtok(text, "\n") : NULL; line && mark_x < 0; line = strtok(NULL, "\n"))
        if (dragged_app(line) >= 0)
            drop_place(e->a, &mark_x);
    free(text);
    if (mark_x != old)
        vui_invalidate(vui_root(w));
}

static void on_dock_drop(vui_window *w, int x, int y, void *ctx)
{
    (void)w, (void)y, (void)ctx;
    int mark, at = drop_place(x, &mark);
    char *text = vui_drop_payload();
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n"))
    {
        int app = dragged_app(line);
        if (app < 0)
            continue;
        set_pin(apps[app].file, at);
        at = pin_index(apps[app].file) + 1;
    }
    free(text);
}

static char dragged_off[sizeof(apps[0].file)];

static void unpin(vui_window *w, void *ctx)
{
    (void)w, (void)ctx;
    if (pin_index(dragged_off) >= 0)
        set_pin(dragged_off, -1);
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
    else if (e->type == VUI_POINTER_MOVE && t->pressed && !in && t->app >= 0)
    {
        char payload[sizeof(apps[0].file) + 4];
        snprintf(payload, sizeof(payload), "app:%s", apps[t->app].file);
        vui_drag_start(dock, t->label, payload);
        t->pressed = false;
        t->dragged = true;
        on_desktop = false;
    }
    else if (e->type == VUI_POINTER_UP && e->button == 0)
    {
        if (t->dragged && !on_desktop && (e->x < -TILE || e->x > vui_root(dock)->w + TILE || e->y < -TILE)) // well off the dock
        {
            snprintf(dragged_off, sizeof(dragged_off), "%s", apps[t->app].file);
            vui_timer(dock, 1, false, unpin, NULL); // not from here: it destroys this tile
        }
        t->dragged = false;
        if (t->pressed && in)
            show_app(t->prog, t->app);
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

// beside them, after a line: all the apps, which is no app itself
static bool waffle_pressed;

static void waffle_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    *pw = 10 + TILE;
    *ph = TILE + 8;
}

static void waffle_draw(vui_widget *w)
{
    const struct vel_theme *c = vui_palette();
    int in = waffle_pressed ? 2 : 0, x = vui_rtl() ? w->x : w->x + 10;
    vui_fill(w->win, vui_rtl() ? w->x + w->w - 1 : w->x, w->y + 4, 1, TILE - 8, c->text_muted);
    vui_icon(w->win, "tile", x + in, w->y + in, TILE - 2 * in, waffle_pressed ? c->tile_pressed : c->tile); // as big as the apps'
    int step = TILE < 50 ? 7 : 9, dot = step / 2 + 1, at = (TILE - 2 * step - dot) / 2;
    for (int i = 0; i < 9; i++)
        vui_fill_round(w->win, x + at + i % 3 * step, w->y + at + i / 3 * step, dot, dot, 1, c->text_strong);
}

static int waffle_event(vui_widget *w, const struct vui_event *e)
{
    if (e->type == VUI_POINTER_DOWN && e->button == 0)
        waffle_pressed = true;
    else if (e->type == VUI_POINTER_UP && waffle_pressed)
    {
        waffle_pressed = false;
        if (e->x >= w->x && e->x < w->x + w->w && e->y >= w->y && e->y < w->y + w->h)
            wm_spawn("search --apps");
    }
    else
        return 0;
    vui_invalidate(w);
    return 1;
}

static const struct vui_ops waffle_ops = { waffle_measure, NULL, waffle_draw, waffle_event, NULL };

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
        {
            load_apps();
            memset(launched_ms, 0, sizeof(launched_ms));
        }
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
                char text[96];
                snprintf(text, sizeof(text), _("Runs in background: %.24s"), e->name);
                notify_system(text, "", NOTIFY_NORMAL, "settings Login\\ items");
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
            char path[300], text[96];
            struct stat st;
            snprintf(path, sizeof(path), "/var/crash/%s", e->len ? e->name : "");
            char *dash = e->len ? strrchr(e->name, '-') : NULL;
            if (dash == NULL || stat(path, &st) < 0 || st.st_uid != getuid())
                continue;
            snprintf(text, sizeof(text), _("%.*s quit unexpectedly"), (int)(dash - e->name < 24 ? dash - e->name : 24), e->name);
            notify_system(text, "", NOTIFY_NORMAL, "logs");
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

// ---- panel --selftest, run by wm: what make test checks of the dock ----

static void drag_tile(const char *file, int x, int y, bool drop) // as wm sends it; drop: (x, y) is on the dock
{
    vui_update(dock);
    vui_widget *w = dock_row->first;
    while (w && (((struct tile *)w)->app < 0 || strcmp(apps[((struct tile *)w)->app].file, file) != 0))
        w = w->next;
    if (w == NULL)
        return;
    struct wm_event e = { .type = WM_POINTER, .a = w->x + 5, .b = w->y + 5, .c = 1 }, d = { .type = WM_DROP, .a = x, .b = y };
    vui_handle_event(dock, &e);
    e.a = x, e.b = y;
    vui_handle_event(dock, &e);
    if (drop)
        vui_handle_event(dock, &d);
    e.c = 0;
    vui_handle_event(dock, &e);
}

static bool pins_are(const char *want) // in the file too
{
    char got[1024] = "";
    load_pins();
    for (int i = 0; i < npinned; i++)
        snprintf(got + strlen(got), sizeof(got) - strlen(got), "%s ", pinned[i]);
    if (strcmp(got, want) != 0)
        printf("panel-selftest: pinned '%s', expected '%s'\n", got, want);
    return strcmp(got, want) == 0;
}

static int mark_at(int x) // while a drag is over the dock at x
{
    vui_update(dock);
    struct wm_event e = { .type = WM_DROP, .a = x, .b = x < 0 ? -1 : 10, .c = 1 };
    vui_handle_event(dock, &e);
    return mark_x;
}

static void end_test(vui_window *w, void *ctx) { (void)ctx, vui_quit(w); }

static void run_for(int ms) // the loop, of a window of its own: one that quit can't run again
{
    vui_window *t = vui_window_new("wait", 200, 120);
    vui_timer(t, ms, false, end_test, NULL);
    vui_run(t);
    vui_window_close(t);
}

static void cards_expire(void)
{
    for (vui_widget *w = banner ? vui_root(banner)->first : NULL; w; w = w->next)
        if (w->ops == &card_ops)
            ((struct card *)w)->until = 1;
    banner_tick(win, NULL);
}

static struct card *card_at(int i)
{
    vui_widget *w = banner ? vui_root(banner)->first : NULL;
    for (; w && (w->ops != &card_ops || i-- > 0);)
        w = w->next;
    return (struct card *)w;
}

static void click_card(struct card *c, int from_right)
{
    vui_update(banner);
    struct wm_event e = { .type = WM_POINTER, .a = c->w.x + c->w.w - from_right, .b = c->w.y + 15, .c = 1 };
    vui_handle_event(banner, &e);
    e.c = 0;
    vui_handle_event(banner, &e);
    run_for(100);
}

static bool activities_work(void) // another program has one with two lines, then ends
{
    pid_t pid = fork();
    if (pid == 0)
    {
        execl("/bin/test", "test", "--activity", (char *)NULL);
        _exit(127);
    }
    for (int i = 0; i < 50 && !(nactivities == 1 && activities[0].m.nlines == 2); i++)
        run_for(100);
    if (nactivities != 1 || activities[0].m.nlines != 2)
        return printf("panel-selftest: %d activities\n", nactivities), waitpid(pid, NULL, 0), false;
    bool ok = true;
    vui_update(win);
    char value[64];
    activity_value(&activities[0].m.line[0], value, sizeof(value));
    int middle = 2 * chip->x + chip->w - vui_root(win)->w;
    if (chip->w <= CHIP_ICON || middle < -1 || middle > 1 || strncmp(value, "1:29:", 5) != 0)
        printf("panel-selftest: the activity is %d wide, %d off the middle, says %s\n", chip->w, middle, value), ok = false;
    struct activity_line own = { .value = "soon" }, over = { .until = 5 };
    activity_value(&own, value, sizeof(value));
    ok = strcmp(value, "soon") == 0 && ok;
    activity_value(&over, value, sizeof(value));
    ok = strcmp(value, "0:00") == 0 && ok;
    activity_popup();
    vui_update(activity_win);
    int rows = 0;
    for (vui_widget *w = activity_win ? vui_root(activity_win)->first : NULL; w; w = w->next)
        rows += w->ops == &row_ops;
    if (rows != 2)
        printf("panel-selftest: the activity's popup has %d lines\n", rows), ok = false;
    waitpid(pid, NULL, 0);
    for (int i = 0; i < 20 && (nactivities || activity_win); i++)
        run_for(100);
    vui_update(win);
    if (nactivities || activity_win || chip->w)
        printf("panel-selftest: the activity stays after its program\n"), ok = false;
    return ok;
}

static bool notices_work(void)
{
    static const char seen[] = "/tmp/panel-notified";
    unlink(seen);
    notices_listen();
    pid_t pid = fork(); // another program sends one, as an app does
    if (pid == 0)
    {
        execl("/bin/test", "test", "--notify", "Hello", "Some words that are too long for one line of the banner, so they go on in the next\nand end", "touch /tmp/panel-notified", (char *)NULL);
        _exit(127);
    }
    int status = -1;
    for (int i = 0; i < 50 && card_at(0) == NULL; i++)
        run_for(100);
    waitpid(pid, &status, 0);
    struct card *c = card_at(0);
    if (status != 0 || c == NULL)
        return printf("panel-selftest: no banner, status %x\n", status), false;
    int lines = notice_lines(c->n.text, CARD_W - CARD_X - 12, 99);
    bool ok = strcmp(c->n.app, "test") == 0 && strcmp(c->n.title, "Hello") == 0 && c->n.file[0] == '\0' && lines >= 2 && lines <= CARD_LINES;
    if (!ok)
        printf("panel-selftest: the banner is '%s' '%s', %d lines\n", c->n.app, c->n.title, lines);
    // three at most, the newest first, the one that stays among them; the same again is still one
    notify_system("stays", "", NOTIFY_URGENT, "");
    for (int i = 0; i < 4; i++)
        notify_system(i < 2 ? "twice" : i == 2 ? "third" : "fourth", "", NOTIFY_NORMAL, "");
    if (card_at(3) || !card_at(2) || strcmp(card_at(0)->n.title, "fourth") != 0 || strcmp(card_at(1)->n.title, "third") != 0 || strcmp(card_at(2)->n.title, "stays") != 0)
        printf("panel-selftest: the wrong banners\n"), ok = false;
    click_card(card_at(2), 15); // the close button
    click_card(card_at(1), 15);
    click_card(card_at(0), 15);
    if (banner)
        printf("panel-selftest: the banners don't close\n"), ok = false;
    struct notice n = { .title = "open", .open = "touch /tmp/panel-notified" };
    notice_add(&n);
    cards_expire();
    if (banner)
        printf("panel-selftest: a banner stays\n"), ok = false;
    notice_add(&n);
    click_card(card_at(0), 100);
    // the center: the last ones, kept on the disk
    int kept = nhist, unread = 0;
    for (int i = 0; i < nhist; i++)
        unread += !hist[i].read;
    history_save(NULL, NULL);
    nhist = 0;
    history_load();
    if (kept != 8 || nhist != kept || unread != 4 || strcmp(hist[0].title, "open") != 0 || strcmp(hist[7].app, "test") != 0 || strcmp(hist[7].open, "touch /tmp/panel-notified") != 0)
        printf("panel-selftest: the history has %d of %d, %d unread\n", nhist, kept, unread), ok = false;
    open_center(bell_button, NULL);
    vui_update(center);
    vui_widget *first = center ? vui_root(center)->last->first->first : NULL; // the scroll area's content's
    if (first == NULL || first->ops != &card_ops || strcmp(((struct card *)first)->n.title, "open") != 0)
        printf("panel-selftest: the center does not show it\n"), ok = false;
    else
    {
        struct wm_event e = { .type = WM_POINTER, .a = first->x + first->w - 15, .b = first->y + 15, .c = 1 };
        vui_handle_event(center, &e);
        e.c = 0;
        vui_handle_event(center, &e);
        run_for(100);
        if (nhist != kept - 1 || !center || hist[0].read != true)
            printf("panel-selftest: closing one in the center left %d\n", nhist), ok = false;
    }
    if (center)
        vui_window_close(center);
    // silent: only in the center, but the system's own apps may be urgent; turned off: nowhere, but the system's go there
    struct notice app = { .prog = "some", .title = "x" }, own = { .prog = "calc", .file = "calc", .title = "x", .urgency = NOTIFY_URGENT }, sys = { .title = "x" };
    silent_set(true);
    int quiet = notice_goes(&app) * 100 + notice_goes(&own) * 10 + notice_goes(&sys);
    silent_set(false);
    app_allowed("notifications", "some", 0), app_allowed("notifications", NOTIFY_SYSTEM, 0);
    int off = notice_goes(&app) * 100 + notice_goes(&own) * 10 + notice_goes(&sys);
    app_allowed("notifications", "some", 1), app_allowed("notifications", NOTIFY_SYSTEM, 1);
    if (quiet != 121 || off != 21 || notice_goes(&app) != NOTICE_BANNER)
        printf("panel-selftest: silent %d, turned off %d\n", quiet, off), ok = false;
    // 22:00 to 7:00: by hand counts until the hours turn next
    struct silent_hours h = { true, "22:00", "07:00" };
    struct tm tm = { .tm_year = 126, .tm_mon = 11, .tm_mday = 30, .tm_hour = 23, .tm_isdst = -1 };
    time_t night = mktime(&tm), hour = 3600;
    if (!silent_at(night, &h, false, 0) || !silent_at(night + 7 * hour, &h, false, 0) || silent_at(night + 8 * hour, &h, false, 0) || silent_at(night - 2 * hour, &h, true, night - 30 * hour)
        || silent_at(night + hour, &h, false, night) || !silent_at(night + 24 * hour, &h, false, night) || !silent_at(night + 12 * hour, &h, true, night + 10 * hour))
        printf("panel-selftest: the silent hours\n"), ok = false;
    h.on = false;
    if (silent_at(night, &h, false, 0) || !silent_at(night, &h, true, night - 300 * hour) || silent_minutes("24:00") >= 0 || silent_minutes("7:05") != 425)
        printf("panel-selftest: silent mode by hand\n"), ok = false;
    struct stat st;
    for (int i = 0; i < 30 && stat(seen, &st) < 0; i++)
        usleep(100000);
    if (stat(seen, &st) < 0)
        printf("panel-selftest: a click opened nothing\n"), ok = false;
    unlink(seen);
    ok = activities_work() && ok;
    unlink(notify_path());
    return ok;
}

static int selftest(void)
{
    static const char far[] = "/home/somebody/Applications/An app with a long name.app";
    npinned = 0;
    set_pin("terminal", 0), set_pin("files", 1), set_pin("calc", 2);
    bool ok = pins_are("terminal files calc ");
    drag_tile("calc", dock_row->first->x - 3, 10, true);
    ok = pins_are("calc terminal files ") && ok;
    drag_tile("calc", vui_root(dock)->w - 1, 10, true); // past the last one, which is Settings
    ok = pins_are("terminal files calc ") && ok;
    drag_tile("files", 10, -10, false); // not far enough
    vui_drag_start(dock, "", "app:calendar\n/no/such.app\napp:settings\napp:edit"); // as Files does; Settings stays the last
    struct wm_event d = { .type = WM_DROP, .a = dock_row->first->x - 3, .b = 10 };
    vui_handle_event(dock, &d);
    ok = pins_are("calendar edit terminal files calc ") && ok;
    vui_drag_start(dock, "", "app:logs");
    vui_update(dock);
    vui_widget *one = dock_row->first, *two = one->next;
    if (mark_at(one->x) != one->x - 6 || mark_at(two->x) != two->x - 6 || mark_at(vui_root(dock)->w - 1) != dock_row->last->x - 6 || mark_at(-1) != -1)
        printf("panel-selftest: the mark is at %d\n", mark_x), ok = false;
    vui_drag_start(dock, "", "/etc/passwd");
    ok = mark_at(one->x) == -1 && pins_are("calendar edit terminal files calc ") && ok; // not an app, and nothing was dropped
    set_pin(far, 0);
    load_pins();
    ok = pin_index(far) == 0 && ok;
    set_pin(far, -1);
    vui_widget *t = dock_row->first; // Calendar, to the desktop: it stays
    struct wm_event p = { .type = WM_POINTER, .a = t->x + 5, .b = t->y + 5, .c = 1 }, on_desk = { .type = WM_DROP, .c = 2 };
    vui_handle_event(dock, &p);
    p.a = 10, p.b = -3 * TILE;
    vui_handle_event(dock, &p);
    vui_handle_event(dock, &on_desk);
    p.c = 0;
    vui_handle_event(dock, &p);
    drag_tile("terminal", 10, -2 * TILE, false);
    run_for(200);
    ok = pins_are("calendar edit files calc ") && ok;
    for (int i = 0; i <= 4; i++) // a dot for each window, three at most
    {
        if (dots("dot-test") != (i < 3 ? i : 3))
            printf("panel-selftest: %d dots for %d windows\n", dots("dot-test"), i), ok = false;
        windows[MAX_WINDOWS - 1 - i].open = true;
        strcpy(windows[MAX_WINDOWS - 1 - i].app, "dot-test");
    }
    vui_window *controls = open_controls(sound_button, NULL);
    vui_widget *dark = controls ? vui_root(controls)->last->last : NULL;
    if (dark)
    {
        vui_update(controls);
        bool was = vui_checkbox_checked(dark);
        int cut = vui_cut_off(vui_root(controls));
        char now[16] = "";
        vui_checkbox_set(dark, false), on_dark(dark, NULL);
        vel_setting("theme", now, sizeof(now), "dark");
        vui_checkbox_set(dark, was), on_dark(dark, NULL);
        if (cut || strcmp(now, "light") != 0)
            printf("panel-selftest: the control center: %d cut off, the theme is %s\n", cut, now), ok = false;
        vui_window_close(controls);
    }
    else
        printf("panel-selftest: no control center\n"), ok = false;
    ok = notices_work() && ok;
    printf(ok ? "panel-selftest: ok\n" : "panel-selftest: FAILED\n");
    return !ok;
}

int main(int argc, char **argv)
{
    int screen_w = getenv("WM_SCREEN") ? atoi(getenv("WM_SCREEN")) : 0; // "WIDTHxHEIGHT", from wm
    win = vui_window_new("panel", 0, THEME_PANEL_H);
    if (win == NULL)
    {
        fprintf(stderr, "panel: run me from wm\n");
        return 1;
    }
    vui_window_panel(win);
    vui_window_glass(win, false);
    vui_window_screen_width(win, screen_w > 0 ? screen_w : 1024);
    vui_box_set(vui_root(win), 0, 0);
    vui_widget *bar = vui_hbox(vui_root(win)); // 12 px at each end, 16 between items: a menu button has 8 on each side
    vui_line(vui_root(win), VUI_COLOUR(outline));
    vui_expand(bar);
    vui_box_set(bar, 0, 0);
    vui_gap(bar, 4);
    vel_button = vui_menu_button(bar, VUI_STRONG, "vel", NULL, open_vel, NULL);
    vui_gap(bar, 8);
    app_label = vui_label(bar, _("Desktop"));
    vui_label_look(app_label, VUI_STRONG, VUI_COLOUR(text_strong));
    vui_gap(bar, 8);
    menus_box = vui_hbox(activity_area(bar));
    vui_box_set(menus_box, 0, 0);
    activity_chip();
    ime_button = vui_menu_button(bar, VUI_NORMAL, "EN", NULL, open_ime, NULL); // M39b: the input method (Ctrl+Space too)
    sound_button = vui_menu_button(bar, VUI_NORMAL, "", "sound", open_controls, NULL);
    net_button = vui_menu_button(bar, VUI_NORMAL, "", "network", open_controls, NULL);
    clock_button = vui_menu_button(bar, VUI_STRONG, "00:00", NULL, open_calendar, NULL);
    bell_button = vui_menu_button(bar, VUI_NORMAL, "", "bell", open_center, NULL);
    vui_gap(bar, 4);
    history_load();
    refresh();
    vui_on_event(win, on_wm_event, NULL);
    load_pins();
    autohide = vel_setting_int("dock-autohide", 0) == 1;
    dock = vui_window_new("dock", 0, 0); // M37c: wm puts it at the bottom
    if (dock)
    {
        vui_window_dock(dock, autohide);
        vui_window_glass(dock, true);
        vui_on_drop(dock, on_dock_drop, NULL);
        vui_on_event(dock, on_dock_event, NULL);
        vui_widget *root = vui_root(dock), *middle;
        vui_box_set(root, 0, 0);
        vui_gap(root, 6); // UI.md's padding, 7 and 9, less the outline wm draws
        middle = vui_hbox(root);
        vui_box_set(middle, 0, 0);
        vui_gap(middle, 8);
        dock_row = vui_hbox(middle);
        vui_box_set(dock_row, 0, 9);
        vui_gap(middle, 10);
        vui_widget *waffle = calloc(1, sizeof(*waffle));
        vui_widget_init(waffle, middle, &waffle_ops);
        vui_tooltip(waffle, _("All apps"));
        vui_name(waffle, _("All apps"));
        vui_gap(middle, 8);
    }
    tick(win, NULL);
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
        return dock == NULL || selftest();
    vui_timer(win, 1000, true, tick, NULL);
    notices_listen();
    watch_background(win);
    return vui_run(win) < 0;
}
