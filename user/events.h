// The calendar's events (v1.1.0), for the Calendar app and the panel: every .ics file (iCalendar, RFC 5545) in
// ~/.local/share/calendar. local.ics is the person's own and the only one written here.
// Times are minutes since 1970 on the clock on the wall, without a time zone: an event at 14:00 stays at 14:00.
#pragma once
#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DAY_MIN 1440L
#define EVENTS_OWN "local.ics"
#define ICS_MOST (8 << 20) // a file's bytes

struct rule { // how it repeats (RRULE)
    char freq;                // 'D', 'W', 'M', 'Y'; 0: it doesn't
    int every, count, pos;    // count 0: no end; pos: of the days a period has, only the nth (BYSETPOS), 0: all
    long until;               // the last time it may start, 0: none
    int nweekday, nday, nmonth;
    struct { signed char nth, day; } weekday[14]; // "2TU": the second Tuesday of the month; nth 0: each. 0 is Monday
    signed char day[31], month[12];
};

enum { ZONE_LOCAL, ZONE_UTC };

struct event {
    char *uid, *title, *place, *note, *source; // source: its file
    long start, length; // minutes; in its zone, for one that repeats
    bool all_day, cancelled;
    int zone;
    struct rule rule;
    long *skip; // the times it leaves out (local ones)
    int nskip;
    long instead; // it takes the place of the one its series (the same uid) has at this time; 0: none
};

struct occurrence { const struct event *event; long start, end; }; // end: the first minute after it

static struct event *events;
static int nevents;

// ---- days ----

static inline long day_number(int y, int m, int d) // days since 1970; month 1 to 12
{
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
    long doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

static inline void day_date(long day, int *y, int *m, int *d)
{
    day += 719468;
    long era = (day >= 0 ? day : day - 146096) / 146097, doe = day - era * 146097;
    long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400 + (*m <= 2));
}

static inline int day_weekday(long day) { return (int)(((day + 3) % 7 + 7) % 7); } // 0 Monday
static inline int month_length(int y, int m) { return (int)(day_number(m == 12 ? y + 1 : y, m == 12 ? 1 : m + 1, 1) - day_number(y, m, 1)); }
static inline long floor_div(long a, long b) { return a / b - (a % b < 0); }

static inline long wall_time(time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    return day_number(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday) * DAY_MIN + tm.tm_hour * 60 + tm.tm_min;
}

static inline time_t wall_epoch(long at)
{
    int y, m, d;
    day_date(floor_div(at, DAY_MIN), &y, &m, &d);
    struct tm tm = { .tm_year = y - 1900, .tm_mon = m - 1, .tm_mday = d, .tm_min = (int)(at - floor_div(at, DAY_MIN) * DAY_MIN), .tm_isdst = -1 };
    return mktime(&tm);
}

static inline long zone_local(int zone, long at) // a time in that zone, here
{
    return zone == ZONE_UTC ? wall_time((time_t)at * 60) : at;
}

// ---- repeating ----

static inline bool rule_month(const struct rule *r, int m)
{
    for (int i = 0; i < r->nmonth; i++)
        if (r->month[i] == m)
            return true;
    return r->nmonth == 0;
}

// the days of a month the rule names; own: its first one's, for a rule that names none
static inline int rule_in_month(const struct rule *r, int y, int m, int own, long *out)
{
    int n = 0, length = month_length(y, m);
    long first = day_number(y, m, 1);
    for (int d = 1; d <= length; d++)
    {
        bool ok = r->nday || r->nweekday || d == own;
        for (int i = 0; i < r->nday; i++)
            if (r->day[i] == d || r->day[i] == d - length - 1)
                break;
            else if (i == r->nday - 1)
                ok = false;
        for (int i = 0; i < r->nweekday; i++)
            if (r->weekday[i].day == day_weekday(first + d - 1) && (r->weekday[i].nth == 0 || r->weekday[i].nth == (d - 1) / 7 + 1 || r->weekday[i].nth == -((length - d) / 7 + 1)))
                break;
            else if (i == r->nweekday - 1)
                ok = false;
        if (ok)
            out[n++] = first + d - 1;
    }
    return n;
}

// the days of the kth period (day, week, month or year) after the one it starts in; *first: the period's first day
static inline int rule_days(const struct rule *r, long start, long k, long *first, long *out)
{
    int y, m, d, n = 0;
    day_date(start, &y, &m, &d);
    if (r->freq == 'D' || r->freq == 'W')
    {
        *first = r->freq == 'D' ? start + k * r->every : start - day_weekday(start) + 7 * k * r->every;
        for (long day = *first; day < *first + (r->freq == 'D' ? 1 : 7); day++)
        {
            bool ok = r->nweekday || r->freq == 'D' || day_weekday(day) == day_weekday(start);
            for (int i = 0; i < r->nweekday; i++)
                if (r->weekday[i].day == day_weekday(day))
                    break;
                else if (i == r->nweekday - 1)
                    ok = false;
            day_date(day, &y, &m, &d);
            for (int i = 0; i < r->nday && r->freq == 'D'; i++)
                if (r->day[i] == d || r->day[i] == d - month_length(y, m) - 1)
                    break;
                else if (i == r->nday - 1)
                    ok = false;
            if (ok && rule_month(r, m))
                out[n++] = day;
        }
    }
    else if (r->freq == 'M')
    {
        long at = y * 12L + m - 1 + k * r->every;
        y = (int)(at / 12), m = (int)(at % 12) + 1;
        *first = day_number(y, m, 1);
        if (rule_month(r, m))
            n = rule_in_month(r, y, m, d, out);
    }
    else // shortcut: a yearly rule's BYDAY without BYMONTH, BYWEEKNO and BYYEARDAY are taken as the month's it starts in
    {
        y += (int)(k * r->every);
        *first = day_number(y, 1, 1);
        for (int i = 1; i <= 12; i++)
            if (r->nmonth ? rule_month(r, i) : i == m)
                n += rule_in_month(r, y, i, d, out + n);
    }
    int at = r->pos > 0 ? r->pos - 1 : n + r->pos;
    if (r->pos)
        n = at >= 0 && at < n ? (out[0] = out[at], 1) : 0;
    return n;
}

typedef void (*occurrence_cb)(const struct occurrence *o, void *ctx);

static inline void event_between(const struct event *e, long from, long to, occurrence_cb cb, void *ctx)
{
    struct occurrence o = { e, e->start, e->start + e->length };
    long least = e->length > 0 ? e->length : 1; // one that takes no time still shows
    if (e->cancelled)
        return;
    if (e->rule.freq == 0)
    {
        if (o.start < to && o.start + least > from)
            cb(&o, ctx);
        return;
    }
    const struct rule *r = &e->rule;
    long day0 = floor_div(e->start, DAY_MIN), minute = e->start - day0 * DAY_MIN, days[366], first;
    int seen = 0, longest = r->freq == 'D' ? 1 : r->freq == 'W' ? 7 : r->freq == 'M' ? 31 : 366;
    long k = r->count ? 0 : (from - least - e->start) / DAY_MIN / longest / r->every - 2; // never too far
    for (k = k < 0 ? 0 : k;; k++)
    {
        int n = rule_days(r, day0, k, &first, days);
        if (first > floor_div(to, DAY_MIN) + 1)
            return;
        for (int i = 0; i < n; i++)
        {
            long at = days[i] * DAY_MIN + minute;
            if (at < e->start)
                continue;
            if (r->count && ++seen > r->count)
                return;
            if (at > to + DAY_MIN || (!r->until && at + least < from - DAY_MIN)) // a zone is a day away at most
                continue;
            o.start = zone_local(e->all_day ? ZONE_LOCAL : e->zone, at);
            o.end = o.start + e->length;
            if (r->until && o.start > r->until)
                return;
            bool skipped = false;
            for (int s = 0; s < e->nskip && !skipped; s++)
                skipped = e->skip[s] == o.start;
            if (!skipped && o.start < to && o.start + least > from)
                cb(&o, ctx);
        }
    }
}

static inline void events_between(long from, long to, occurrence_cb cb, void *ctx)
{
    for (int i = 0; i < nevents; i++)
        event_between(&events[i], from, to, cb, ctx);
}

// ---- reading ----

static inline const char *events_folder(char *buf, size_t size, const char *file) // file "": the folder itself
{
    const char *home = getenv("HOME");
    return home && snprintf(buf, size, "%s/.local/share/calendar%s%s", home, file[0] ? "/" : "", file) < (int)size ? buf : NULL;
}

static inline void event_free(struct event *e)
{
    free(e->uid), free(e->title), free(e->place), free(e->note), free(e->source), free(e->skip);
    memset(e, 0, sizeof(*e));
}

static inline struct event *event_add(void) // a new one, empty
{
    struct event *more = realloc(events, (size_t)(nevents + 1) * sizeof(*more));
    if (more == NULL)
        return NULL;
    events = more;
    memset(&events[nevents], 0, sizeof(events[0]));
    return &events[nevents++];
}

static inline void event_skip(struct event *e, long at)
{
    long *more = realloc(e->skip, (size_t)(e->nskip + 1) * sizeof(long));
    if (more)
        e->skip = more, e->skip[e->nskip++] = at;
}

static inline char *ics_text(const char *s) // without its escapes
{
    char *out = malloc(strlen(s) + 1), *o = out;
    for (; out && *s; s++)
        if (*s == '\\' && s[1])
            s++, *o++ = *s == 'n' || *s == 'N' ? '\n' : *s;
        else
            *o++ = *s;
    if (out)
        *o = '\0';
    return out;
}

// "20261231" or "20261231T140000", with a Z in UTC; false: neither
static inline bool ics_when(const char *s, long *at, bool *all_day, bool *utc)
{
    if (strspn(s, "0123456789") != 8)
        return false;
    int date = atoi(s), y = date / 10000, m = date / 100 % 100, d = date % 100, h = 0, min = 0;
    if (y < 1 || m < 1 || m > 12 || d < 1 || d > month_length(y, m))
        return false;
    *all_day = s[8] != 'T';
    if (!*all_day)
    {
        if (strspn(s + 9, "0123456789") < 4)
            return false;
        h = (s[9] - '0') * 10 + s[10] - '0', min = (s[11] - '0') * 10 + s[12] - '0';
        if (h > 24 || min > 59)
            return false;
    }
    *utc = s[strlen(s) - 1] == 'Z';
    *at = day_number(y, m, d) * DAY_MIN + h * 60 + min;
    return true;
}

static inline long ics_length(const char *s) // "P1DT2H30M", in minutes
{
    long all = 0, n = 0;
    for (; *s; s++)
        if (*s >= '0' && *s <= '9')
            n = n < 1000000 ? n * 10 + *s - '0' : n;
        else
            all += *s == 'W' ? n * 7 * DAY_MIN : *s == 'D' ? n * DAY_MIN : *s == 'H' ? n * 60 : *s == 'M' ? n : 0, n = 0;
    return all;
}

static inline void ics_rule(char *s, struct rule *r)
{
    static const char days[] = "MOTUWETHFRSASU";
    memset(r, 0, sizeof(*r));
    r->every = 1;
    for (char *save, *part = strtok_r(s, ";", &save); part; part = strtok_r(NULL, ";", &save))
    {
        char *v = strchr(part, '=');
        if (v == NULL)
            continue;
        *v++ = '\0';
        if (strcmp(part, "FREQ") == 0)
            r->freq = v[0] == 'D' || v[0] == 'W' || v[0] == 'Y' ? v[0] : strcmp(v, "MONTHLY") == 0 ? 'M' : '\0';
        else if (strcmp(part, "INTERVAL") == 0)
            r->every = atoi(v) > 0 && atoi(v) < 10000 ? atoi(v) : 1;
        else if (strcmp(part, "COUNT") == 0)
            r->count = atoi(v) > 0 ? atoi(v) : 0;
        else if (strcmp(part, "BYSETPOS") == 0)
            r->pos = atoi(v);
        else if (strcmp(part, "UNTIL") == 0)
        {
            bool all_day, utc;
            if (ics_when(v, &r->until, &all_day, &utc))
                r->until = all_day ? r->until + DAY_MIN - 1 : utc ? zone_local(ZONE_UTC, r->until) : r->until;
        }
        else
            for (char *more, *one = strtok_r(v, ",", &more); one; one = strtok_r(NULL, ",", &more))
            {
                int n = (int)strtol(one, &one, 10);
                if (strcmp(part, "BYDAY") == 0 && r->nweekday < 14 && strlen(one) == 2)
                {
                    for (int i = 0; i < 7; i++)
                        if (memcmp(one, days + 2 * i, 2) == 0)
                            r->weekday[r->nweekday].nth = (signed char)n, r->weekday[r->nweekday++].day = (signed char)i;
                }
                else if (strcmp(part, "BYMONTHDAY") == 0 && r->nday < 31 && n >= -31 && n <= 31 && n)
                    r->day[r->nday++] = (signed char)n;
                else if (strcmp(part, "BYMONTH") == 0 && r->nmonth < 12 && n >= 1 && n <= 12)
                    r->month[r->nmonth++] = (signed char)n;
            }
    }
}

// one VEVENT line; its value is changed
static inline void ics_line(struct event *e, const char *name, const char *params, char *value, long *end)
{
    char **text = strcmp(name, "UID") == 0 ? &e->uid : strcmp(name, "SUMMARY") == 0 ? &e->title : strcmp(name, "LOCATION") == 0 ? &e->place
                : strcmp(name, "DESCRIPTION") == 0 ? &e->note : NULL;
    long at;
    bool all_day, utc;
    (void)params;
    if (text)
        free(*text), *text = ics_text(value);
    else if (strcmp(name, "RRULE") == 0)
        ics_rule(value, &e->rule);
    else if (strcmp(name, "STATUS") == 0)
        e->cancelled = strcmp(value, "CANCELLED") == 0;
    else if (strcmp(name, "DURATION") == 0)
        e->length = ics_length(value);
    else if (strcmp(name, "EXDATE") == 0)
    {
        for (char *save, *one = strtok_r(value, ",", &save); one; one = strtok_r(NULL, ",", &save))
            if (ics_when(one, &at, &all_day, &utc))
                event_skip(e, utc ? zone_local(ZONE_UTC, at) : at);
    }
    else if ((strcmp(name, "DTSTART") == 0 || strcmp(name, "DTEND") == 0 || strcmp(name, "RECURRENCE-ID") == 0) && ics_when(value, &at, &all_day, &utc))
    {
        if (name[2] == 'S')
            e->start = at, e->all_day = all_day, e->zone = utc ? ZONE_UTC : ZONE_LOCAL;
        else if (name[2] == 'E')
            *end = at;
        else
            e->instead = utc ? zone_local(ZONE_UTC, at) : at;
    }
}

static inline void ics_event_done(struct event *e, long end, const char *source)
{
    e->source = strdup(source);
    if (end > e->start)
        e->length = end - e->start;
    else if (e->length == 0 && e->all_day)
        e->length = DAY_MIN;
    if (e->uid == NULL)
        e->uid = strdup("");
    if (e->title == NULL)
        e->title = strdup("");
    if (e->rule.freq == 0 && !e->all_day)
        e->start = zone_local(e->zone, e->start), e->zone = ZONE_LOCAL;
    if (e->start == 0 || e->uid == NULL || e->title == NULL || e->source == NULL)
        event_free(e), nevents--;
}

static inline void ics_parse(char *text, const char *source) // text is changed
{
    char *to = text;
    for (const char *s = text; *s; s++) // a line that begins with a space goes on the one before
        if (*s == '\r' && s[1] == '\n')
            ;
        else if (*s == '\n' && (s[1] == ' ' || s[1] == '\t'))
            s++;
        else
            *to++ = *s;
    *to = '\0';
    struct event *e = NULL;
    long end = 0;
    int inner = 0; // in an alarm of the event
    for (char *save, *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
    {
        char *v = line;
        for (bool quoted = false; *v && (quoted || *v != ':'); v++)
            quoted ^= *v == '"';
        if (*v == '\0')
            continue;
        *v++ = '\0';
        char *params = strchr(line, ';');
        if (params)
            *params++ = '\0';
        if (strcmp(line, "BEGIN") == 0 && strcmp(v, "VEVENT") == 0 && e == NULL)
            e = event_add(), end = 0, inner = 0;
        else if (e && strcmp(line, "BEGIN") == 0)
            inner++;
        else if (e && strcmp(line, "END") == 0 && inner > 0)
            inner--;
        else if (e && strcmp(line, "END") == 0)
            ics_event_done(e, end, source), e = NULL;
        else if (e && inner == 0)
            ics_line(e, line, params ? params : "", v, &end);
    }
    if (e) // the file was cut off
        event_free(e), nevents--;
}

static inline char *file_text(const char *path)
{
    FILE *f = fopen(path, "r");
    struct stat st;
    char *text = f && fstat(fileno(f), &st) == 0 && st.st_size <= ICS_MOST ? malloc((size_t)st.st_size + 1) : NULL;
    if (text)
        text[fread(text, 1, (size_t)st.st_size, f)] = '\0';
    if (f)
        fclose(f);
    return text;
}

static inline void events_clear(void)
{
    while (nevents > 0)
        event_free(&events[--nevents]);
}

static inline void events_settle(void) // those that take the place of one of a series
{
    for (int i = 0; i < nevents; i++)
        for (int k = 0; events[i].instead && k < nevents; k++)
            if (events[k].rule.freq && events[k].instead == 0 && strcmp(events[k].uid, events[i].uid) == 0 && strcmp(events[k].source, events[i].source) == 0)
                event_skip(&events[k], events[i].instead);
}

static inline void events_load(void)
{
    char path[512];
    events_clear();
    DIR *d = events_folder(path, sizeof(path), "") ? opendir(path) : NULL;
    for (struct dirent *f; d && (f = readdir(d));)
    {
        size_t n = strlen(f->d_name);
        char *text = n > 4 && strcmp(f->d_name + n - 4, ".ics") == 0 && events_folder(path, sizeof(path), f->d_name) ? file_text(path) : NULL;
        if (text)
            ics_parse(text, f->d_name);
        free(text);
    }
    if (d)
        closedir(d);
    events_settle();
}

static inline bool events_changed(void) // since the last call: each file is written beside and renamed, which the folder notices
{
    static struct timespec seen;
    static bool there;
    char path[512];
    struct stat st = { 0 };
    bool now = events_folder(path, sizeof(path), "") && stat(path, &st) == 0;
    bool changed = now != there || st.st_mtim.tv_sec != seen.tv_sec || st.st_mtim.tv_nsec != seen.tv_nsec
                || (now && time(NULL) - st.st_mtim.tv_sec < 3); // it may change twice in one second
    seen = st.st_mtim, there = now;
    return changed;
}

// ---- writing ----

static inline void ics_put_text(FILE *f, const char *name, const char *s)
{
    if (s == NULL || s[0] == '\0')
        return;
    fprintf(f, "%s:", name);
    for (; *s; s++)
        if (*s == '\n')
            fputs("\\n", f);
        else
            fprintf(f, "%s%c", strchr("\\;,", *s) ? "\\" : "", *s);
    fputs("\r\n", f);
}

static inline void ics_put_when(FILE *f, const char *name, long at, bool all_day)
{
    int y, m, d;
    day_date(floor_div(at, DAY_MIN), &y, &m, &d);
    long min = at - floor_div(at, DAY_MIN) * DAY_MIN;
    if (all_day)
        fprintf(f, "%s;VALUE=DATE:%04d%02d%02d\r\n", name, y, m, d);
    else
        fprintf(f, "%s:%04d%02d%02dT%02ld%02ld00\r\n", name, y, m, d, min / 60, min % 60);
}

static inline bool events_save(void) // the person's own; their rules are only FREQ, INTERVAL and UNTIL
{
    char path[512], tmp[520], *slash;
    if (events_folder(path, sizeof(path), EVENTS_OWN) == NULL)
        return false;
    for (slash = strstr(path, "/.local"); slash && (slash = strchr(slash + 1, '/'));) // ~/.local, share, calendar
        *slash = '\0', mkdir(path, 0700), *slash = '/';
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE *f = fopen(tmp, "w");
    if (f == NULL)
        return false;
    time_t now = time(NULL);
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", gmtime(&now));
    fputs("BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//VEL OS//Calendar//EN\r\n", f);
    for (int i = 0; i < nevents; i++)
    {
        const struct event *e = &events[i];
        if (strcmp(e->source, EVENTS_OWN) != 0)
            continue;
        fputs("BEGIN:VEVENT\r\n", f);
        ics_put_text(f, "UID", e->uid);
        fprintf(f, "DTSTAMP:%s\r\n", stamp);
        ics_put_when(f, "DTSTART", e->start, e->all_day);
        ics_put_when(f, "DTEND", e->start + e->length, e->all_day);
        ics_put_text(f, "SUMMARY", e->title);
        ics_put_text(f, "LOCATION", e->place);
        ics_put_text(f, "DESCRIPTION", e->note);
        if (e->rule.freq)
        {
            fprintf(f, "RRULE:FREQ=%s", e->rule.freq == 'D' ? "DAILY" : e->rule.freq == 'W' ? "WEEKLY" : e->rule.freq == 'M' ? "MONTHLY" : "YEARLY");
            if (e->rule.every > 1)
                fprintf(f, ";INTERVAL=%d", e->rule.every);
            int y, m, d;
            day_date(floor_div(e->rule.until, DAY_MIN), &y, &m, &d);
            if (e->rule.until)
                fprintf(f, ";UNTIL=%04d%02d%02d", y, m, d);
            fputs("\r\n", f);
        }
        for (int s = 0; s < e->nskip; s++)
            ics_put_when(f, "EXDATE", e->skip[s], e->all_day);
        fputs("END:VEVENT\r\n", f);
    }
    fputs("END:VCALENDAR\r\n", f);
    bool ok = !ferror(f);
    if (fclose(f) != 0 || !ok || rename(tmp, path) != 0)
        return unlink(tmp), false;
    return true;
}
