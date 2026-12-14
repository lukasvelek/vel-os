// panel (M27): the desktop's bar, a wm client docked at the top of the screen (WM_REQ_PANEL). From
// left to right: the vel menu (M37b: About, Settings, Packages, Force quit, Lock screen, and Log out, Restart and Shut
// down, which ask first and end wm with the status init acts on: wm.h, WM_REQ_QUIT), the focused window's name, a
// button for each program in /usr/share/apps (a file per program with Name= and Exec= lines; Exec is what
// WM_REQ_SPAWN starts) and for each open window (wm sends them as WM_WINDOW events; a click raises it, or hides it if
// it has the keys; a hidden one is in parentheses) until the dock takes them (M37c), the volume applet, the network
// address, the date and the clock.
// shortcut: no app menus (WM_REQ_MENUS), no Recent apps submenu, no separators in the vel menu and no calendar under
// the clock; they need libvui's menu component of M37b's second part
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <velos/vui.h>
#include "sound.h"
#include "wm.h"

#define MAX_APPS 16
#define MAX_WINDOWS 16
#define TITLE_SHOWN 16 // characters of a window's title on its button

static vui_window *win;
static vui_widget *apps_box, *window_box, *clock_label, *date_label, *app_label, *volume_label, *net_label;
static char clock_shown[8], date_shown[16];
static time_t apps_mtime;

static struct {
    bool open;
    bool focused, minimized;
    char title[24];
} windows[MAX_WINDOWS];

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
        snprintf(text, sizeof(text), "Volume %d%%", v);
        wm_notify(text);
    }
    refresh();
}

// every 5 s (M32c): the volume and the network address in the labels, and the time zone from ~/.config/timezone (a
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
    snprintf(text, sizeof(text), v < 0 ? "vol --" : "vol %d%%", v);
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

    char path[PATH_MAX + 32], tz[64] = "";
    const char *home = getenv("HOME");
    f = home && snprintf(path, sizeof(path), "%s/.config/timezone", home) < (int)sizeof(path) ? fopen(path, "r") : NULL;
    if (f)
    {
        if (fgets(tz, sizeof(tz), f))
            tz[strcspn(tz, "\n")] = '\0';
        fclose(f);
    }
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

static void on_app(vui_widget *w, void *exec)
{
    (void)w;
    wm_spawn(exec);
}

// a click on a window's button: shows it (or raises it), or hides the one that has the keys
static void on_window(vui_widget *w, void *id)
{
    (void)w;
    int i = (int)(long)id;
    if (windows[i].focused)
        wm_minimize(i);
    else
        wm_raise(i);
}

// ---- the vel menu (M37b) ----
enum { VEL_ABOUT, VEL_SETTINGS, VEL_PACKAGES, VEL_FORCE_QUIT, VEL_LOCK, VEL_LOG_OUT, VEL_RESTART, VEL_SHUT_DOWN };
static char packages_item[48] = "Packages\u2026", log_out_item[48] = "Log out\u2026";
static const char *vel_items[] = { "About vel-os", "Settings\u2026", packages_item, "Force quit\u2026", "Lock screen",
                                   log_out_item, "Restart\u2026", "Shut down\u2026" };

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
    static const char *const ask[] = { [VEL_LOG_OUT] = "Log out now? Unsaved work in open windows is lost.",
                                       [VEL_RESTART] = "Restart the computer now? Unsaved work in open windows is lost.",
                                       [VEL_SHUT_DOWN] = "Shut down the computer now? Unsaved work in open windows is lost." };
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
        vui_message_box("About vel-os", text);
        break;
    }
    case VEL_SETTINGS: wm_spawn("settings"); break;
    case VEL_PACKAGES: wm_spawn("store"); break;
    case VEL_FORCE_QUIT:
        for (int i = 0; i < MAX_WINDOWS; i++)
            if (windows[i].open && windows[i].focused)
            {
                char text[96];
                snprintf(text, sizeof(text), "Force quit %s? Its unsaved work is lost.", windows[i].title);
                vui_confirm("Force quit", text, kill_window, (void *)(long)i);
                return;
            }
        vui_message_box("Force quit", "No window has the keys: click the one to quit first.");
        break;
    case VEL_LOCK: wm_lock(); break;
    case VEL_LOG_OUT:
    case VEL_RESTART:
    case VEL_SHUT_DOWN:
        vui_confirm(vel_items[index], ask[index], quit_with, (void *)status[index]);
        break;
    }
}

// one button per open window; the focused one is marked
static void show_windows(void)
{
    while (window_box->first)
        vui_destroy(window_box->first);
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].open)
        {
            char text[TITLE_SHOWN + 4];
            snprintf(text, sizeof(text), windows[i].focused ? "> %.*s" : windows[i].minimized ? "(%.*s)" : "%.*s", TITLE_SHOWN, windows[i].title);
            vui_button(window_box, text, on_window, (void *)(long)i);
        }
}

static void on_wm_event(vui_window *w, const struct wm_event *e, void *ctx)
{
    (void)w;
    (void)ctx;
    if (e->type != WM_WINDOW || e->a < 0 || e->a >= MAX_WINDOWS)
        return;
    windows[e->a].open = e->b != 0;
    windows[e->a].minimized = e->b == 2;
    windows[e->a].focused = e->c != 0;
    snprintf(windows[e->a].title, sizeof(windows[e->a].title), "%s", e->text);
    show_windows();
    const char *name = "Desktop"; // the focused window's name, or this
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].open && windows[i].focused && !windows[i].minimized)
            name = windows[i].title;
    vui_label_set_text(app_label, name);
}

// M36c: `vupdate check` runs in a child 40 s after login and every 6 hours; when it says a newer kernel is in the repository
// (its answer is in /tmp/vupdate-<uid>/result) the panel says so once per version. shortcut: no retry after a failed check until
// the next 6 hours
static pid_t check_pid;
static char noticed[16];

static void check_updates(int ticks)
{
    int status;
    if (check_pid > 0 && waitpid(check_pid, &status, WNOHANG) == check_pid)
    {
        check_pid = 0;
        char path[64], line[64] = "";
        snprintf(path, sizeof(path), "/tmp/vupdate-%d/result", (int)getuid());
        FILE *f = fopen(path, "r");
        if (f)
        {
            if (fgets(line, sizeof(line), f) == NULL)
                line[0] = '\0';
            fclose(f);
        }
        char version[16];
        if (sscanf(line, "update available: %15s", version) == 1 && strcmp(version, noticed) != 0)
        {
            snprintf(noticed, sizeof(noticed), "%s", version);
            char text[40];
            snprintf(text, sizeof(text), "System update %s available", version);
            wm_notify(text);
            snprintf(packages_item, sizeof(packages_item), "Packages\u2026  (update %s)", version); // the menu's badge
        }
    }
    if (check_pid <= 0 && (ticks == 40 || ticks % 21600 == 0))
    {
        check_pid = fork();
        if (check_pid == 0)
        {
            int null = open("/dev/null", O_WRONLY);
            dup2(null, STDOUT_FILENO);
            dup2(null, STDERR_FILENO);
            execl("/bin/vupdate", "vupdate", "check", (char *)NULL);
            _exit(127);
        }
    }
}

static void add_apps(vui_widget *bar);

static void tick(vui_window *w, void *ctx)
{
    (void)w;
    (void)ctx;
    static int ticks;
    if (ticks++ % 5 == 0)
        refresh();
    check_updates(ticks);
    struct stat st;
    if (stat("/usr/share/apps", &st) == 0 && st.st_mtime != apps_mtime) // a package added or removed one
    {
        apps_mtime = st.st_mtime;
        while (apps_box->first) // shortcut: the Exec strings of the old buttons leak
            vui_destroy(apps_box->first);
        add_apps(apps_box);
        vui_changed(apps_box);
    }
    time_t now = time(NULL);
    struct tm tm;

    char text[8];
    localtime_r(&now, &tm);
    strftime(text, sizeof(text), "%H:%M", &tm);
    if (strcmp(text, clock_shown) != 0) // redraw once a minute, not every tick
    {
        strcpy(clock_shown, text);
        vui_label_set_text(clock_label, text);
        char day[8], month[8], date[16];
        strftime(day, sizeof(day), "%a", &tm);
        strftime(month, sizeof(month), "%b", &tm);
        snprintf(date, sizeof(date), "%s %d %s", day, tm.tm_mday, month); // "Sat 5 Dec"
        if (strcmp(date, date_shown) != 0)
        {
            strcpy(date_shown, date);
            vui_label_set_text(date_label, date);
        }
    }
}

static int by_name(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

// the buttons for /usr/share/apps
static void add_apps(vui_widget *bar)
{
    char *names[MAX_APPS];
    int n = 0;
    DIR *dir = opendir("/usr/share/apps");
    for (struct dirent *d; dir && (d = readdir(dir)) != NULL && n < MAX_APPS;)
        if (d->d_name[0] != '.')
            names[n++] = strdup(d->d_name);
    if (dir)
        closedir(dir);
    qsort(names, n, sizeof(names[0]), by_name);
    for (int i = 0; i < n; i++)
    {
        char path[300], line[128], label[32] = "", *exec = NULL;
        snprintf(path, sizeof(path), "/usr/share/apps/%s", names[i]);
        FILE *f = fopen(path, "r");
        while (f && fgets(line, sizeof(line), f))
        {
            line[strcspn(line, "\n")] = '\0';
            if (strncmp(line, "Name=", 5) == 0)
                snprintf(label, sizeof(label), "%s", line + 5);
            else if (strncmp(line, "Exec=", 5) == 0 && exec == NULL)
                exec = strdup(line + 5);
        }
        if (f)
            fclose(f);
        if (exec)
            vui_button(bar, label[0] ? label : names[i], on_app, exec);
        free(names[i]);
    }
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
    win = vui_window_new("panel", screen.width, 0);
    if (win == NULL)
    {
        fprintf(stderr, "panel: run me from wm\n");
        return 1;
    }
    vui_window_panel(win);
    vui_box_set(vui_root(win), 0, 0);
    vui_widget *bar = vui_hbox(vui_root(win));
    vui_box_set(bar, 4, 6);
    const char *user = getenv("USER");
    if (user)
        snprintf(log_out_item, sizeof(log_out_item), "Log out %s\u2026", user);
    vui_menubar_add(vui_menubar(bar), "vel", vel_items, sizeof(vel_items) / sizeof(vel_items[0]), on_vel, NULL);
    app_label = vui_label(bar, "Desktop");
    apps_box = vui_hbox(bar);
    vui_box_set(apps_box, 0, 6);
    window_box = vui_hbox(bar);
    vui_box_set(window_box, 0, 6);
    vui_expand(window_box);
    volume_label = vui_label(bar, "vol 100%");
    vui_button(bar, "-", on_volume, (void *)-10L);
    vui_button(bar, "+", on_volume, (void *)10L);
    net_label = vui_label(bar, "net --");
    refresh();
    date_label = vui_label(bar, "Mon 1 Jan");
    clock_label = vui_label(bar, "00:00");
    vui_on_event(win, on_wm_event, NULL);
    tick(win, NULL);
    vui_timer(win, 1000, true, tick, NULL);
    return vui_run(win) < 0;
}
