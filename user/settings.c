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
    vui_file_dialog(_("Desktop picture"), false, getenv("HOME") ? getenv("HOME") : "/", ".png .jpg .jpeg .bmp .gif", picture_chosen, NULL);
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
    if (text[0])
        text[strlen(text) - 1] = '\0'; // a line for each card, without the last line's end
    vui_label_set_text(net_status, text[0] ? text : _("no network card"));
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
        vui_message_box(_("Network"), _("That address was not accepted (card name, ADDRESS/PREFIX, gateway)."));
    net_refresh();
}

static void on_net_dhcp(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char *argv[] = { "/bin/netconf", (char *)vui_textbox_text(net_card), "dhcp", NULL };
    if (run(argv, NULL) != 0)
        vui_message_box(_("Network"), _("No such card."));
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
        vui_message_box(_("Full name"), _("That name can't be stored (no colons)."));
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
        vui_message_box(_("Password"), _("The password is changed."));
        vui_window_close(pw_win);
        pw_win = NULL;
    }
    else
        vui_message_box(_("Password"), _("The current password is wrong, or the new ones differ."));
}

static void on_password(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (pw_win)
        return;
    pw_win = vui_window_new(_("Change password"), 0, 0);
    if (pw_win == NULL)
        return;
    vui_widget *root = vui_root(pw_win);
    vui_label(root, _("Current password"));
    pw_old = vui_textbox(root, 24);
    vui_label(root, _("New password, twice"));
    pw_new = vui_textbox(root, 24);
    pw_again = vui_textbox(root, 24);
    vui_textbox_set_password(pw_old, true);
    vui_textbox_set_password(pw_new, true);
    vui_textbox_set_password(pw_again, true);
    vui_button_set_default(vui_button(root, _("Change"), on_pw_change, NULL));
}

// Sharing (M55d, M56): remote login is the service "ssh", whose port the firewall opens while it runs
static vui_widget *sharing_login, *sharing_key, *sharing_firewall, *sharing_ports; // NULL: not on the page

static void first_line(const char *path, const char *start, char *out, size_t size) // the lines beginning with start, joined; a long list goes on in the next line
{
    char line[256];
    FILE *f = fopen(path, "r");
    out[0] = '\0';
    while (f && fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\n")] = '\0';
        size_t len = strlen(out);
        if (strncmp(line, start, strlen(start)) == 0)
        {
            const char *last = strrchr(out, '\n');
            snprintf(out + len, size - len, "%s%s", len == 0 ? "" : strlen(last ? last : out) > 30 ? ",\n" : ", ", line + strlen(start));
        }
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
        size_t len = strlen(text);
        if (len > 28 && len + 1 < sizeof(text)) // "SHA256:" and 43 characters: two lines
        {
            memmove(text + 29, text + 28, len - 28 + 1);
            text[28] = '\n';
        }
        vui_label_set_text(sharing_key, text[0] ? text : _("made when remote login is first turned on"));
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
        snprintf(text, sizeof(text), "%s%s%s", ports, ports[0] && more[0] ? ",\n" : "", more);
        vui_label_set_text(sharing_ports, text[0] ? text : _("none"));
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

enum { DISPLAY, APPEARANCE, LANGUAGE, KEYBOARD, MOUSE, SOUND, NETWORK, SHARING, USERS, LOGIN, ABOUT, NSECTIONS };
static const char *const section_names[NSECTIONS] = { N_("Display"), N_("Appearance"), N_("Language"), N_("Keyboard"),
                                                      N_("Mouse"), N_("Sound"), N_("Network"), N_("Sharing"), N_("Users"),
                                                      N_("Login items"), N_("About") };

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
    vui_button(r, _("Slate"), on_wallpaper, "2B3038");
    vui_button(r, _("Blue"), on_wallpaper, "204060");
    vui_button(r, _("Green"), on_wallpaper, "205040");
    vui_button(r, _("Black"), on_wallpaper, "000000");
}

static void row_picture(vui_widget *r)
{
    vui_button(r, _("Choose…"), on_picture, NULL);
    vui_button(r, _("None"), on_no_picture, NULL);
}

static void row_theme(vui_widget *r)
{
    vui_button(r, _("Dark"), on_theme, "dark");
    vui_button(r, _("Light"), on_theme, "light");
    vui_button(r, _("High contrast"), on_theme, "contrast"); // M37e
}
static void on_reader(vui_widget *w, void *ctx) { (void)ctx; keep_int("reader", vui_checkbox_checked(w)); }
static void row_reader(vui_widget *r) { vui_checkbox(r, "", vel_setting_int("reader", 0) == 1, on_reader, NULL); } // M64
static void row_autohide(vui_widget *r) { vui_checkbox(r, "", vel_setting_int("dock-autohide", 0) == 1, on_autohide, NULL); }

static void row_lock(vui_widget *r)
{
    vui_button(r, _("Never"), on_lock_idle, "0");
    vui_button(r, _("1 min"), on_lock_idle, "60");
    vui_button(r, _("5 min"), on_lock_idle, "300");
    vui_button(r, _("15 min"), on_lock_idle, "900");
}

// M63: the languages /usr/share/locale has, by their own names
static void on_language(vui_widget *w, void *code) { (void)w; keep("language", code); }
static void on_language_login(vui_widget *w, void *ctx) // /etc/locale is the greeter's, and of users who chose none
{
    (void)w, (void)ctx;
    char code[4], path[PATH_MAX], cmd[PATH_MAX + 40];
    vel_setting("language", code, sizeof(code), "en");
    FILE *f = vel_settings_path(path, sizeof(path), "vel/locale") ? fopen(path, "w") : NULL;
    if (f == NULL)
        return;
    fprintf(f, "%s\n", code);
    if (fclose(f) == 0 && snprintf(cmd, sizeof(cmd), "vauth /usr/bin/cp %s /etc/locale", path) < (int)sizeof(cmd))
        wm_spawn(cmd);
}

static void row_language(vui_widget *r)
{
    vui_button(r, "English", on_language, "en");
    vui_button(r, "Čeština", on_language, "cs");
    vui_button(r, "עברית", on_language, "he");
}
static void row_language_login(vui_widget *r) { vui_button(r, _("Use my language there too"), on_language_login, NULL); }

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
        vui_label(r, _("no sound server"));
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
    vui_button(r, _("Use this address"), on_net_apply, NULL);
    vui_button(r, _("Use DHCP"), on_net_dhcp, NULL);
}

static void row_full_name(vui_widget *r)
{
    struct passwd *pw = getpwuid(getuid());
    full_name = vui_textbox(r, 20);
    if (pw && pw->pw_gecos)
        vui_textbox_set_text(full_name, pw->pw_gecos);
    vui_button(r, _("Save"), on_full_name, NULL);
}

static void row_password(vui_widget *r) { vui_button(r, _("Change password…"), on_password, NULL); }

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
    snprintf(text, sizeof(text), _("%ux%u (the largest is %ux%u)"), screen_w, screen_h, boot_w, boot_h);
    vui_label(r, text);
}

static void row_zone(vui_widget *r)
{
    vui_button(r, "UTC", on_zone, "UTC0");
    vui_button(r, _("Prague"), on_zone, "CET-1CEST,M3.5.0,M10.5.0/3");
    vui_button(r, _("London"), on_zone, "GMT0BST,M3.5.0/1,M10.5.0");
    vui_button(r, _("New York"), on_zone, "EST5EDT,M3.2.0,M11.1.0");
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
        vui_button(item, _("Remove"), on_login_remove, (void *)i);
    }
    if (n == 0)
        vui_label(list, _("None"));
}

static void row_login_add(vui_widget *r)
{
    login_new = vui_textbox(r, 16);
    vui_button(r, _("Add"), on_login_add, NULL);
}

static void row_background(vui_widget *r)
{
    vui_widget *list = vui_vbox(r);
    int n = background_items(bg_names, bg_on, SESSION_MAX);
    for (long i = 0; i < n; i++)
    {
        vui_widget *item = vui_hbox(list);
        vui_expand(vui_label(item, bg_names[i]));
        vui_button(item, bg_on[i] ? _("On") : _("Off"), on_background_switch, (void *)i);
    }
    if (n == 0)
        vui_label(list, _("None"));
}

// M54c: the installed apps that declare the network permission; without it velrun refuses them sockets from their next start
static struct vui_bundle apps[32];

static void on_app_network(vui_widget *w, void *ctx)
{
    const char *id = apps[(long)ctx].id;
    app_network(id, !app_network(id, -1));
    vui_timer(w->win, 1, false, reshow, NULL);
}

static void row_app_network(vui_widget *r)
{
    vui_widget *list = vui_vbox(r);
    int n = vui_bundles(apps, 32), shown = 0;
    for (long i = 0; i < n; i++)
    {
        char words[132];
        snprintf(words, sizeof(words), " %s ", apps[i].permissions);
        if (strstr(words, " network ") == NULL)
            continue;
        vui_widget *item = vui_hbox(list);
        vui_expand(vui_label(item, apps[i].name));
        vui_button(item, app_network(apps[i].id, -1) ? _("On") : _("Off"), on_app_network, (void *)i);
        shown++;
    }
    if (shown == 0)
        vui_label(list, _("None"));
}

static const struct row {
    int section;
    const char *label;
    void (*make)(vui_widget *row);
} rows[] = {
    { DISPLAY, N_("Screen"), row_screen }, { DISPLAY, N_("Resolution"), row_resolution }, { DISPLAY, N_("Scale and text size"), row_scale },
    { DISPLAY, N_("Desktop colour"), row_colour }, { DISPLAY, N_("Desktop picture"), row_picture },
    { APPEARANCE, N_("Theme"), row_theme }, { APPEARANCE, N_("Screen reader (Ctrl+Alt+S)"), row_reader },
    { APPEARANCE, N_("Hide the dock automatically"), row_autohide },
    { APPEARANCE, N_("Lock the screen after"), row_lock },
    { LANGUAGE, N_("Language, from the next login"), row_language }, { LANGUAGE, N_("Login screen"), row_language_login },
    { KEYBOARD, N_("Layout"), row_layout }, { KEYBOARD, N_("Key repeat delay"), row_delay }, { KEYBOARD, N_("Key repeat interval"), row_rate },
    { MOUSE, N_("Pointer speed"), row_speed }, { MOUSE, N_("Double-click speed"), row_double }, { MOUSE, N_("Natural scrolling"), row_natural },
    { SOUND, N_("Volume"), row_volume },
    { NETWORK, N_("Status"), row_net_status }, { NETWORK, N_("Card and address/prefix"), row_net_address },
    { NETWORK, N_("Gateway and DNS"), row_net_gateway }, { NETWORK, N_("Apply"), row_net_buttons },
    { SHARING, N_("Remote login (SSH, keys only)"), row_remote_login }, { SHARING, N_("Host key"), row_fingerprint },
    { SHARING, N_("Firewall"), row_firewall }, { SHARING, N_("Ports open to others"), row_ports },
    { USERS, N_("Full name"), row_full_name }, { USERS, N_("Password"), row_password },
    { LOGIN, N_("Open at login"), row_login_items }, { LOGIN, N_("Add a program"), row_login_add },
    { LOGIN, N_("Allow in background"), row_background }, { LOGIN, N_("Apps that may use the network"), row_app_network },
    { ABOUT, N_("System"), row_system }, { ABOUT, N_("Kernel"), row_kernel }, { ABOUT, N_("Memory"), row_memory },
    { ABOUT, N_("Time zone"), row_zone },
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
    return filter[0] ? matches(_(r->label), filter) || matches(_(section_names[r->section]), filter) : r->section == current;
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
            vui_expand(vui_label(r, _(rows[i].label)));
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
            vui_list_add(sidebar, _(section_names[s]));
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

// settings --selftest: every section laid out, and no text cut off (M63)
static int selftest(vui_window *win)
{
    int cut = 0;
    for (current = 0; current < NSECTIONS; current++)
    {
        show();
        vui_update(win);
        int n = vui_cut_off(vui_root(win));
        if (n)
            printf("settings-selftest: %d cut off in %s\n", n, section_names[current]);
        cut += n;
    }
    printf("settings-selftest: %s, %s, sidebar on the %s\n", cut ? "FAILED" : "ok", _("Display"),
           sidebar->x > content->x ? "right" : "left");
    return cut != 0;
}

int main(int argc, char **argv)
{
    FILE *f = fopen("/dev/fbmode", "r");
    if (f)
        fscanf(f, "%ux%u %ux%u", &screen_w, &screen_h, &boot_w, &boot_h), fclose(f);
    vui_window *win = vui_window_new(_("Settings"), 680, 440);
    if (win == NULL)
        return 1;
    vui_widget *main_row = vui_hbox(vui_root(win));
    vui_expand(main_row);
    vui_widget *side = vui_vbox(main_row);
    vui_box_set(side, 0, 6);
    search = vui_textbox(side, 12);
    vui_textbox_on_change(search, on_search, NULL);
    vui_name(search, _("Search"));
    sidebar = vui_list(side, NSECTIONS, on_section, NULL);
    vui_name(sidebar, _("Settings"));
    content = vui_scroll(main_row, 400);
    vui_expand(content->parent); // the scroll area takes the rest of the width
    list_sections();
    show();
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
        return selftest(win);
    vui_timer(win, 1000, true, sharing_refresh, NULL);
    return vui_run(win);
}
