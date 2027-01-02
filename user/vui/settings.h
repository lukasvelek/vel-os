// <velos/settings.h> (M37d): the desktop's settings in one file, ~/.config/vel/settings, a `key=value` line each.
// Keys: theme (dark, light, contrast), accent (theme.h's vel_accents), scale (100, 125, 150, 200; 1 and 2 from M32c), wallpaper (RRGGBB), wallpaper-image (a path), timezone (a POSIX TZ),
// lock-idle (seconds), dock-autohide (0, 1), key-delay and key-rate (ms), pointer-speed (1-4), double-click (ms),
// natural-scroll (0, 1). The first read moves M32c's separate files (~/.config/theme and the rest) into it.
// A program that changes one sends WM_REQ_RELOAD; wm reads its own and tells every window (WM_RELOAD).
#pragma once
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define VEL_SETTINGS_MAX 32

static inline bool vel_settings_path(char *path, size_t n, const char *name)
{
    const char *home = getenv("HOME");
    return home && snprintf(path, n, "%s/.config/%s", home, name) < (int)n;
}

// the file's lines into keys/values; returns how many (0 for a missing file)
static inline int vel_settings_read(char keys[][32], char values[][128])
{
    char path[512], line[200];
    int n = 0;
    FILE *f = vel_settings_path(path, sizeof(path), "vel/settings") ? fopen(path, "r") : NULL;
    while (f && fgets(line, sizeof(line), f) && n < VEL_SETTINGS_MAX)
    {
        line[strcspn(line, "\n")] = '\0';
        char *eq = strchr(line, '=');
        if (eq == NULL || eq - line >= 32)
            continue;
        snprintf(keys[n], 32, "%.*s", (int)(eq - line), line);
        snprintf(values[n], 128, "%s", eq + 1);
        n++;
    }
    if (f)
        fclose(f);
    return n;
}

static inline int vel_settings_write(char keys[][32], char values[][128], int n)
{
    char path[512], tmp[520];
    if (!vel_settings_path(path, sizeof(path), "."))
        return -1;
    mkdir(path, 0700); // ~/.config itself first
    vel_settings_path(path, sizeof(path), "vel");
    mkdir(path, 0700);
    vel_settings_path(path, sizeof(path), "vel/settings");
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE *f = fopen(tmp, "w");
    if (f == NULL)
        return -1;
    for (int i = 0; i < n; i++)
        fprintf(f, "%s=%s\n", keys[i], values[i]);
    if (fclose(f) != 0)
        return -1;
    return rename(tmp, path); // a reader never sees half a file
}

// M32c's files, read once into the new file and removed (also makes the file, so this happens once)
static inline void vel_settings_migrate(void)
{
    static const char *const old[] = { "theme", "scale", "wallpaper", "wallpaper-image", "timezone", "lock-idle" };
    char path[512], keys[VEL_SETTINGS_MAX][32], values[VEL_SETTINGS_MAX][128];
    struct stat st;
    if (!vel_settings_path(path, sizeof(path), "vel/settings") || stat(path, &st) == 0)
        return;
    int n = 0;
    for (size_t i = 0; i < sizeof(old) / sizeof(old[0]); i++)
    {
        FILE *f = vel_settings_path(path, sizeof(path), old[i]) ? fopen(path, "r") : NULL;
        if (f == NULL)
            continue;
        snprintf(keys[n], 32, "%s", old[i]);
        if (fgets(values[n], 128, f) == NULL)
            values[n][0] = '\0';
        values[n][strcspn(values[n], "\n")] = '\0';
        fclose(f);
        n++;
    }
    if (vel_settings_write(keys, values, n) == 0)
        for (size_t i = 0; i < sizeof(old) / sizeof(old[0]); i++)
            if (vel_settings_path(path, sizeof(path), old[i]))
                unlink(path);
}

// the value of `key` into out (dflt when it is not set); true if it was set
static inline bool vel_setting(const char *key, char *out, size_t n, const char *dflt)
{
    char keys[VEL_SETTINGS_MAX][32], values[VEL_SETTINGS_MAX][128];
    vel_settings_migrate();
    int count = vel_settings_read(keys, values);
    for (int i = 0; i < count; i++)
        if (strcmp(keys[i], key) == 0)
            return snprintf(out, n, "%s", values[i]), true;
    snprintf(out, n, "%s", dflt);
    return false;
}

// this program's local time, and that of those it starts, is the zone in the settings (without one it stays the system's,
// /etc/localtime); true if it is another than before. libvui does it for its programs, also when the zone changes
static inline bool vel_zone_apply(void)
{
    char tz[64];
    const char *was = getenv("TZ");
    if (!vel_setting("timezone", tz, sizeof(tz), "") || tz[0] == '\0' || (was && strcmp(was, tz) == 0))
        return false;
    setenv("TZ", tz, 1);
    tzset();
    return true;
}

static inline long vel_setting_int(const char *key, long dflt)
{
    char v[32];
    return vel_setting(key, v, sizeof(v), "") && v[0] ? strtol(v, NULL, 10) : dflt;
}

static inline int vel_setting_set(const char *key, const char *value)
{
    char keys[VEL_SETTINGS_MAX][32], values[VEL_SETTINGS_MAX][128];
    if (strpbrk(value, "\n") || strlen(key) >= 32)
        return -1;
    vel_settings_migrate();
    int n = vel_settings_read(keys, values), i = 0;
    while (i < n && strcmp(keys[i], key) != 0)
        i++;
    if (i == n && n == VEL_SETTINGS_MAX)
        return -1;
    snprintf(keys[i], 32, "%s", key);
    snprintf(values[i], 128, "%s", value);
    return vel_settings_write(keys, values, i == n ? n + 1 : n);
}
