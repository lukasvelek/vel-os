// Settings (M28f): the screen's resolution (virtio-gpu; wm asks the kernel), the keyboard layout, the theme, scale, desktop
// colour and picture, time zone and network (M32c) and the master volume (the sound server, M32a).
#include "sound.h"
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/stat.h>
#include <velos/theme.h>
#include <velos/vui.h>
#include <velos/wm.h>

static void write_config(const char *name, const char *text)
{
    char path[PATH_MAX + 32];
    const char *home = getenv("HOME");
    if (!home || snprintf(path, sizeof(path), "%s/.config", home) >= (int)sizeof(path))
        return;
    mkdir(path, 0700);
    if (strlen(path) + strlen(name) + 2 > sizeof(path))
        return;
    strcat(path, "/");
    strcat(path, name);
    FILE *f = fopen(path, "w");
    if (f)
        fprintf(f, "%s\n", text), fclose(f);
}

static void on_mode(vui_widget *w, void *mode)
{
    (void)w;
    wm_resolution(mode);
}

static void on_layout(vui_widget *w, void *name)
{
    (void)w;
    wm_layout(name);
}

static void on_volume(vui_widget *w, void *percent)
{
    (void)w;
    int fd = sound_connect(); // shortcut: no slider widget in libvui yet, and the level isn't read back
    if (fd >= 0)
        sound_control(fd, SOUND_MASTER_VOLUME, atoi(percent)), close(fd);
}

// the idle time after which wm locks the screen (M32c): ~/.config/lock-idle, read by wm within 5 s
static void on_lock_idle(vui_widget *w, void *seconds)
{
    (void)w;
    write_config("lock-idle", seconds);
}


// the desktop colour (M32c): ~/.config/wallpaper, read by wm within 5 s
static void on_wallpaper(vui_widget *w, void *hex)
{
    (void)w;
    write_config("wallpaper", hex);
}

// the time zone (M32c): ~/.config/timezone, a POSIX TZ string; the panel's clock follows it within 5 s
static void on_zone(vui_widget *w, void *tz)
{
    (void)w;
    write_config("timezone", tz);
}

static void on_scale(vui_widget *w, void *scale)
{
    (void)w;
    vui_scale_set(atoi(scale));
}

// the desktop picture (M32c): ~/.config/wallpaper-image holds a path (empty: none); wm decodes it within 5 s
static void picture_chosen(const char *path, void *ctx)
{
    (void)ctx;
    write_config("wallpaper-image", path);
}

static void on_picture(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    vui_file_dialog("Desktop picture", false, getenv("HOME") ? getenv("HOME") : "/", ".png .jpg .jpeg .bmp .gif", picture_chosen, NULL);
}

static void on_no_picture(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    write_config("wallpaper-image", "");
}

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

static int run_netconf(const char *a, const char *b, const char *c, const char *d)
{
    pid_t pid = fork();
    if (pid == 0)
    {
        execl("/bin/netconf", "netconf", a, b, c, d, (char *)NULL); // a NULL ends the list: fewer arguments
        _exit(127);
    }
    int status = 0;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void on_net_apply(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    const char *dns = vui_textbox_text(net_dns);
    if (run_netconf(vui_textbox_text(net_card), vui_textbox_text(net_addr), vui_textbox_text(net_gw), dns[0] ? dns : NULL) != 0)
        vui_message_box("Network", "That address was not accepted (card name, ADDRESS/PREFIX, gateway).");
    net_refresh();
}

static void on_net_dhcp(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (run_netconf(vui_textbox_text(net_card), "dhcp", NULL, NULL) != 0)
        vui_message_box("Network", "No such card.");
    net_refresh();
}

// M37c: "autohide" in ~/.config/dock (the panel's dock reads it; its other lines are the pinned programs)
static bool dock_autohide(bool set, bool on)
{
    char path[PATH_MAX + 32], lines[32][64], line[64];
    int n = 0;
    bool was = false;
    const char *home = getenv("HOME");
    if (home == NULL || snprintf(path, sizeof(path), "%s/.config/dock", home) >= (int)sizeof(path))
        return false;
    FILE *f = fopen(path, "r");
    if (f == NULL) // the dock's first pins
        n = 3, strcpy(lines[0], "terminal"), strcpy(lines[1], "files"), strcpy(lines[2], "edit");
    while (f && fgets(line, sizeof(line), f) && n < 32)
    {
        line[strcspn(line, "\n")] = '\0';
        if (strcmp(line, "autohide") == 0)
            was = true;
        else if (line[0])
            strcpy(lines[n++], line);
    }
    if (f)
        fclose(f);
    if (!set || (f = fopen(path, "w")) == NULL)
        return was;
    for (int i = 0; i < n; i++)
        fprintf(f, "%s\n", lines[i]);
    if (on)
        fprintf(f, "autohide\n");
    fclose(f);
    return on;
}

static void on_autohide(vui_widget *w, void *ctx)
{
    (void)ctx;
    dock_autohide(true, vui_checkbox_checked(w));
}

static void on_dark(vui_widget *w, void *ctx)
{
    (void)ctx;
    vui_theme_set(vui_checkbox_checked(w) ? "dark" : "light");
}

int main(void)
{
    static const char *const modes[] = { "800x600", "1024x768", "1280x720", "1280x800", "1920x1080" };
    static const char *const layouts[] = { "us", "cz" };
    unsigned bw = 0, bh = 0, w = 0, h = 0;
    FILE *f = fopen("/dev/fbmode", "r");
    if (f)
        fscanf(f, "%ux%u %ux%u", &w, &h, &bw, &bh), fclose(f);
    vui_window *win = vui_window_new("Settings", 0, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    char text[64];
    snprintf(text, sizeof(text), "Screen: %ux%u (the boot mode is the largest)", w, h);
    vui_label(root, text);
    vui_widget *row = vui_hbox(root);
    for (int i = 0; i < 5; i++)
    {
        unsigned mw, mh;
        if (sscanf(modes[i], "%ux%u", &mw, &mh) == 2 && mw <= bw && mh <= bh)
            vui_button(row, modes[i], on_mode, (void *)modes[i]);
    }
    vui_label(root, "Keyboard layout:");
    row = vui_hbox(root);
    for (int i = 0; i < 2; i++)
        vui_button(row, layouts[i], on_layout, (void *)layouts[i]);
    vui_checkbox(root, "Dark mode", vui_theme.bg == vel_theme_dark.window, on_dark, NULL); // UI.md's toggle
    vui_checkbox(root, "Hide the dock automatically", dock_autohide(false, false), on_autohide, NULL);
    vui_label(root, "Scale (HiDPI):");
    row = vui_hbox(root);
    vui_button(row, "1x", on_scale, "1");
    vui_button(row, "2x", on_scale, "2");
    vui_label(root, "Desktop colour:");
    row = vui_hbox(root);
    vui_button(row, "Blue", on_wallpaper, "204060");
    vui_button(row, "Green", on_wallpaper, "205040");
    vui_button(row, "Grey", on_wallpaper, "505050");
    vui_button(row, "Black", on_wallpaper, "000000");
    vui_button(row, "Picture...", on_picture, NULL);
    vui_button(row, "No picture", on_no_picture, NULL);
    vui_label(root, "Time zone (the panel's clock):");
    row = vui_hbox(root);
    vui_button(row, "UTC", on_zone, "UTC0");
    vui_button(row, "Prague", on_zone, "CET-1CEST,M3.5.0,M10.5.0/3");
    vui_button(row, "London", on_zone, "GMT0BST,M3.5.0/1,M10.5.0");
    vui_button(row, "New York", on_zone, "EST5EDT,M3.2.0,M11.1.0");
    vui_label(root, "Lock the screen after (Ctrl+Alt+L locks now):");
    row = vui_hbox(root);
    vui_button(row, "Never", on_lock_idle, "0");
    vui_button(row, "1 min", on_lock_idle, "60");
    vui_button(row, "5 min", on_lock_idle, "300");
    vui_button(row, "15 min", on_lock_idle, "900");
    vui_label(root, "Network (card, address/prefix, gateway, DNS):");
    net_status = vui_label(root, "");
    row = vui_hbox(root);
    net_card = vui_textbox(row, 5);
    net_addr = vui_textbox(row, 18);
    net_gw = vui_textbox(row, 15);
    net_dns = vui_textbox(row, 15);
    vui_textbox_set_text(net_card, "en1");
    row = vui_hbox(root);
    vui_button(row, "Use this address", on_net_apply, NULL);
    vui_button(row, "Use DHCP", on_net_dhcp, NULL);
    net_refresh();
    vui_label(root, "Volume:");
    row = vui_hbox(root);
    static const char *const volumes[] = { "0", "25", "50", "75", "100" };
    for (int i = 0; i < 5; i++)
        vui_button(row, volumes[i], on_volume, (void *)volumes[i]);
    return vui_run(win);
}
