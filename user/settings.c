// Settings (M37d): UI.md's layout, a sidebar with a search field and eight sections (Display, Appearance, Keyboard,
// Mouse, Sound, Network, Users, About) whose rows apply a change at once. What is kept goes to the one settings file
// (<velos/settings.h>) and wm is told (WM_REQ_RELOAD), which tells every window; the resolution and keyboard layout
// are wm requests, the volume goes to the sound server, the network to netconf, the password and full name to passwd.
// shortcut: the sidebar is libvui's list (no icons, its own width), and the content is rebuilt on every change of section
#define _DEFAULT_SOURCE
#include "session.h"
#include "sound.h"
#include <ctype.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>
#include <velos/settings.h>
#include <velos/theme.h>
#include <velos/vui.h>
#include <velos/wm.h>

static void keep(const char *key, const char *value) // stored, and everyone reads it again
{
    vel_setting_set(key, value);
    wm_reload();
}

static void keep_int(const char *key, int value)
{
    char text[16];
    snprintf(text, sizeof(text), "%d", value);
    keep(key, text);
}

// ---- the controls of the rows ----

static void on_mode(vui_widget *w, void *mode) { (void)w; wm_resolution(mode); }
static void on_layout(vui_widget *w, void *name) { (void)w; wm_layout(name); }
static void on_scale(vui_widget *w, void *scale) { (void)w; vui_scale_set(atoi(scale)); }
static void on_wallpaper(vui_widget *w, void *hex) { (void)w; keep("wallpaper", hex); }
static void on_zone(vui_widget *w, void *tz) { (void)w; keep("timezone", tz); }
static void on_lock_idle(vui_widget *w, void *seconds) { (void)w; keep("lock-idle", seconds); }
static void on_theme(vui_widget *w, void *name) { (void)w; vui_theme_set(name); }
static void on_autohide(vui_widget *w, void *ctx) { (void)ctx; keep_int("dock-autohide", vui_checkbox_checked(w)); }
static void on_natural(vui_widget *w, void *ctx) { (void)ctx; keep_int("natural-scroll", vui_checkbox_checked(w)); }
static void on_slider(vui_widget *w, void *key) { keep_int(key, vui_slider_value(w)); }
static void on_volume(vui_widget *w, void *ctx) { (void)ctx; sound_set_master(vui_slider_value(w)); }

static void picture_chosen(const char *path, void *ctx) { (void)ctx; keep("wallpaper-image", path); }
static void on_picture(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    vui_file_dialog("Desktop picture", false, getenv("HOME") ? getenv("HOME") : "/", ".png .jpg .jpeg .bmp .gif", picture_chosen, NULL);
}
static void on_no_picture(vui_widget *w, void *ctx) { (void)w, (void)ctx; keep("wallpaper-image", ""); }

// the network (M32c): the cards and their addresses from /proc/net/status; a fixed address or DHCP through the setuid
// helper netconf (the kernel's /proc/net/config is root's). shortcut: nothing remembers the choice across a reboot
static vui_widget *net_status, *net_card, *net_addr, *net_gw, *net_dns;

static void net_refresh(void)
{
    char text[256] = "", line[96];
    FILE *f = fopen("/proc/net/status", "r");
    while (f && fgets(line, sizeof(line), f) && strlen(text) + strlen(line) < sizeof(text))
        strcat(text, line);
    if (f)
        fclose(f);
    for (char *p = text; *p; p++) // one line in the label
        if (*p == '\n')
            *p = ';';
    vui_label_set_text(net_status, text[0] ? text : "no network card");
}

// runs a program with `input` on its stdin; its exit status, or -1
static int run(char *const argv[], const char *input)
{
    int p[2];
    if (pipe(p) < 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0)
    {
        dup2(p[0], STDIN_FILENO);
        close(p[0]);
        close(p[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(p[0]);
    if (input)
        write(p[1], input, strlen(input));
    close(p[1]);
    int status = 0;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void on_net_apply(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    const char *dns = vui_textbox_text(net_dns);
    char *argv[] = { "/bin/netconf", (char *)vui_textbox_text(net_card), (char *)vui_textbox_text(net_addr),
                     (char *)vui_textbox_text(net_gw), dns[0] ? (char *)dns : NULL, NULL };
    if (run(argv, NULL) != 0)
        vui_message_box("Network", "That address was not accepted (card name, ADDRESS/PREFIX, gateway).");
    net_refresh();
}

static void on_net_dhcp(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char *argv[] = { "/bin/netconf", (char *)vui_textbox_text(net_card), "dhcp", NULL };
    if (run(argv, NULL) != 0)
        vui_message_box("Network", "No such card.");
    net_refresh();
}

// Users: passwd changes the full name and the password (setuid root)
static vui_widget *full_name, *pw_old, *pw_new, *pw_again;
static vui_window *pw_win;

static void on_full_name(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char *argv[] = { "/bin/passwd", "-f", (char *)vui_textbox_text(full_name), NULL };
    if (run(argv, NULL) != 0)
        vui_message_box("Full name", "That name can't be stored (no colons).");
}

static void on_pw_change(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char input[400];
    snprintf(input, sizeof(input), "%s\n%s\n%s\n", vui_textbox_text(pw_old), vui_textbox_text(pw_new), vui_textbox_text(pw_again));
    char *argv[] = { "/bin/passwd", NULL };
    int status = run(argv, input);
    memset(input, 0, sizeof(input));
    if (status == 0)
    {
        vui_message_box("Password", "The password is changed.");
        vui_window_close(pw_win);
        pw_win = NULL;
    }
    else
        vui_message_box("Password", "The current password is wrong, or the new ones differ.");
}

static void on_password(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (pw_win)
        return;
    pw_win = vui_window_new("Change password", 0, 0);
    if (pw_win == NULL)
        return;
    vui_widget *root = vui_root(pw_win);
    vui_label(root, "Current password");
    pw_old = vui_textbox(root, 24);
    vui_label(root, "New password, twice");
    pw_new = vui_textbox(root, 24);
    pw_again = vui_textbox(root, 24);
    vui_textbox_set_password(pw_old, true);
    vui_textbox_set_password(pw_new, true);
    vui_textbox_set_password(pw_again, true);
    vui_button_set_default(vui_button(root, "Change", on_pw_change, NULL));
}

// Sharing (M55d, M56): remote login is the service "ssh", whose port the firewall opens while it runs
static vui_widget *sharing_login, *sharing_key, *sharing_firewall, *sharing_ports; // NULL: not on the page

static void first_line(const char *path, const char *start, char *out, size_t size) // the lines beginning with start, joined
{
    char line[256];
    FILE *f = fopen(path, "r");
    out[0] = '\0';
    while (f && fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\n")] = '\0';
        size_t len = strlen(out);
        if (strncmp(line, start, strlen(start)) == 0)
            snprintf(out + len, size - len, "%s%s", len ? ", " : "", line + strlen(start));
    }
    if (f)
        fclose(f);
}

// once a second: what is so now, since the administrator prompt answers later, or is cancelled
static void sharing_refresh(vui_window *win, void *ctx)
{
    (void)win, (void)ctx;
    char ports[256], more[128], text[400];
    if (sharing_login)
        vui_checkbox_set(sharing_login, access("/etc/vsvc/ssh", F_OK) == 0);
    if (sharing_key)
    {
        first_line("/run/ssh-fingerprint", "Fingerprint: ", text, sizeof(text));
        vui_label_set_text(sharing_key, text[0] ? text : "made when remote login is first turned on");
    }
    if (sharing_firewall)
    {
        first_line("/proc/net/firewall", "inbound ", text, sizeof(text));
        vui_checkbox_set(sharing_firewall, strcmp(text, "on") == 0);
    }
    if (sharing_ports)
    {
        first_line("/proc/net/firewall", "service ", ports, sizeof(ports));
        first_line("/proc/net/firewall", "allow ", more, sizeof(more));
        snprintf(text, sizeof(text), "%s%s%s", ports, ports[0] && more[0] ? ", " : "", more);
        vui_label_set_text(sharing_ports, text[0] ? text : "none");
    }
}

static void on_remote_login(vui_widget *w, void *ctx)
{
    (void)ctx;
    wm_spawn(vui_checkbox_checked(w) ? "vauth /usr/bin/mv /etc/vsvc/ssh.off /etc/vsvc/ssh" : "vauth /usr/bin/mv /etc/vsvc/ssh /etc/vsvc/ssh.off");
}

static void on_firewall(vui_widget *w, void *ctx)
{
    (void)ctx;
    wm_spawn(vui_checkbox_checked(w) ? "vauth /bin/vfw on" : "vauth /bin/vfw off");
}

// ---- rows and sections ----

enum { DISPLAY, APPEARANCE, KEYBOARD, MOUSE, SOUND, NETWORK, SHARING, USERS, LOGIN, ABOUT, NSECTIONS };
static const char *const section_names[NSECTIONS] = { "Display", "Appearance", "Keyboard", "Mouse", "Sound", "Network",
                                                      "Sharing", "Users", "Login items", "About" };

static unsigned screen_w, screen_h, boot_w, boot_h;

static void row_resolution(vui_widget *r)
{
    static const char *const modes[] = { "800x600", "1024x768", "1280x720", "1280x800", "1920x1080" };
    for (int i = 0; i < 5; i++)
    {
        unsigned mw, mh;
        if (sscanf(modes[i], "%ux%u", &mw, &mh) == 2 && mw <= boot_w && mh <= boot_h)
            vui_button(r, modes[i], on_mode, (void *)modes[i]);
    }
}

static void row_scale(vui_widget *r)
{
    vui_button(r, "100 %", on_scale, "100"); // M37e: text and everything else, drawn at that size
    vui_button(r, "125 %", on_scale, "125");
    vui_button(r, "150 %", on_scale, "150");
    vui_button(r, "200 %", on_scale, "200");
}

static void row_colour(vui_widget *r)
{
    vui_button(r, "Slate", on_wallpaper, "2B3038");
    vui_button(r, "Blue", on_wallpaper, "204060");
    vui_button(r, "Green", on_wallpaper, "205040");
    vui_button(r, "Black", on_wallpaper, "000000");
}

static void row_picture(vui_widget *r)
{
    vui_button(r, "Choose…", on_picture, NULL);
    vui_button(r, "None", on_no_picture, NULL);
}

static void row_theme(vui_widget *r)
{
    vui_button(r, "Dark", on_theme, "dark");
    vui_button(r, "Light", on_theme, "light");
    vui_button(r, "High contrast", on_theme, "contrast"); // M37e
}
static void row_autohide(vui_widget *r) { vui_checkbox(r, "", vel_setting_int("dock-autohide", 0) == 1, on_autohide, NULL); }

static void row_lock(vui_widget *r)
{
    vui_button(r, "Never", on_lock_idle, "0");
    vui_button(r, "1 min", on_lock_idle, "60");
    vui_button(r, "5 min", on_lock_idle, "300");
    vui_button(r, "15 min", on_lock_idle, "900");
}

static void row_layout(vui_widget *r)
{
    vui_button(r, "us", on_layout, "us");
    vui_button(r, "cz", on_layout, "cz");
}

static void row_delay(vui_widget *r) { vui_slider(r, 150, 1000, (int)vel_setting_int("key-delay", 400), on_slider, "key-delay"); }
static void row_rate(vui_widget *r) { vui_slider(r, 10, 200, (int)vel_setting_int("key-rate", 35), on_slider, "key-rate"); }
static void row_speed(vui_widget *r) { vui_slider(r, 1, 4, (int)vel_setting_int("pointer-speed", 2), on_slider, "pointer-speed"); }
static void row_double(vui_widget *r) { vui_slider(r, 200, 900, (int)vel_setting_int("double-click", 400), on_slider, "double-click"); }
static void row_natural(vui_widget *r) { vui_checkbox(r, "", vel_setting_int("natural-scroll", 0) == 1, on_natural, NULL); }

static void row_volume(vui_widget *r)
{
    int v = sound_master();
    if (v < 0)
        vui_label(r, "no sound server");
    else
        vui_slider(r, 0, 100, v, on_volume, NULL);
}

static void row_net_status(vui_widget *r)
{
    net_status = vui_label(r, "");
    net_refresh();
}

static void row_remote_login(vui_widget *r) { sharing_login = vui_checkbox(r, "", access("/etc/vsvc/ssh", F_OK) == 0, on_remote_login, NULL); }
static void row_fingerprint(vui_widget *r) { sharing_key = vui_label(r, ""); }
static void row_firewall(vui_widget *r) { sharing_firewall = vui_checkbox(r, "", true, on_firewall, NULL); }
static void row_ports(vui_widget *r) { sharing_ports = vui_label(r, ""); }

static void row_net_address(vui_widget *r)
{
    net_card = vui_textbox(r, 5);
    net_addr = vui_textbox(r, 16);
    vui_textbox_set_text(net_card, "en1");
}

static void row_net_gateway(vui_widget *r)
{
    net_gw = vui_textbox(r, 14);
    net_dns = vui_textbox(r, 14);
}

static void row_net_buttons(vui_widget *r)
{
    vui_button(r, "Use this address", on_net_apply, NULL);
    vui_button(r, "Use DHCP", on_net_dhcp, NULL);
}

static void row_full_name(vui_widget *r)
{
    struct passwd *pw = getpwuid(getuid());
    full_name = vui_textbox(r, 20);
    if (pw && pw->pw_gecos)
        vui_textbox_set_text(full_name, pw->pw_gecos);
    vui_button(r, "Save", on_full_name, NULL);
}

static void row_password(vui_widget *r) { vui_button(r, "Change password…", on_password, NULL); }

static void row_system(vui_widget *r)
{
    char text[128] = "vel-os", line[128];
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
    vui_label(r, text);
}

static void row_kernel(vui_widget *r)
{
    struct utsname u;
    char text[160] = "?";
    if (uname(&u) == 0)
        snprintf(text, sizeof(text), "%s %s", u.sysname, u.release);
    vui_label(r, text);
}

static void row_memory(vui_widget *r)
{
    char line[96], text[48] = "?";
    long kb;
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof(line), f))
        if (sscanf(line, "MemTotal: %ld kB", &kb) == 1)
            snprintf(text, sizeof(text), "%ld MiB", kb / 1024);
    if (f)
        fclose(f);
    vui_label(r, text);
}

static void row_screen(vui_widget *r)
{
    char text[64];
    snprintf(text, sizeof(text), "%ux%u (the largest is %ux%u)", screen_w, screen_h, boot_w, boot_h);
    vui_label(r, text);
}

static void row_zone(vui_widget *r)
{
    vui_button(r, "UTC", on_zone, "UTC0");
    vui_button(r, "Prague", on_zone, "CET-1CEST,M3.5.0,M10.5.0/3");
    vui_button(r, "London", on_zone, "GMT0BST,M3.5.0/1,M10.5.0");
    vui_button(r, "New York", on_zone, "EST5EDT,M3.2.0,M11.1.0");
}

// ---- login items and background items (M53b, session.h) ----

static void show(void);
static void reshow(vui_window *win, void *ctx) { (void)win, (void)ctx; show(); }
static char login_lines[SESSION_MAX][64], bg_names[SESSION_MAX][64];
static int bg_on[SESSION_MAX];
static vui_widget *login_new;

// changes are shown after the click's event: the button that was clicked goes with the rows
static void on_login_remove(vui_widget *w, void *ctx)
{
    login_item_set(login_lines[(long)ctx], 0);
    vui_timer(w->win, 1, false, reshow, NULL);
}

static void on_login_add(vui_widget *w, void *ctx)
{
    (void)ctx;
    login_item_set(vui_textbox_text(login_new), 1);
    vui_timer(w->win, 1, false, reshow, NULL);
}

static void on_background_switch(vui_widget *w, void *ctx)
{
    long i = (long)ctx;
    background_item_set(bg_names[i], !bg_on[i]);
    vui_timer(w->win, 1, false, reshow, NULL);
}

static void row_login_items(vui_widget *r)
{
    vui_widget *list = vui_vbox(r);
    int n = login_items(login_lines, SESSION_MAX);
    for (long i = 0; i < n; i++)
    {
        vui_widget *item = vui_hbox(list);
        vui_expand(vui_label(item, login_lines[i]));
        vui_button(item, "Remove", on_login_remove, (void *)i);
    }
    if (n == 0)
        vui_label(list, "None");
}

static void row_login_add(vui_widget *r)
{
    login_new = vui_textbox(r, 16);
    vui_button(r, "Add", on_login_add, NULL);
}

static void row_background(vui_widget *r)
{
    vui_widget *list = vui_vbox(r);
    int n = background_items(bg_names, bg_on, SESSION_MAX);
    for (long i = 0; i < n; i++)
    {
        vui_widget *item = vui_hbox(list);
        vui_expand(vui_label(item, bg_names[i]));
        vui_button(item, bg_on[i] ? "On" : "Off", on_background_switch, (void *)i);
    }
    if (n == 0)
        vui_label(list, "None");
}

static const struct row {
    int section;
    const char *label;
    void (*make)(vui_widget *row);
} rows[] = {
    { DISPLAY, "Screen", row_screen }, { DISPLAY, "Resolution", row_resolution }, { DISPLAY, "Scale and text size", row_scale },
    { DISPLAY, "Desktop colour", row_colour }, { DISPLAY, "Desktop picture", row_picture },
    { APPEARANCE, "Theme", row_theme }, { APPEARANCE, "Hide the dock automatically", row_autohide },
    { APPEARANCE, "Lock the screen after", row_lock },
    { KEYBOARD, "Layout", row_layout }, { KEYBOARD, "Key repeat delay", row_delay }, { KEYBOARD, "Key repeat interval", row_rate },
    { MOUSE, "Pointer speed", row_speed }, { MOUSE, "Double-click speed", row_double }, { MOUSE, "Natural scrolling", row_natural },
    { SOUND, "Volume", row_volume },
    { NETWORK, "Status", row_net_status }, { NETWORK, "Card and address/prefix", row_net_address },
    { NETWORK, "Gateway and DNS", row_net_gateway }, { NETWORK, "Apply", row_net_buttons },
    { SHARING, "Remote login (SSH, keys only)", row_remote_login }, { SHARING, "Host key", row_fingerprint },
    { SHARING, "Firewall", row_firewall }, { SHARING, "Ports open to others", row_ports },
    { USERS, "Full name", row_full_name }, { USERS, "Password", row_password },
    { LOGIN, "Open at login", row_login_items }, { LOGIN, "Add a program", row_login_add },
    { LOGIN, "Allow in background", row_background },
    { ABOUT, "System", row_system }, { ABOUT, "Kernel", row_kernel }, { ABOUT, "Memory", row_memory },
    { ABOUT, "Time zone", row_zone },
};
#define NROWS (int)(sizeof(rows) / sizeof(rows[0]))

static vui_widget *sidebar, *search, *content;
static int current, listed[NSECTIONS], nlisted;

static bool matches(const char *text, const char *filter) // case-insensitive substring
{
    for (size_t n = strlen(filter); *text; text++)
    {
        size_t i = 0;
        while (i < n && tolower((unsigned char)text[i]) == tolower((unsigned char)filter[i]))
            i++;
        if (i == n)
            return true;
    }
    return filter[0] == '\0';
}

static bool row_shown(const struct row *r, const char *filter)
{
    return filter[0] ? matches(r->label, filter) || matches(section_names[r->section], filter) : r->section == current;
}

// a 1 px ROW_LINE between rows
static void line_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = 1; *ph = 1; }
static void line_draw(vui_widget *w) { vui_fill(w->win, w->x, w->y, w->w, 1, vui_theme.button); }
static const struct vui_ops line_ops = { line_measure, NULL, line_draw, NULL, NULL };

static void show(void)
{
    const char *filter = vui_textbox_text(search);
    while (content->first)
        vui_destroy(content->first);
    sharing_login = sharing_key = sharing_firewall = sharing_ports = NULL;
    bool first = true;
    for (int i = 0; i < NROWS; i++)
        if (row_shown(&rows[i], filter))
        {
            if (!first)
                vui_widget_init(calloc(1, sizeof(vui_widget)), content, &line_ops);
            first = false;
            vui_widget *r = vui_hbox(content); // UI.md's settings row: 36 px, the label left, the control right
            vui_box_set(r, 5, 8);
            vui_expand(vui_label(r, rows[i].label));
            rows[i].make(r);
        }
    sharing_refresh(NULL, NULL);
    vui_changed(content);
}

// the sidebar: every section, or those with a row the search finds
static void list_sections(void)
{
    const char *filter = vui_textbox_text(search);
    vui_list_clear(sidebar);
    nlisted = 0;
    for (int s = 0; s < NSECTIONS; s++)
    {
        bool any = filter[0] == '\0';
        for (int i = 0; i < NROWS && !any; i++)
            any = rows[i].section == s && row_shown(&rows[i], filter);
        if (any)
        {
            listed[nlisted++] = s;
            vui_list_add(sidebar, section_names[s]);
            if (s == current)
                vui_list_select(sidebar, nlisted - 1);
        }
    }
}

static void relist(vui_window *win, void *ctx)
{
    (void)win, (void)ctx;
    list_sections();
}

static void on_section(vui_widget *w, void *ctx)
{
    (void)ctx;
    int i = vui_list_selected(w);
    if (i < 0 || i >= nlisted)
        return;
    current = listed[i];
    if (vui_textbox_text(search)[0]) // a section picked: its rows, not the search's; the list is redone after this event
    {
        vui_textbox_set_text(search, "");
        vui_timer(w->win, 1, false, relist, NULL);
    }
    show();
}

static void on_search(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    list_sections();
    show();
}

int main(void)
{
    FILE *f = fopen("/dev/fbmode", "r");
    if (f)
        fscanf(f, "%ux%u %ux%u", &screen_w, &screen_h, &boot_w, &boot_h), fclose(f);
    vui_window *win = vui_window_new("Settings", 680, 440);
    if (win == NULL)
        return 1;
    vui_widget *main_row = vui_hbox(vui_root(win));
    vui_expand(main_row);
    vui_widget *side = vui_vbox(main_row);
    vui_box_set(side, 0, 6);
    search = vui_textbox(side, 12);
    vui_textbox_on_change(search, on_search, NULL);
    sidebar = vui_list(side, NSECTIONS, on_section, NULL);
    content = vui_scroll(main_row, 400);
    vui_expand(content->parent); // the scroll area takes the rest of the width
    list_sections();
    show();
    vui_timer(win, 1000, true, sharing_refresh, NULL);
    return vui_run(win);
}
