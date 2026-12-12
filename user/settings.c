// Settings (M28f): the screen's resolution (virtio-gpu; wm asks the kernel), the keyboard layout, the theme, desktop colour and time zone (M32c) and
// the master volume (the sound server, M32a).
#include "sound.h"
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

static void on_theme(vui_widget *w, void *name)
{
    (void)w;
    vui_theme_set(name);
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
    vui_label(root, "Theme:");
    row = vui_hbox(root);
    vui_button(row, "Light", on_theme, "light");
    vui_button(row, "Dark", on_theme, "dark");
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
    vui_label(root, "Volume:");
    row = vui_hbox(root);
    static const char *const volumes[] = { "0", "25", "50", "75", "100" };
    for (int i = 0; i < 5; i++)
        vui_button(row, volumes[i], on_volume, (void *)volumes[i]);
    return vui_run(win);
}
