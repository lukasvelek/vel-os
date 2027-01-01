// Calendar (M37f): the panel's month calendar at full size. Previous and Next (or Page Up and Page Down, and the
// arrow keys a day or a week at a time) move through the months; Today goes back. The week starts as the region has it.
// Beside it are the selected day's events (events.h), to add, change and delete; a day that has some has dots.
// calendar --selftest checks the month arithmetic, the rules of events that repeat, and the window (make test).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <velos/vui.h>
#include <velos/theme.h>
#include "events.h"
#include "calendar_links.h"

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define CELL_W 56
#define CELL_H 40

static int year, month, day;       // the day selected (month 0 to 11)
static int today_y, today_m, today_d;
static vui_widget *grid, *title, *day_title, *day_list;
static vui_window *win;
static pid_t refreshing;      // calendar --refresh, while it runs
static bool refresh_again;    // something changed meanwhile
static int dots[32];          // how many events each day of the month has

static void day_show(void);
static void event_new(vui_widget *w, void *ctx);

static int days_in(int y, int m) { return month_length(y, m + 1); }
static int weekday(int y, int m, int d) { return day_weekday(day_number(y, m + 1, d)); } // 0 Monday
static long selected(void) { return day_number(year, month + 1, day); }

static int column(int y, int m, int d) { return (weekday(y, m, d) + vui_week_sunday()) % 7; } // in the grid

static void move_days(int n) // the selection n days on, across months and years
{
    day += n;
    while (day < 1)
    {
        if (--month < 0)
            month = 11, year--;
        day += days_in(year, month);
    }
    while (day > days_in(year, month))
    {
        day -= days_in(year, month);
        if (++month > 11)
            month = 0, year++;
    }
}

static void move_months(int n)
{
    month += n;
    year += month < 0 ? -1 : month > 11 ? 1 : 0;
    month = (month + 12) % 12;
    if (day > days_in(year, month))
        day = days_in(year, month);
}

static void count_dots(const struct occurrence *o, void *ctx)
{
    long first = *(long *)ctx, last = floor_div(o->end > o->start ? o->end - 1 : o->start, DAY_MIN);
    for (long d = floor_div(o->start, DAY_MIN); d <= last; d++)
        if (d >= first && d < first + 31)
            dots[d - first + 1]++;
}

static void refresh(void)
{
    static const char *const names[] = { "January", "February", "March", "April", "May ", "June", "July", "August",
                                         "September", "October", "November", "December" };
    char text[48];
    snprintf(text, sizeof(text), "%s %d", _(names[month]), year);
    vui_label_set_text(title, text);
    long first = day_number(year, month + 1, 1);
    memset(dots, 0, sizeof(dots));
    events_between(first * DAY_MIN, (first + days_in(year, month)) * DAY_MIN, count_dots, &first);
    vui_invalidate(grid);
    day_show();
}

static void grid_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = 7 * CELL_W; *ph = 7 * CELL_H; }

static int row_h(const vui_widget *w) { return w->h < 7 * CELL_H ? w->h / 7 : CELL_H; } // lower on a small screen

static void grid_draw(vui_widget *w)
{
    static const char *const names[] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
    const struct vel_theme *p = vui_palette();
    vui_fill(w->win, w->x, w->y, w->w, w->h, vui_theme.bg);
    int cw = w->w / 7, rh = row_h(w);
    for (int d = 0; d < 7; d++)
    {
        const char *name = _(names[(d + 7 - vui_week_sunday()) % 7]);
        vui_text(w->win, w->x + d * cw + (cw - vui_text_width(name)) / 2, w->y + 12, name, vui_theme.disabled);
    }
    int col = column(year, month, 1);
    for (int d = 1, row = 1; d <= days_in(year, month); d++)
    {
        int x = w->x + col * cw, y = w->y + row * rh;
        char text[4];
        snprintf(text, sizeof(text), "%d", d);
        bool today = year == today_y && month == today_m && d == today_d;
        if (d == day)
            vui_fill_round(w->win, x + 4, y + 4, cw - 8, rh - 8, 6, vui_theme.button_hot);
        if (today)
            vui_fill_round(w->win, x + cw / 2 - 14, y + 6, 28, rh - 12, 6, vui_theme.accent_on);
        vui_text(w->win, x + (cw - vui_text_width(text)) / 2, y + (rh - VUI_FONT_H) / 2, text, today ? 0xFFFFFF : vui_theme.fg);
        int n = dots[d] < 3 ? dots[d] : 3;
        for (int i = 0; i < n; i++)
            vui_fill_round(w->win, x + cw / 2 - (n * 6 - 2) / 2 + i * 6, y + rh - 11, 4, 4, 2, today ? 0xFFFFFF : p->accent);
        if (++col == 7)
            col = 0, row++;
    }
}

static int grid_event(vui_widget *w, const struct vui_event *e)
{
    if (e->type == VUI_POINTER_DOWN && e->button == 0)
    {
        vui_focus(w);
        int cw = w->w / 7, rh = row_h(w), col = (e->x - w->x) / cw, row = (e->y - w->y) / rh;
        int d = (row - 1) * 7 + col - column(year, month, 1) + 1;
        if (row >= 1 && d >= 1 && d <= days_in(year, month))
        {
            day = d, refresh();
            if (e->clicks == 2)
                event_new(NULL, NULL);
        }
        return 1;
    }
    if (e->type != VUI_KEY)
        return 0;
    switch (e->key)
    {
    case VUI_KEY_LEFT: move_days(-1); break;
    case VUI_KEY_RIGHT: move_days(1); break;
    case VUI_KEY_UP: move_days(-7); break;
    case VUI_KEY_DOWN: move_days(7); break;
    case 104: move_months(-1); break; // Page Up
    case 109: move_months(1); break;  // Page Down
    case VUI_KEY_ENTER: event_new(NULL, NULL); return 1;
    default: return 0;
    }
    refresh();
    return 1;
}

static const struct vui_ops grid_ops = { grid_measure, NULL, grid_draw, grid_event, NULL };

static void on_prev(vui_widget *w, void *ctx) { (void)w, (void)ctx; move_months(-1); refresh(); }
static void on_next(vui_widget *w, void *ctx) { (void)w, (void)ctx; move_months(1); refresh(); }
static void on_today(vui_widget *w, void *ctx) { (void)w, (void)ctx; year = today_y, month = today_m, day = today_d; refresh(); }

// ---- dates and times as text ----

static void date_text(char *out, size_t size, long d) // as people write one here: "31. 12. 2026", or "2026-12-31"
{
    int y, m, dd;
    day_date(d, &y, &m, &dd);
    if (_("YYYY-MM-DD")[0] == 'D')
        snprintf(out, size, "%d. %d. %d", dd, m, y);
    else
        snprintf(out, size, "%04d-%02d-%02d", y, m, dd);
}

// min to max numbers of up to four digits, one of the characters of `between` and maybe spaces after each but the last
static bool numbers(const char *s, const char *between, int *out, int min, int max)
{
    for (int i = 0;; i++)
    {
        int digits = 0;
        for (s += strspn(s, " "), out[i] = 0; *s >= '0' && *s <= '9' && digits < 4; s++, digits++)
            out[i] = out[i] * 10 + *s - '0';
        s += strspn(s, " ");
        if (digits == 0)
            return false;
        if (*s == '\0')
            return i + 1 >= min;
        if (i + 1 == max || strchr(between, *s++) == NULL)
            return false;
    }
}

static bool date_parse(const char *s, long *d) // both of them
{
    int n[3], y, m, dd;
    if (!numbers(s, "-./", n, 3, 3))
        return false;
    y = n[0] > 31 ? n[0] : n[2], m = n[1], dd = n[0] > 31 ? n[2] : n[0];
    if (y < 1970 || y > 9999 || m < 1 || m > 12 || dd < 1 || dd > month_length(y, m))
        return false;
    *d = day_number(y, m, dd);
    return true;
}

static void time_text(char *out, size_t size, long at) { snprintf(out, size, "%ld:%02ld", at % DAY_MIN / 60, at % 60); }

static bool time_parse(const char *s, long *min) // "14:30", "14.30" or "14"
{
    int n[2] = { 0 };
    if (!numbers(s, ":.", n, 1, 2))
        return false;
    *min = n[0] * 60 + n[1];
    return n[0] < 24 && n[1] < 60;
}

static void short_date(char *out, size_t size, long d) // "31 Dec"
{
    static const char *const names[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    int y, m, dd;
    day_date(d, &y, &m, &dd);
    snprintf(out, size, _("%d %s"), dd, _(names[m - 1]));
}

static void when_text(char *out, size_t size, const struct occurrence *o) // "14:00 – 15:30", "All day", "31 Dec 22:00 – 1 Jan 2:00"
{
    long first = o->start / DAY_MIN, last = (o->end > o->start ? o->end - 1 : o->start) / DAY_MIN;
    char from[32], to[32], a[16], b[16];
    short_date(from, sizeof(from), first);
    short_date(to, sizeof(to), last);
    if (o->event->all_day)
    {
        if (first == last)
            snprintf(out, size, "%s", _("All day"));
        else
            snprintf(out, size, "%s – %s", from, to);
        return;
    }
    time_text(a, sizeof(a), o->start);
    time_text(b, sizeof(b), o->end);
    if (o->start == o->end)
        snprintf(out, size, "%s", a);
    else if (first == last)
        snprintf(out, size, "%s – %s", a, b);
    else
        snprintf(out, size, "%s %s – %s %s", from, a, to, b);
}

// ---- an event's window ----

static const int repeats[][2] = { { 0, 1 }, { 'D', 1 }, { 'W', 1 }, { 'W', 2 }, { 'M', 1 }, { 'Y', 1 } }; // freq, every
static struct {
    vui_window *win;
    char uid[80];     // "": a new one
    long at;          // the start of the occurrence that was clicked
    long length;      // kept when the start changes
    vui_widget *title, *all_day, *day[2], *time[2], *repeat, *until, *until_row, *place, *note, *problem;
} ed;
static vui_window *ask_win; // which ones to delete

static void ed_closed(vui_window *w, void *ctx)
{
    (void)ctx;
    vui_window_close(w);
    if (w == ask_win)
        ask_win = NULL;
    else
        ed.win = NULL;
}

static struct event *own_event(const char *uid)
{
    for (int i = 0; i < nevents; i++)
        if (strcmp(events[i].source, EVENTS_OWN) == 0 && strcmp(events[i].uid, uid) == 0)
            return &events[i];
    return NULL;
}

static void save(void)
{
    if (!events_save(EVENTS_OWN))
        vui_message_box(_("Calendar"), _("The events can't be saved."));
    events_changed(); // it is ours
    refresh();
}

static void close_event(void) // both windows, but not from one of their buttons
{
    if (ask_win)
        vui_quit(ask_win);
    if (ed.win)
        vui_quit(ed.win);
    ask_win = ed.win = NULL; // vui_run frees them
}

static bool ed_when(int i, long *at) // the start (0) or the end (1); an all-day event ends with its last day
{
    long d, t = 0;
    if (!date_parse(vui_textbox_text(ed.day[i]), &d) || (!vui_checkbox_checked(ed.all_day) && !time_parse(vui_textbox_text(ed.time[i]), &t)))
        return false;
    *at = d * DAY_MIN + t + (i && vui_checkbox_checked(ed.all_day) ? DAY_MIN : 0);
    return true;
}

static void ed_show(int i, long at)
{
    char text[32];
    date_text(text, sizeof(text), (i && vui_checkbox_checked(ed.all_day) ? at - 1 : at) / DAY_MIN);
    vui_textbox_set_text(ed.day[i], text);
    if (vui_checkbox_checked(ed.all_day))
        return;
    time_text(text, sizeof(text), at);
    vui_textbox_set_text(ed.time[i], text);
}

static void on_when(vui_widget *w, void *ctx) // the end follows the start
{
    (void)ctx;
    static bool busy; // its own change of the end
    long start, end;
    if (busy || !ed_when(0, &start))
        return;
    busy = true;
    if (w == ed.day[1] || w == ed.time[1])
    {
        if (ed_when(1, &end) && end >= start)
            ed.length = end - start;
    }
    else
        ed_show(1, start + ed.length);
    busy = false;
}

static void on_all_day(vui_widget *w, void *ctx)
{
    (void)ctx;
    bool on = vui_checkbox_checked(w);
    for (int i = 0; i < 2; i++)
        ed.time[i]->flags = on ? ed.time[i]->flags | VUI_HIDDEN : ed.time[i]->flags & ~VUI_HIDDEN;
    ed.length = on ? (ed.length + DAY_MIN - 1) / DAY_MIN * DAY_MIN : 60;
    if (on && ed.length == 0)
        ed.length = DAY_MIN;
    on_when(ed.all_day, NULL);
    vui_window_fit(ed.win);
}

static void on_repeat(vui_widget *w, void *ctx)
{
    (void)ctx;
    ed.until_row->flags = vui_choice_selected(w) ? ed.until_row->flags & ~VUI_HIDDEN : ed.until_row->flags | VUI_HIDDEN;
    vui_window_fit(ed.win);
}

static bool set_text(char **to, const char *text)
{
    char *copy = strdup(text);
    if (copy == NULL)
        return false;
    free(*to);
    *to = copy;
    return true;
}

static const char *ed_save(void) // what is wrong, or NULL
{
    long start, end, until = 0;
    int repeat = vui_choice_selected(ed.repeat);
    if (vui_textbox_text(ed.title)[0] == '\0')
        return _("Give it a name.");
    if (!ed_when(0, &start) || !ed_when(1, &end))
        return vui_checkbox_checked(ed.all_day) ? _("The date isn't right.") : _("The date or the time isn't right.");
    if (end < start)
        return _("It ends before it starts.");
    if (repeat && vui_textbox_text(ed.until)[0])
    {
        if (!date_parse(vui_textbox_text(ed.until), &until))
            return _("The date isn't right.");
        until = until * DAY_MIN + DAY_MIN - 1;
        if (until < start)
            return _("It ends before it starts.");
    }
    struct event *e = own_event(ed.uid);
    if (e == NULL)
    {
        if ((e = event_add()) == NULL)
            return _("The events can't be saved.");
        unsigned char random[8] = { 0 };
        getentropy(random, sizeof(random));
        char uid[80];
        snprintf(uid, sizeof(uid), "%lld-%02x%02x%02x%02x@velos", (long long)time(NULL), random[0], random[1], random[2], random[3]);
        if (!set_text(&e->uid, uid) || !set_text(&e->source, EVENTS_OWN) || !set_text(&e->title, ""))
            return event_free(e), nevents--, _("The events can't be saved.");
    }
    for (int i = 0; i < e->nskip; i++) // the days it leaves out stay so at another hour
        e->skip[i] += start % DAY_MIN - e->start % DAY_MIN;
    e->start = start, e->length = end - start;
    e->all_day = vui_checkbox_checked(ed.all_day);
    memset(&e->rule, 0, sizeof(e->rule));
    e->rule.freq = (char)repeats[repeat][0], e->rule.every = repeats[repeat][1], e->rule.until = until;
    set_text(&e->title, vui_textbox_text(ed.title));
    set_text(&e->place, vui_textbox_text(ed.place));
    set_text(&e->note, vui_textbox_text(ed.note));
    int y, m, d;
    day_date(start / DAY_MIN, &y, &m, &d);
    if (ed.uid[0] == '\0') // where it is now
        year = y, month = m - 1, day = d;
    save();
    return NULL;
}

static void on_save(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    const char *wrong = ed_save();
    if (wrong)
    {
        vui_label_set_text(ed.problem, wrong);
        vui_window_fit(ed.win);
    }
    else
        close_event();
}

static void delete_all(void *ctx)
{
    (void)ctx;
    struct event *e = own_event(ed.uid);
    if (e)
    {
        event_free(e);
        memmove(e, e + 1, (size_t)(&events[nevents] - (e + 1)) * sizeof(*e));
        nevents--;
        save();
    }
    close_event();
}

static void on_delete_all(vui_widget *w, void *ctx) { (void)w; delete_all(ctx); }

static void on_delete_one(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    struct event *e = own_event(ed.uid);
    if (e)
        event_skip(e, ed.at), save();
    close_event();
}

static void on_ask_no(vui_widget *w, void *ctx) { (void)w, (void)ctx; vui_quit(ask_win), ask_win = NULL; }

static void on_delete(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    const struct event *e = own_event(ed.uid);
    if (e == NULL || ask_win)
        return;
    if (e->rule.freq == 0)
    {
        vui_confirm(_("Calendar"), _("Delete this event?"), _("Delete"), delete_all, NULL);
        return;
    }
    if ((ask_win = vui_window_new(_("Calendar"), 0, 0)) == NULL)
        return;
    vui_on_close(ask_win, ed_closed, NULL);
    vui_widget *root = vui_root(ask_win);
    vui_box_set(root, 12, 8);
    vui_label(root, _("This event repeats. Delete only this one, or all of them?"));
    vui_widget *row = vui_hbox(root);
    vui_box_set(row, 0, 8);
    vui_button_set_default(vui_button(row, _("Only this one"), on_delete_one, NULL));
    vui_button(row, _("All of them"), on_delete_all, NULL);
    vui_button(row, _("Cancel"), on_ask_no, NULL);
}

struct form_name { vui_widget w; const char *text; }; // all as wide, so what is beside them is in one column

static void name_measure(vui_widget *w, int *pw, int *ph)
{
    int width = vui_text_width(((struct form_name *)w)->text);
    *pw = width > 80 ? width : 80, *ph = VUI_FONT_H;
}

static void name_draw(vui_widget *w)
{
    vui_text_fit(w->win, VUI_NORMAL, w->x, w->y + (w->h - VUI_FONT_H) / 2, ((struct form_name *)w)->text, w->w, vui_palette()->text);
}
static const struct vui_ops name_ops = { name_measure, NULL, name_draw, NULL, NULL };

static vui_widget *ed_row(const char *name) // a line of the form: its name, then what is put in it
{
    vui_widget *row = vui_hbox(vui_root(ed.win));
    vui_box_set(row, 0, 8);
    struct form_name *n = calloc(1, sizeof(*n));
    n->text = name;
    vui_widget_init(&n->w, row, &name_ops);
    return row;
}

static vui_widget *ed_text(const char *name, const char *text)
{
    vui_widget *box = vui_textbox(ed_row(name), 30);
    vui_expand(box);
    vui_name(box, name);
    vui_textbox_set_text(box, text ? text : "");
    return box;
}

static void wrap(char *out, size_t size, const char *s, int width) // new lines between its words, so none is wider
{
    size_t n = 0, line = 0, space = 0; // where the line begins, and its last space
    for (; *s && n + 1 < size; s++)
    {
        out[n++] = *s;
        if (*s == '\n')
            line = n, space = 0;
        else if (*s == ' ')
            space = n;
        else if (vui_text_width_as(VUI_NORMAL, out + line, (int)(n - line)) > width && ((unsigned char)s[1] & 0xC0) != 0x80)
        {
            if (space)
                out[space - 1] = '\n', line = space, space = 0;
            else if (n + 1 < size)
                out[n++] = '\n', line = n; // one long word: an address
        }
    }
    out[n] = '\0';
}

static void on_close_event(vui_widget *w, void *ctx) { (void)w, (void)ctx; close_event(); }

static void event_shown(const struct occurrence *o) // one from elsewhere can only be read
{
    static char text[6000];
    if (ed.win)
        vui_window_close(ed.win);
    memset(&ed, 0, sizeof(ed));
    if ((ed.win = vui_window_new(_("Event"), 0, 0)) == NULL)
        return;
    vui_on_close(ed.win, ed_closed, NULL);
    vui_widget *root = vui_root(ed.win), *l;
    vui_box_set(root, 12, 8);
    wrap(text, 300, event_title(o->event), 340);
    vui_label_look(vui_label(root, text), VUI_STRONG, VUI_COLOUR(text_strong));
    char day[32], when[96];
    short_date(day, sizeof(day), floor_div(o->start, DAY_MIN));
    when_text(when, sizeof(when), o);
    if (strncmp(when, day, strlen(day)) != 0)
        snprintf(text, sizeof(text), "%s, %s", day, when);
    else
        snprintf(text, sizeof(text), "%s", when);
    vui_label(root, text);
    if (o->event->place && o->event->place[0])
        wrap(text, 600, o->event->place, 340), vui_label_look(vui_label(root, text), VUI_NORMAL, VUI_COLOUR(text_secondary));
    if (o->event->note && o->event->note[0])
    {
        wrap(text, sizeof(text), o->event->note, 340);
        int lines = 1;
        for (const char *s = text; (s = strchr(s, '\n')); s++)
            lines++;
        l = lines > 12 ? vui_scroll(root, 12 * (VUI_FONT_H + 2)) : root;
        if (l != root)
            vui_box_set(l, 0, 0);
        vui_label(l, text);
    }
    vui_button_set_default(vui_button(root, _("Close"), on_close_event, NULL));
}

// e: NULL makes a new one that starts at `at`
static void event_window(const struct event *e, long at)
{
    static const char *const names[] = { N_("Never"), N_("Every day"), N_("Every week"), N_("Every two weeks"), N_("Every month"), N_("Every year") };
    const char *choices[COUNT(names)];
    if (ed.win)
        vui_window_close(ed.win);
    if (ask_win)
        vui_window_close(ask_win), ask_win = NULL;
    memset(&ed, 0, sizeof(ed));
    if ((ed.win = vui_window_new(e ? _("Event") : _("New event"), 0, 0)) == NULL)
        return;
    vui_on_close(ed.win, ed_closed, NULL);
    snprintf(ed.uid, sizeof(ed.uid), "%s", e ? e->uid : "");
    ed.at = at;
    ed.length = e ? e->length : 60;
    vui_widget *root = vui_root(ed.win);
    vui_box_set(root, 12, 8);
    ed.title = ed_text(_("Name"), e ? e->title : "");
    ed.all_day = vui_checkbox(root, _("All day"), e && e->all_day, on_all_day, NULL);
    long start = e ? e->start : at;
    for (int i = 0; i < 2; i++)
    {
        vui_widget *row = ed_row(i ? _("Ends") : _("Starts"));
        ed.day[i] = vui_textbox(row, 13);
        ed.time[i] = vui_textbox(row, 6);
        vui_textbox_placeholder(ed.day[i], _("YYYY-MM-DD"), false);
        vui_name(ed.day[i], i ? _("Ends") : _("Starts"));
        vui_name(ed.time[i], _("Time"));
        if (e && e->all_day)
            ed.time[i]->flags |= VUI_HIDDEN;
        ed_show(i, i ? start + ed.length : start);
        vui_textbox_on_change(ed.day[i], on_when, NULL);
        vui_textbox_on_change(ed.time[i], on_when, NULL);
    }
    int repeat = 0;
    for (int i = 0; i < COUNT(names); i++)
    {
        choices[i] = _(names[i]);
        if (e && e->rule.freq == repeats[i][0] && (e->rule.freq == 0 || e->rule.every == repeats[i][1]))
            repeat = i;
    }
    ed.repeat = vui_choice(ed_row(_("Repeats")), choices, COUNT(names), repeat, on_repeat, NULL);
    vui_name(ed.repeat, _("Repeats"));
    ed.until_row = ed_row(_("Until"));
    ed.until = vui_textbox(ed.until_row, 13);
    vui_name(ed.until, _("Until"));
    vui_textbox_placeholder(ed.until, _("for ever"), false);
    if (e && e->rule.until)
    {
        char text[32];
        date_text(text, sizeof(text), e->rule.until / DAY_MIN);
        vui_textbox_set_text(ed.until, text);
    }
    if (repeat == 0)
        ed.until_row->flags |= VUI_HIDDEN;
    ed.place = ed_text(_("Place"), e ? e->place : "");
    ed.note = ed_text(_("Note"), e ? e->note : "");
    ed.problem = vui_label(root, "");
    vui_label_look(ed.problem, VUI_NORMAL, VUI_COLOUR(text_secondary));
    vui_widget *row = vui_hbox(root);
    vui_box_set(row, 0, 8);
    vui_button_set_default(vui_button(row, _("Save"), on_save, NULL));
    if (e)
        vui_button(row, _("Delete"), on_delete, NULL);
    vui_textbox_on_enter(ed.title, on_save, NULL);
    vui_focus(ed.title);
}

static void event_new(vui_widget *w, void *ctx) // the next whole hour today, 9:00 on another day
{
    (void)w, (void)ctx;
    long now = wall_time(time(NULL)), hour = selected() == now / DAY_MIN && now % DAY_MIN < 23 * 60 ? now % DAY_MIN / 60 + 1 : 9;
    event_window(NULL, selected() * DAY_MIN + hour * 60);
}

// ---- the selected day's events ----

#define DAY_W 220
#define DAY_EVENTS 200
static struct occurrence of_day[DAY_EVENTS];
static int nof_day;
struct day_row { vui_widget w; int i; bool hover; };

static void row_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = DAY_W, *ph = 42; }

static void row_draw(vui_widget *w)
{
    const struct day_row *r = (struct day_row *)w;
    const struct vel_theme *p = vui_palette();
    if (r->i >= nof_day)
        return;
    const struct occurrence *o = &of_day[r->i];
    char text[160];
    if (r->hover || vui_has_focus(w))
        vui_fill_round(w->win, w->x, w->y + 1, w->w, w->h - 2, THEME_RADIUS_ITEM, p->hover);
    const char *source = o->event->source;
    vui_fill_round(w->win, w->x + 5, w->y + 7, 3, w->h - 14, 1, strcmp(source, EVENTS_OWN) == 0 ? p->accent : holiday_source(source) ? p->sage : p->sand);
    vui_text_fit(w->win, VUI_STRONG, w->x + 15, w->y + 5, event_title(o->event), w->w - 20, p->text_strong);
    when_text(text, sizeof(text), o);
    if (o->event->place && o->event->place[0])
        snprintf(text + strlen(text), sizeof(text) - strlen(text), ", %s", o->event->place);
    vui_text_fit(w->win, VUI_NORMAL, w->x + 15, w->y + 22, text, w->w - 20, p->text_secondary);
}

static int row_event(vui_widget *w, const struct vui_event *e)
{
    struct day_row *r = (struct day_row *)w;
    if (e->type == VUI_POINTER_MOVE || e->type == VUI_POINTER_LEAVE)
    {
        r->hover = e->type == VUI_POINTER_MOVE;
        vui_invalidate(w);
        return 1;
    }
    if ((e->type == VUI_POINTER_DOWN && e->button == 0) || (e->type == VUI_KEY && (e->key == VUI_KEY_ENTER || e->key == VUI_KEY_SPACE)))
    {
        if (strcmp(of_day[r->i].event->source, EVENTS_OWN) == 0)
            event_window(of_day[r->i].event, of_day[r->i].start);
        else
            event_shown(&of_day[r->i]);
        return 1;
    }
    return 0;
}

static const struct vui_ops day_row_ops = { row_measure, NULL, row_draw, row_event, NULL };

static void width_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = DAY_W + 16, *ph = 0; }
static const struct vui_ops width_ops = { width_measure, NULL, NULL, NULL, NULL }; // as wide on a day without events

static void day_take(const struct occurrence *o, void *ctx) // all-day ones first, then by when they start
{
    (void)ctx;
    int at = nof_day < DAY_EVENTS ? nof_day++ : -1;
    if (at < 0)
        return;
    for (; at > 0 && (of_day[at - 1].event->all_day != o->event->all_day ? o->event->all_day : of_day[at - 1].start > o->start); at--)
        of_day[at] = of_day[at - 1];
    of_day[at] = *o;
}

static void day_show(void)
{
    static const char *const names[] = { N_("Monday"), N_("Tuesday"), N_("Wednesday"), N_("Thursday"), N_("Friday"), N_("Saturday"), N_("Sunday") };
    char text[96], date[32];
    short_date(date, sizeof(date), selected());
    snprintf(text, sizeof(text), "%s %s", _(names[day_weekday(selected())]), date);
    vui_label_set_text(day_title, text);
    nof_day = 0;
    events_between(selected() * DAY_MIN, (selected() + 1) * DAY_MIN, day_take, NULL);
    while (day_list->first)
        vui_destroy(day_list->first);
    for (int i = 0; i < nof_day; i++)
    {
        struct day_row *r = calloc(1, sizeof(*r));
        r->i = i;
        vui_widget_init(&r->w, day_list, &day_row_ops);
        r->w.flags |= VUI_FOCUSABLE;
        when_text(date, sizeof(date), &of_day[i]);
        snprintf(text, sizeof(text), "%.50s, %s", event_title(of_day[i].event), date);
        vui_name(&r->w, text);
    }
    if (nof_day == 0)
        vui_label_look(vui_label(day_list, _("No events")), VUI_NORMAL, VUI_COLOUR(text_muted));
}

// ---- the other calendars' window ----

static struct { vui_window *win; vui_widget *rows, *url, *name, *countries, *status; } cals;
static int country_order[COUNT(countries)]; // by their names here

static void cals_closed(vui_window *w, void *ctx) { (void)ctx; cals.win = NULL; vui_window_close(w); }

static void refresh_start(void)
{
    if (refreshing > 0)
    {
        refresh_again = true;
        return;
    }
    refreshing = fork();
    if (refreshing == 0)
    {
        execl("/bin/calendar", "calendar", "--refresh", (char *)NULL);
        _exit(127);
    }
    if (cals.win)
        vui_label_set_text(cals.status, _("Loading…"));
}

static void refresh_done(void)
{
    int status;
    if (refreshing <= 0 || waitpid(refreshing, &status, WNOHANG) != refreshing)
        return;
    refreshing = 0;
    if (refresh_again)
    {
        refresh_again = false;
        refresh_start();
    }
    else if (cals.win)
        vui_label_set_text(cals.status, status ? _("Some calendars can't be read now.") : "");
}

static void cals_show(vui_window *w, void *ctx);

static void on_link_remove(vui_widget *w, void *ctx)
{
    (void)w;
    char path[512];
    struct link gone = links[(long)ctx];
    memmove(&links[(long)ctx], &links[(long)ctx + 1], (size_t)(--nlinks - (long)ctx) * sizeof(links[0]));
    if (links_save() && link_file(&gone, path, sizeof(path)))
        unlink(path);
    vui_timer(cals.win, 1, false, cals_show, NULL); // not from here: it destroys this button
}

static void cals_show(vui_window *w, void *ctx)
{
    (void)w, (void)ctx;
    while (cals.rows->first)
        vui_destroy(cals.rows->first);
    for (int i = 0; i < nlinks; i++)
    {
        vui_widget *row = vui_hbox(cals.rows), *name = vui_label(row, links[i].name);
        vui_box_set(row, 0, 8);
        vui_expand(name);
        vui_button(row, _("Remove"), on_link_remove, (void *)(long)i);
    }
    vui_window_fit(cals.win);
}

static const char *link_add(const char *typed, const char *name) // what is wrong, or NULL
{
    struct link l = { 0 };
    if (!link_url(typed, l.url, sizeof(l.url)))
        return _("That isn't a link.");
    if (nlinks == LINKS)
        return _("There are too many links.");
    const char *host = strstr(l.url, "://") + 3;
    snprintf(l.name, sizeof(l.name), "%.*s", name[0] ? 63 : (int)strcspn(host, ":/"), name[0] ? name : host);
    snprintf(l.id, sizeof(l.id), "%llx", (unsigned long long)time(NULL) * 32 + (unsigned)nlinks);
    links[nlinks++] = l;
    return links_save() ? NULL : _("The link can't be saved.");
}

static void on_link_add(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    const char *wrong = link_add(vui_textbox_text(cals.url), vui_textbox_text(cals.name));
    if (wrong)
    {
        vui_label_set_text(cals.status, wrong);
        return;
    }
    vui_textbox_set_text(cals.url, "");
    vui_textbox_set_text(cals.name, "");
    cals_show(NULL, NULL);
    refresh_start();
}

static void on_country(vui_widget *w, void *ctx)
{
    (void)ctx;
    int i = vui_list_selected(w);
    if (i < 0)
        return;
    vel_setting_set("holidays", i ? countries[country_order[i - 1]].code : "");
    refresh_start();
}

static void sort_key(char *out, size_t size, const char *s) // letters with an accent at their place in the Czech alphabet, near enough
{
    static const struct { const char *from, *to; } same[] = { { "Č", "C~" }, { "Š", "S~" }, { "Ř", "R~" }, { "Ž", "Z~" }, { "č", "c~" }, { "š", "s~" }, { "ř", "r~" }, { "ž", "z~" },
        { "á", "a" }, { "é", "e" }, { "ě", "e" }, { "í", "i" }, { "ó", "o" }, { "ú", "u" }, { "ů", "u" }, { "ý", "y" }, { "ü", "u" } };
    size_t n = 0;
    while (*s && n + 2 < size)
    {
        size_t i = 0;
        while (i < sizeof(same) / sizeof(same[0]) && strncmp(s, same[i].from, 2) != 0)
            i++;
        if (i < sizeof(same) / sizeof(same[0]))
            n += (size_t)snprintf(out + n, size - n, "%s", same[i].to), s += 2;
        else
            out[n++] = *s++;
    }
    out[n] = '\0';
}

static int by_name(const void *a, const void *b)
{
    char x[64], y[64];
    sort_key(x, sizeof(x), _(countries[*(const int *)a].name));
    sort_key(y, sizeof(y), _(countries[*(const int *)b].name));
    return strcmp(x, y);
}

static void on_calendars(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (cals.win || (cals.win = vui_window_new(_("Calendars"), 0, 0)) == NULL)
        return;
    vui_on_close(cals.win, cals_closed, NULL);
    links_load();
    vui_widget *root = vui_root(cals.win), *row;
    vui_box_set(root, 12, 8);
    vui_label_look(vui_label(root, _("Calendars from the internet")), VUI_STRONG, VUI_COLOUR(text_strong));
    cals.rows = vui_vbox(root);
    vui_box_set(cals.rows, 0, 4);
    cals.url = vui_textbox(root, 46);
    vui_textbox_placeholder(cals.url, "https://… .ics", false);
    vui_name(cals.url, _("Link"));
    row = vui_hbox(root);
    vui_box_set(row, 0, 8);
    cals.name = vui_textbox(row, 20);
    vui_textbox_placeholder(cals.name, _("Name"), false);
    vui_name(cals.name, _("Name"));
    vui_expand(cals.name);
    vui_button(row, _("Add"), on_link_add, NULL);
    vui_textbox_on_enter(cals.url, on_link_add, NULL);
    vui_textbox_on_enter(cals.name, on_link_add, NULL);
    vui_line(root, VUI_COLOUR(separator));
    vui_label_look(vui_label(root, _("Public holidays")), VUI_STRONG, VUI_COLOUR(text_strong));
    char now_code[8];
    vel_setting("holidays", now_code, sizeof(now_code), "");
    cals.countries = vui_list(root, 7, on_country, NULL);
    vui_name(cals.countries, _("Public holidays"));
    vui_list_add(cals.countries, _("None"));
    for (int i = 0; i < COUNT(countries); i++)
        country_order[i] = i;
    qsort(country_order, COUNT(countries), sizeof(country_order[0]), by_name);
    int selected_row = 0;
    for (int i = 0; i < COUNT(countries); i++)
    {
        vui_list_add(cals.countries, _(countries[country_order[i]].name));
        if (strcmp(countries[country_order[i]].code, now_code) == 0)
            selected_row = i + 1;
    }
    vui_list_select(cals.countries, selected_row);
    vui_label_look(vui_label(root, _("Their dates come from nagerholidays.com.")), VUI_NORMAL, VUI_COLOUR(text_secondary));
    cals.status = vui_label(root, refreshing > 0 ? _("Loading…") : "");
    cals_show(NULL, NULL);
    vui_focus(cals.url);
}

static void now(void) // what day it is
{
    int y, m;
    day_date(floor_div(wall_time(time(NULL)), DAY_MIN), &y, &m, &today_d);
    today_y = y, today_m = m - 1;
}

static void tick(vui_window *w, void *ctx) // midnight, and changes from elsewhere
{
    (void)w, (void)ctx;
    refresh_done();
    int was = today_d;
    bool was_selected = year == today_y && month == today_m && day == today_d;
    now();
    if (was != today_d && was_selected)
        year = today_y, month = today_m, day = today_d;
    bool changed = events_changed();
    if (changed)
        events_load();
    if (changed || was != today_d)
        refresh();
}

static int found;
static long found_first, found_last;
static void find(const struct occurrence *o, void *ctx)
{
    (void)ctx;
    if (found++ == 0)
        found_first = o->start;
    found_last = o->start;
}

static long at(int y, int m, int d, int minutes) { return day_number(y, m, d) * DAY_MIN + minutes; }

static int rules_work(void)
{
    static const struct { const char *lines; int n; int first[3], last[3]; } cases[] = { // in 2026
        { "DTSTART:20260105T090000\nDURATION:PT1H\n", 1, { 2026, 1, 5 }, { 2026, 1, 5 } },
        { "DTSTART:20260105T090000\nRRULE:FREQ=DAILY;COUNT=10\n", 10, { 2026, 1, 5 }, { 2026, 1, 14 } },
        { "DTSTART:20200101T090000\nRRULE:FREQ=DAILY\n", 365, { 2026, 1, 1 }, { 2026, 12, 31 } },
        { "DTSTART:20260105T090000\nRRULE:FREQ=WEEKLY;INTERVAL=2;BYDAY=MO,WE;UNTIL=20260204\n", 6, { 2026, 1, 5 }, { 2026, 2, 4 } },
        { "DTSTART:20260131T090000\nRRULE:FREQ=MONTHLY\n", 7, { 2026, 1, 31 }, { 2026, 12, 31 } },
        { "DTSTART:20260101T090000\nRRULE:FREQ=MONTHLY;BYDAY=-1FR\n", 12, { 2026, 1, 30 }, { 2026, 12, 25 } },
        { "DTSTART:20260101T090000\nRRULE:FREQ=MONTHLY;BYDAY=MO,TU,WE,TH,FR;BYSETPOS=-1\n", 12, { 2026, 1, 30 }, { 2026, 12, 31 } },
        { "DTSTART:20240229T090000\nRRULE:FREQ=YEARLY\n", 0, { 0 }, { 0 } },
        { "DTSTART;VALUE=DATE:20101224\nRRULE:FREQ=YEARLY\n", 1, { 2026, 12, 24 }, { 2026, 12, 24 } },
        { "DTSTART:20200101T090000\nRRULE:FREQ=YEARLY;BYMONTH=11;BYDAY=4TH\n", 1, { 2026, 11, 26 }, { 2026, 11, 26 } },
        { "DTSTART:20260105T090000\nRRULE:FREQ=DAILY;COUNT=3\nEXDATE:20260106T090000\n", 2, { 2026, 1, 5 }, { 2026, 1, 7 } },
        { "DTSTART:20260105T090000\nRRULE:FREQ=DAILY;COUNT=3\nSTATUS:CANCELLED\n", 0, { 0 }, { 0 } },
        { "DTSTART:20260105T090000\nBEGIN:VALARM\nDTSTART:20250101T000000\nEND:VALARM\n", 1, { 2026, 1, 5 }, { 2026, 1, 5 } },
    };
    int failed = 0;
    for (int i = 0; i < COUNT(cases); i++)
    {
        char text[512];
        snprintf(text, sizeof(text), "BEGIN:VCALENDAR\nBEGIN:VEVENT\nUID:%d\n%sEND:VEVENT\nEND:VCALENDAR\n", i, cases[i].lines);
        events_clear();
        ics_parse(text, "x.ics");
        found = 0;
        events_between(at(2026, 1, 1, 0), at(2027, 1, 1, 0), find, NULL);
        const int *f = cases[i].first, *l = cases[i].last;
        if (found != cases[i].n || (found && (found_first / DAY_MIN != day_number(f[0], f[1], f[2]) || found_last / DAY_MIN != day_number(l[0], l[1], l[2]))))
            printf("calendar-selftest: rule %d: %d of them\n", i, found), failed++;
    }
    events_clear();
    return failed;
}

static int files_work(void) // folded lines, escapes, UTC, one of a series that moved; then what is saved reads the same
{
    int failed = 0;
    char text[] = "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:a\r\nSUMMARY:One\\, tw\r\n o\\nthree\r\nDTSTART:20260701T100000Z\r\nDTEND:20260701T113000Z\r\nEND:VEVENT\r\n"
                  "BEGIN:VEVENT\r\nUID:b\r\nSUMMARY:Series\r\nDTSTART:20260706T080000\r\nRRULE:FREQ=WEEKLY;COUNT=3\r\nEND:VEVENT\r\n"
                  "BEGIN:VEVENT\r\nUID:b\r\nSUMMARY:Moved\r\nRECURRENCE-ID:20260713T080000\r\nDTSTART:20260714T080000\r\nEND:VEVENT\r\n"
                  "BEGIN:VEVENT\r\nUID:c\r\nSUMMARY:No start\r\nEND:VEVENT\r\nBEGIN:VEVENT\r\nUID:d\r\nDTSTART:20260706T080000\r\n";
    events_clear();
    ics_parse(text, EVENTS_OWN);
    events_settle();
#define FCHECK(c) do { if (!(c)) { printf("calendar-selftest: %s\n", #c); failed++; } } while (0)
    FCHECK(nevents == 3 && strcmp(events[0].title, "One, two\nthree") == 0);
    FCHECK(events[0].start == wall_time(1782900000) && events[0].length == 90); // 10:00 UTC, here
    found = 0;
    events_between(at(2026, 7, 6, 0), at(2026, 7, 31, 0), find, NULL);
    FCHECK(found == 3 && found_last == at(2026, 7, 14, 480));
    while (nevents > 1)
        event_free(&events[--nevents]);
    events[0].rule = (struct rule){ .freq = 'W', .every = 2, .until = at(2026, 9, 1, DAY_MIN - 1) };
    event_skip(&events[0], events[0].start + 14 * DAY_MIN);
    long start = events[0].start;
    FCHECK(events_save(EVENTS_OWN));
    events_load();
    FCHECK(nevents == 1 && strcmp(events[0].title, "One, two\nthree") == 0 && events[0].start == start && events[0].length == 90 && events[0].rule.freq == 'W'
           && events[0].rule.every == 2 && events[0].rule.until == at(2026, 9, 1, DAY_MIN - 1) && events[0].nskip == 1);
    events_clear();
    events_save(EVENTS_OWN); // none for what comes next
    long d, t;
    FCHECK(date_parse("31. 12. 2026", &d) && d == day_number(2026, 12, 31) && date_parse("2026-12-31", &t) && t == d);
    FCHECK(!date_parse("31.2.2026", &d) && !date_parse("2026-12", &d) && !date_parse("", &d) && !date_parse("1.1.2026x", &d));
    FCHECK(time_parse("14:30", &t) && t == 870 && time_parse("9", &t) && t == 540 && !time_parse("24:00", &t) && !time_parse("12:60", &t) && !time_parse("x", &t));
    struct tm tm = { .tm_year = 126, .tm_mon = 6, .tm_mday = 1, .tm_hour = 12, .tm_isdst = -1 };
    time_t noon = mktime(&tm);
    char *zone = getenv("TZ") ? strdup(getenv("TZ")) : NULL;
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1); // the last Sundays: 28 March and 31 October 2027
    tzset();
    FCHECK(wall_time(1806148800) == at(2027, 3, 27, 780) && wall_time(1806235200) == at(2027, 3, 28, 840));
    FCHECK(wall_epoch(at(2027, 3, 28, 840)) == 1806235200 && wall_epoch(at(2027, 10, 31, 780)) - wall_epoch(at(2027, 10, 30, 780)) == 90000);
    zone ? setenv("TZ", zone, 1) : unsetenv("TZ");
    free(zone);
    tzset();
    FCHECK(tm.tm_wday == 3 && tm.tm_hour == 12 && wall_time(noon) == at(2026, 7, 1, 720) && wall_epoch(at(2026, 7, 1, 720)) == noon);
    return failed;
}

static int links_work(void) // zones, holidays, addresses, and a download from a server of its own
{
    int failed = 0;
    char zone[] = "BEGIN:VCALENDAR\nBEGIN:VEVENT\nUID:a\nDTSTART;TZID=\"New York\":20260701T080000\nDTEND;TZID=\"New York\":20260701T090000\nEND:VEVENT\n"
                  "BEGIN:VEVENT\nUID:b\nDTSTART;TZID=New York:20260301T080000\nRRULE:FREQ=MONTHLY;COUNT=12\nEXDATE;TZID=New York:20260401T080000\nEND:VEVENT\n"
                  "BEGIN:VTIMEZONE\nTZID:New York\nBEGIN:DAYLIGHT\nDTSTART:20070311T020000\nTZOFFSETFROM:-0500\nTZOFFSETTO:-0400\nRRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=2SU\nEND:DAYLIGHT\n"
                  "BEGIN:STANDARD\nDTSTART:20071104T020000\nTZOFFSETFROM:-0400\nTZOFFSETTO:-0500\nRRULE:FREQ=YEARLY;BYMONTH=11;BYDAY=1SU\nEND:STANDARD\nEND:VTIMEZONE\nEND:VCALENDAR\n";
    char again[sizeof(zone)];
    strcpy(again, zone);
    events_clear();
    ics_parse(zone, "x.ics");
    FCHECK(nevents == 2 && events[0].start == wall_time(1782907200) && events[0].length == 60); // 12:00 UTC
    found = 0;
    event_between(&events[1], at(2026, 1, 1, 0), at(2028, 1, 1, 0), find, NULL);
    FCHECK(found == 11 && found_first == wall_time(1772370000) && found_last == wall_time(1801486800)); // 13:00 UTC: winter in both
    events_clear();
    FCHECK(holidays_take("[{\"date\":\"2027-01-01\",\"name\":\"New Year's Day\",\"nationalHoliday\":true,\"subdivisionCodes\":null,\"holidayTypes\":[\"Public\"]},"
                         "{\"date\":\"2027-01-02\",\"name\":\"2 January\",\"subdivisionCodes\":[\"GB-SCT\",\"GB-WLS\"],\"holidayTypes\":[\"Bank\",\"Public\"]},"
                         "{\"date\":\"2027-02-30\",\"name\":\"No day\",\"holidayTypes\":[\"Public\"]},{\"date\":\"2027-02-03\",\"name\":\"School\",\"holidayTypes\":[\"School\"]}]", "holidays-GB.ics") == 2);
    FCHECK(nevents == 2 && events[1].all_day && strcmp(events[1].place, "SCT, WLS") == 0 && events[0].start == at(2027, 1, 1, 0));
    FCHECK(holidays_take("{}", "holidays-GB.ics") == -1 && holidays_take("no", "holidays-GB.ics") == -1);
    events_clear();
    char url[64];
    FCHECK(link_url(" webcal://a.b/c.ics ", url, sizeof(url)) && strcmp(url, "https://a.b/c.ics") == 0);
    FCHECK(!link_url("file:///etc/passwd", url, sizeof(url)) && !link_url("https://", url, sizeof(url)) && !link_url("https://a b", url, sizeof(url)) && !link_url("", url, sizeof(url)));

    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t len = sizeof(a);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    FCHECK(bind(s, (struct sockaddr *)&a, len) == 0 && listen(s, 2) == 0 && getsockname(s, (struct sockaddr *)&a, &len) == 0);
    pid_t server = fork();
    if (server == 0)
    {
        alarm(20);
        for (int i = 0; i < 2; i++) // the second time it is no calendar
        {
            char request[1024];
            int c = accept(s, NULL, NULL);
            read(c, request, sizeof(request));
            dprintf(c, "HTTP/1.0 200 OK\r\nContent-Length: %d\r\n\r\n%s", i ? 5 : (int)strlen(again), i ? "hello" : again);
            shutdown(c, SHUT_WR);
            while (read(c, request, sizeof(request)) > 0)
                ;
            close(c);
        }
        _exit(0);
    }
    close(s);
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/a.ics", ntohs(a.sin_port));
    links_load();
    FCHECK(link_add(url, "") == NULL && link_add("nothing", "") != NULL);
    links_load();
    FCHECK(nlinks == 1 && strcmp(links[0].name, "127.0.0.1") == 0 && strcmp(links[0].url, url) == 0);
    FCHECK(refresh_all() == 0);
    events_load();
    FCHECK(nevents == 2);
    FCHECK(refresh_all() == 1); // what was read before stays
    events_load();
    FCHECK(nevents == 2);
    waitpid(server, NULL, 0);
    nlinks = 0, links_save();
    FCHECK(refresh_all() == 0);
    events_load();
    FCHECK(nevents == 0);
    return failed;
}

static int window_works(void)
{

    int failed = 0;
    year = 2026, month = 11, day = 30;
    refresh();
    event_window(NULL, at(2026, 12, 30, 540));
    FCHECK(ed_save() != NULL); // no name
    vui_textbox_set_text(ed.title, "A name");
    vui_textbox_set_text(ed.day[0], "31. 12. 2026");
    vui_textbox_set_text(ed.time[0], "23:30");
    on_when(ed.time[0], NULL);
    long end = 0;
    FCHECK(ed_when(1, &end) && end == at(2027, 1, 1, 30)); // the end moved with it
    vui_update(ed.win);
    FCHECK(vui_cut_off(vui_root(ed.win)) == 0);
    FCHECK(ed_save() == NULL && nevents == 1 && day == 31 && nof_day == 1 && dots[31] == 1);
    event_window(&events[0], events[0].start);
    vui_textbox_set_text(ed.day[1], "2026-12-30");
    FCHECK(ed_save() != NULL); // before it starts
    vui_checkbox_set(ed.all_day, true);
    on_all_day(ed.all_day, NULL);
    FCHECK(ed_save() == NULL && events[0].all_day && events[0].length == DAY_MIN);
    events[0].rule = (struct rule){ .freq = 'D', .every = 1 };
    refresh();
    if (failed || nof_day == 0)
        return failed + 1;
    event_window(of_day[0].event, of_day[0].start);
    on_delete(NULL, NULL);
    vui_update(ask_win);
    FCHECK(vui_cut_off(vui_root(ask_win)) == 0);
    on_delete_one(NULL, NULL);
    FCHECK(nevents == 1 && nof_day == 0); // the next day still has it
    move_days(1), refresh();
    FCHECK(nof_day == 1);
    delete_all(NULL);
    FCHECK(nevents == 0 && nof_day == 0);
    vui_update(win);
    FCHECK(vui_cut_off(vui_root(win)) == 0);
    on_calendars(NULL, NULL);
    vui_update(cals.win);
    FCHECK(vui_cut_off(vui_root(cals.win)) == 0);
    char text[64];
    wrap(text, sizeof(text), "some words and more", vui_text_width("some words") + 2);
    FCHECK(strcmp(text, "some words\nand more") == 0);
    return failed;
}

static int selftest(void)
{

    int failed = 0;
#define CCHECK(c) do { if (!(c)) { printf("calendar-selftest: %s\n", #c); failed++; } } while (0)
    CCHECK(weekday(2026, 11, 14) == 0); // 14 December 2026 is a Monday
    CCHECK(weekday(2000, 0, 1) == 5);   // 1 January 2000 was a Saturday
    setenv("LANG", "en_US.UTF-8", 1);
    CCHECK(column(2026, 11, 13) == 0 && column(2026, 11, 14) == 1); // where the week starts on Sunday
    setenv("LANG", "cs_CZ.UTF-8", 1);
    char number[] = "1.5 GB";
    CCHECK(column(2026, 11, 14) == 0 && strcmp(vui_decimal(number), "1,5 GB") == 0);
    CCHECK(days_in(2024, 1) == 29 && days_in(1900, 1) == 28 && days_in(2000, 1) == 29);
    year = 2026, month = 11, day = 30;
    move_days(7);
    CCHECK(year == 2027 && month == 0 && day == 6);
    year = 2026, month = 0, day = 31;
    move_months(1);
    CCHECK(month == 1 && day == 28);
    move_months(-2);
    CCHECK(year == 2025 && month == 11);
    failed += rules_work() + files_work() + links_work() + window_works();
    printf(failed ? "calendar-selftest: %d failed\n" : "calendar-selftest: ok\n", failed);
    return failed != 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--refresh") == 0)
        return refresh_all();
    now();
    year = today_y, month = today_m, day = today_d;
    win = vui_window_new(_("Calendar"), 0, 0);
    if (win == NULL)
        return 1;
    vui_widget *bar = vui_toolbar(win), *root = vui_root(win);
    vui_tool(bar, _("Previous month"), "left", on_prev, NULL);
    vui_button(bar, _("Today"), on_today, NULL);
    vui_tool(bar, _("Next month"), "right", on_next, NULL);
    title = vui_label(bar, "");
    vui_label_look(title, VUI_HEADING, VUI_COLOUR(text_strong));
    vui_expand(title);
    vui_tool(bar, _("Calendars…"), "calendar", on_calendars, NULL);
    vui_tool(bar, _("New event"), "plus", event_new, NULL);
    vui_widget *both = vui_hbox(root), *side;
    vui_box_set(both, 0, 12);
    vui_expand(both);
    grid = calloc(1, sizeof(vui_widget));
    vui_widget_init(grid, both, &grid_ops);
    side = vui_vbox(both);
    vui_box_set(side, 0, 6);
    vui_widget_init(calloc(1, sizeof(vui_widget)), side, &width_ops);
    day_title = vui_label(side, "");
    vui_label_look(day_title, VUI_STRONG, VUI_COLOUR(text_strong));
    day_list = vui_scroll(side, 7 * CELL_H - 30);
    vui_expand(day_list->parent);
    vui_box_set(day_list, 0, 0);
    events_changed();
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
        return selftest();
    events_load();
    grid->flags |= VUI_FOCUSABLE | VUI_EXPAND;
    refresh();
    vui_focus(grid);
    vui_timer(win, 1000, true, tick, NULL);
    refresh_start();
    return vui_run(win);
}
