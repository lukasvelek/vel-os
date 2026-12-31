// Notifications (v1.1.0): what the person decided about them, for the panel, which follows it, and Settings, where it is
// changed. In the settings file:
//   silent-hours=1 22:00 07:00     silent mode every day between these (0: not)
//   silent=1 1798729072            turned on (0: off) by hand at that time: until the silent hours next begin or end
// ~/.local/state/vel/notifiers: a line for each program that has sent one, "ID<tab>name"; ~/.config/vel/no-notifications
// (app_allowed) has the IDs of those that may not. Include after "session.h".
#pragma once
#include <velos/settings.h>

#define NOTIFY_SYSTEM "system" // the ID of the system's own

static inline bool state_file(char *path, size_t n, const char *name) // in ~/.local/state/vel, which is made
{
    char dir[256], rest[80];
    static const char *const parts[] = { ".local", ".local/state", ".local/state/vel" };
    for (int i = 0; i < 3; i++)
        if (session_path(dir, sizeof(dir), parts[i]))
            mkdir(dir, i < 2 ? 0755 : 0700);
    snprintf(rest, sizeof(rest), ".local/state/vel/%s", name);
    return session_path(path, n, rest) != NULL;
}

static inline int silent_minutes(const char *s) // "22:00": minutes after midnight, or -1
{
    int h, m;
    char rest;
    return sscanf(s, "%2d:%2d%c", &h, &m, &rest) == 2 && h >= 0 && h < 24 && m >= 0 && m < 60 ? h * 60 + m : -1;
}

struct silent_hours { bool on; char from[8], to[8]; };

static inline struct silent_hours silent_hours(void)
{
    struct silent_hours s = { false, "22:00", "07:00" };
    char v[32];
    int on;
    if (vel_setting("silent-hours", v, sizeof(v), "") && sscanf(v, "%d %7s %7s", &on, s.from, s.to) == 3)
        s.on = on != 0;
    return s;
}

// whether it is silent at `now`, given the two settings: by_hand and since from `silent` (since 0: never touched)
static inline bool silent_at(time_t now, const struct silent_hours *s, bool by_hand, time_t since)
{
    int from = silent_minutes(s->from), to = silent_minutes(s->to);
    if (!s->on || from < 0 || to < 0 || from == to)
        return since != 0 && by_hand;
    struct tm tm;
    localtime_r(&now, &tm);
    int m = tm.tm_hour * 60 + tm.tm_min, a = (m - from + 1440) % 1440, b = (m - to + 1440) % 1440;
    time_t turned = now - (a < b ? a : b) * 60 - tm.tm_sec; // when the hours last began or ended
    return since >= turned && since <= now ? by_hand : a < b;
}

static inline bool silent_now(void)
{
    char v[40];
    int on = 0;
    long long since = 0;
    struct silent_hours s = silent_hours();
    if (vel_setting("silent", v, sizeof(v), "") && sscanf(v, "%d %lld", &on, &since) != 2)
        on = 0, since = 0;
    return silent_at(time(NULL), &s, on != 0, (time_t)since);
}

static inline void silent_set(bool on) // by hand; the caller sends WM_REQ_RELOAD
{
    char v[40];
    snprintf(v, sizeof(v), "%d %lld", on, (long long)time(NULL));
    vel_setting_set("silent", v);
}

struct notifier { char id[80], name[64]; };

static inline int notifiers(struct notifier *out, int max)
{
    char path[256], line[160];
    int n = 0;
    FILE *f = state_file(path, sizeof(path), "notifiers") ? fopen(path, "r") : NULL;
    while (f && n < max && fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\n")] = '\0';
        char *tab = strchr(line, '\t');
        if (tab == NULL)
            continue;
        *tab = '\0';
        snprintf(out[n].id, sizeof(out[n].id), "%s", line);
        snprintf(out[n++].name, sizeof(out[0].name), "%s", tab + 1);
    }
    if (f)
        fclose(f);
    return n;
}

#define NOTIFIERS 64 // more are not listed, but their notifications come
static inline void notifier_seen(const char *id, const char *name)
{
    static struct notifier all[NOTIFIERS];
    char path[256];
    int n = notifiers(all, NOTIFIERS);
    for (int i = 0; i < n; i++)
        if (strcmp(all[i].id, id) == 0)
            return;
    FILE *f = n < NOTIFIERS && state_file(path, sizeof(path), "notifiers") ? fopen(path, "a") : NULL;
    if (f)
        fprintf(f, "%s\t%s\n", id, name), fclose(f);
}
