// The panel's part of live activities (v1.1.0): what an app is doing now, such as a running timer, in the middle of the
// panel for as long as the app keeps its connection open (notify.h, vel_activity). The panel draws it and counts down
// by itself. A click opens a popup with all of its lines and the other apps' activities, or the app if it asks for that.
// Included by panel.c only, after notices.h, which has the socket.

#define ACTIVITIES 8
#define CHIP_MOST 260 // its width
#define CHIP_ICON 32  // when there is no room for the text

static struct activity { int fd; struct notice from; struct activity_msg m; } activities[ACTIVITIES]; // the newest first
static int nactivities;
static int activity_shown; // the fd of the one in the panel, picked by the person; not there: the newest

static vui_widget *activity_box, *chip; // the panel's middle: the menus, and this
static vui_window *activity_win;        // the popup, while it is open
static long long activity_closed_ms;
static int activity_timer;

static struct activity *activity_now(void)
{
    for (int i = 0; i < nactivities; i++)
        if (activities[i].fd == activity_shown)
            return &activities[i];
    return nactivities ? &activities[0] : NULL;
}

static void activity_value(const struct activity_line *l, char *out, size_t size) // "4:05", "1:02:30", or the line's own
{
    long long left = l->until - (long long)time(NULL);
    if (l->until == 0)
        snprintf(out, size, "%s", l->value);
    else if (left < 3600)
        snprintf(out, size, "%lld:%02lld", left > 0 ? left / 60 : 0, left > 0 ? left % 60 : 0);
    else
        snprintf(out, size, "%lld:%02lld:%02lld", left / 3600, left / 60 % 60, left % 60);
}

static void activity_icon(vui_window *w, const struct notice *from, int x, int y, int size, uint32_t colour)
{
    if (!from->file[0] || !vui_icon(w, from->file, x, y, size, colour))
        vui_icon(w, "app", x, y, size, colour);
}

// ---- in the panel ----

static void chip_words(const struct activity *a, char *value, size_t size, char *more, size_t more_size)
{
    activity_value(&a->m.line[0], value, size);
    more[0] = '\0';
    if (nactivities > 1)
        snprintf(more, more_size, "+%d", nactivities - 1);
}

static void chip_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    const struct activity *a = activity_now();
    char value[64], more[8];
    *pw = *ph = 0;
    if (a == NULL)
        return;
    chip_words(a, value, sizeof(value), more, sizeof(more));
    int v = vui_text_width_as(VUI_STRONG, value, 99), m = vui_text_width_as(VUI_SMALL, more, 99), l = vui_text_width(a->m.line[0].label);
    v = (v + 7) / 8 * 8; // it doesn't jump with each second
    *pw = 9 + 14 + (l ? 7 + l : 0) + (v ? 8 + v : 0) + (m ? 8 + m : 0) + 10;
    *pw = *pw < CHIP_MOST ? *pw : CHIP_MOST;
    *ph = 20;
}

static void chip_draw(vui_widget *w)
{
    const struct activity *a = activity_now();
    if (a == NULL || w->w == 0)
        return;
    const struct vel_theme *p = vui_palette();
    vui_fill_round(w->win, w->x, w->y, w->w, w->h, 10, activity_win ? p->tile_pressed : p->tile);
    bool text = w->w > CHIP_ICON;
    activity_icon(w->win, &a->from, w->x + (text ? 9 : (w->w - 14) / 2), w->y + (w->h - 14) / 2, 14, p->icon);
    if (!text)
        return;
    char value[64], more[8];
    chip_words(a, value, sizeof(value), more, sizeof(more));
    int right = w->x + w->w - 10, y = w->y + (w->h - VUI_FONT_H) / 2, n;
    if ((n = vui_text_width_as(VUI_SMALL, more, 99)) > 0)
        vui_text_as(w->win, VUI_SMALL, right - n, y, more, 99, p->text_secondary), right -= n + 8;
    if ((n = vui_text_width_as(VUI_STRONG, value, 99)) > 0 && right - n > w->x + 30)
        vui_text_as(w->win, VUI_STRONG, right - n, y, value, 99, p->text_strong), right -= n + 8;
    if (right > w->x + 40)
        vui_text_fit(w->win, VUI_NORMAL, w->x + 30, y, a->m.line[0].label, right - w->x - 30, p->text);
}

static void activity_open_app(const struct activity *a)
{
    show_app(a->from.prog, a->from.file[0] ? app_named(a->from.file) : -1);
}

static void activity_popup(void);

static void activity_pick(int step) // the next one, or the one before
{
    struct activity *a = activity_now();
    if (a == NULL)
        return;
    int i = (int)(a - activities);
    activity_shown = activities[(i + step + nactivities) % nactivities].fd;
    vui_changed(chip);
    vui_invalidate(vui_root(win));
}

static int chip_event(vui_widget *w, const struct vui_event *e)
{
    (void)w;
    const struct activity *a = activity_now();
    if (a == NULL)
        return 0;
    if (e->type == VUI_SCROLL && nactivities > 1)
        return activity_pick(e->delta > 0 ? -1 : 1), 1;
    if (e->type != VUI_POINTER_DOWN || e->button != 0)
        return 0;
    if (a->m.opens_app)
        activity_open_app(a);
    else if (now_ms() - activity_closed_ms > 200) // this click closed it
        activity_popup();
    return 1;
}

static const struct vui_ops chip_ops = { chip_measure, NULL, chip_draw, chip_event, NULL };

// the menus at the left; the activity in the middle of the screen, or beside what is in the way, as its icon if need be
static void middle_measure(vui_widget *w, int *pw, int *ph)
{
    int menus = 0;
    for (vui_widget *c = w->first; c; c = c->next)
    {
        vui_measure(c);
        if (c != chip && !(c->flags & VUI_HIDDEN))
            menus += c->pw;
    }
    *pw = menus + (nactivities ? 8 + CHIP_ICON : 0);
    *ph = 20;
}

static void middle_layout(vui_widget *w)
{
    int x = w->x;
    for (vui_widget *c = w->first; c; c = c->next)
        if (c != chip && !(c->flags & VUI_HIDDEN))
            vui_place(c, x, w->y, c->pw, w->h), x += c->pw;
    x += 8;
    int right = w->x + w->w - 8, room = right - x, want = chip->pw;
    if (room < want)
        want = room >= 110 ? room : CHIP_ICON < want ? CHIP_ICON : want;
    if (room < want)
        want = 0;
    int at = (vui_root(w->win)->w - want) / 2;
    at = at + want > right ? right - want : at;
    vui_place(chip, at < x ? x : at, w->y + (w->h - 20) / 2, want, 20);
}

static const struct vui_ops middle_ops = { middle_measure, middle_layout, NULL, NULL, NULL };

static vui_widget *activity_area(vui_widget *bar) // the box for the menus is made in it first
{
    activity_box = calloc(1, sizeof(vui_widget));
    vui_widget_init(activity_box, bar, &middle_ops);
    vui_expand(activity_box);
    return activity_box;
}

static void activity_chip(void)
{
    chip = calloc(1, sizeof(vui_widget));
    vui_widget_init(chip, activity_box, &chip_ops);
}

// ---- the popup ----

#define ACTIVITY_W 280
struct activity_row { vui_widget w; int fd, line; bool hover; }; // line -1: another activity, which a click shows

static struct activity *activity_of(int fd)
{
    for (int i = 0; i < nactivities; i++)
        if (activities[i].fd == fd)
            return &activities[i];
    return NULL;
}

static bool row_bar(const struct activity_line *l) { return l->until > l->from && l->from > 0; }

static void row_measure(vui_widget *w, int *pw, int *ph)
{
    struct activity_row *r = (struct activity_row *)w;
    const struct activity *a = activity_of(r->fd);
    *pw = ACTIVITY_W;
    *ph = r->line < 0 ? 30 : a && row_bar(&a->m.line[r->line]) ? 34 : 24;
}

static void row_draw(vui_widget *w)
{
    struct activity_row *r = (struct activity_row *)w;
    const struct activity *a = activity_of(r->fd);
    if (a == NULL)
        return;
    const struct vel_theme *p = vui_palette();
    const struct activity_line *l = &a->m.line[r->line < 0 ? 0 : r->line];
    char value[64];
    activity_value(l, value, sizeof(value));
    int left = w->x + 12, right = w->x + w->w - 12, y = w->y + (r->line < 0 ? 7 : 4), n = vui_text_width_as(VUI_STRONG, value, 99);
    if (r->line < 0)
    {
        if (r->hover)
            vui_fill_round(w->win, w->x + 4, w->y + 2, w->w - 8, w->h - 4, THEME_RADIUS_ITEM, p->hover);
        activity_icon(w->win, &a->from, left, w->y + 7, 16, p->icon);
        left += 24;
    }
    vui_text_as(w->win, VUI_STRONG, right - n, y, value, 99, p->text_strong);
    vui_text_fit(w->win, VUI_NORMAL, left, y, l->label[0] ? l->label : a->from.app, right - n - 8 - left, p->text);
    if (r->line >= 0 && row_bar(l))
    {
        long long now = time(NULL), all = l->until - l->from, gone = now < l->from ? 0 : now > l->until ? all : now - l->from;
        vui_fill_round(w->win, left, w->y + 25, right - left, 4, 2, p->control_off);
        int done = (int)((right - left) * gone / all);
        if (done >= 4)
            vui_fill_round(w->win, left, w->y + 25, done, 4, 2, p->accent);
    }
}

static void activity_fill(vui_window *w, void *ctx);

static int row_event(vui_widget *w, const struct vui_event *e)
{
    struct activity_row *r = (struct activity_row *)w;
    if (r->line >= 0 || (e->type != VUI_POINTER_MOVE && e->type != VUI_POINTER_LEAVE && e->type != VUI_POINTER_DOWN))
        return 0;
    r->hover = e->type != VUI_POINTER_LEAVE;
    if (e->type == VUI_POINTER_DOWN && e->button == 0)
    {
        activity_shown = r->fd;
        vui_changed(chip);
        vui_invalidate(vui_root(win));
        vui_timer(win, 1, false, activity_fill, NULL); // not from here: it destroys this row
    }
    vui_invalidate(w);
    return 1;
}

static const struct vui_ops row_ops = { row_measure, NULL, row_draw, row_event, NULL };

static void activity_row(int fd, int line)
{
    struct activity_row *r = calloc(1, sizeof(*r));
    r->fd = fd, r->line = line;
    vui_widget_init(&r->w, vui_root(activity_win), &row_ops);
}

static void on_activity_open(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (activity_now())
        activity_open_app(activity_now());
    vui_quit(activity_win);
}

static void activity_gone(vui_widget *w) // the popup's first child: tells when it closes
{
    (void)w;
    activity_win = NULL;
    activity_closed_ms = now_ms();
    vui_invalidate(chip);
}
static const struct vui_ops activity_end_ops = { nothing_measure, NULL, NULL, NULL, activity_gone };

static void activity_fill(vui_window *w, void *ctx)
{
    (void)w, (void)ctx;
    const struct activity *a = activity_now();
    if (activity_win == NULL)
        return;
    if (a == NULL)
    {
        vui_quit(activity_win);
        return;
    }
    vui_widget *root = vui_root(activity_win);
    while (root->first->next)
        vui_destroy(root->first->next);
    vui_gap(root, 6);
    vui_widget *top = vui_hbox(root);
    vui_box_set(top, 0, 8);
    vui_box_colour(top, VUI_COLOUR(menu));
    vui_gap(top, 4);
    vui_widget *name = vui_label(top, a->from.app);
    vui_label_look(name, VUI_STRONG, VUI_COLOUR(text_strong));
    vui_expand(name);
    vui_button(top, _("Open"), on_activity_open, NULL);
    vui_gap(top, 4);
    vui_gap(root, 4);
    for (int i = 0; i < (int)a->m.nlines; i++)
        activity_row(a->fd, i);
    if (nactivities > 1)
    {
        vui_gap(root, 4);
        vui_line(root, VUI_COLOUR(separator));
        vui_gap(root, 2);
        for (int i = 0; i < nactivities; i++)
            if (&activities[i] != a)
                activity_row(activities[i].fd, -1);
    }
    vui_gap(root, nactivities > 1 ? 2 : 6);
    vui_window_fit(activity_win);
}

static void activity_popup(void)
{
    activity_win = vui_popup_under(chip);
    if (activity_win == NULL)
        return;
    vui_box_set(vui_root(activity_win), 0, 0);
    vui_widget_init(calloc(1, sizeof(vui_widget)), vui_root(activity_win), &activity_end_ops);
    activity_fill(NULL, NULL);
    vui_invalidate(chip);
}

// ---- the connections ----

static void activity_tick(vui_window *w, void *ctx) // the countdowns
{
    (void)w, (void)ctx;
    static time_t last;
    if (time(NULL) == last)
        return;
    last = time(NULL);
    vui_changed(chip); // 10:00 is wider than 9:59
    vui_invalidate(chip);
    for (vui_widget *r = activity_win ? vui_root(activity_win)->first : NULL; r; r = r->next)
        if (r->ops == &row_ops)
            vui_invalidate(r);
}

static void activities_changed(void)
{
    vui_changed(chip);
    vui_invalidate(activity_box);
    if (nactivities && activity_timer <= 0)
        activity_timer = vui_timer(win, 200, true, activity_tick, NULL);
    else if (!nactivities && activity_timer > 0)
        vui_timer_cancel(win, activity_timer), activity_timer = 0;
    if (activity_win)
        vui_timer(win, 1, false, activity_fill, NULL);
}

static void activity_end(struct activity *a)
{
    int i = (int)(a - activities);
    if (a->fd >= 0)
        vui_unwatch_fd(win, a->fd), close(a->fd);
    memmove(a, a + 1, (size_t)(--nactivities - i) * sizeof(*a));
    activities_changed();
}

static void activity_take(struct activity *a, const struct activity_msg *m)
{
    a->m = *m;
    a->m.nlines = m->nlines < 1 ? 1 : m->nlines > ACTIVITY_LINES ? ACTIVITY_LINES : m->nlines;
    for (int i = 0; i < ACTIVITY_LINES; i++)
    {
        struct activity_line *l = &a->m.line[i];
        l->label[sizeof(l->label) - 1] = l->value[sizeof(l->value) - 1] = '\0';
        notice_clean(l->label);
        notice_clean(l->value);
    }
    activities_changed();
}

static void on_activity(vui_window *w, int fd, void *ctx) // it says something new, or it is over
{
    (void)w, (void)ctx;
    static struct activity_msg m;
    struct activity *a = activity_of(fd);
    if (a == NULL)
        return;
    ssize_t n = recv(fd, &m, sizeof(m), MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (n == (ssize_t)sizeof(m) && m.op == NOTIFY_ACTIVITY)
        activity_take(a, &m);
    else
        activity_end(a);
}

// a connection whose first message is one: fd is kept (true), unless its app is turned off or there are too many
static bool activity_begin(int fd, const struct notice *from, const struct activity_msg *m)
{
    if (nactivities == ACTIVITIES || !app_allowed("notifications", notice_id(from), -1) || (fd >= 0 && vui_watch_fd(win, fd, on_activity, NULL) < 0))
        return false;
    notifier_seen(notice_id(from), from->app);
    memmove(&activities[1], &activities[0], (size_t)nactivities++ * sizeof(activities[0]));
    activities[0].fd = fd;
    activities[0].from = *from;
    activity_shown = fd; // the newest shows
    activity_take(&activities[0], m);
    return true;
}

// ---- the calendar's (events.h): the panel knows what is on now by itself, so the Calendar needn't run ----

#define CALENDAR_FD -2 // in the place of a connection

static void calendar_line(const struct occurrence *o, void *ctx) // the first to end is the first line
{
    struct activity_msg *m = ctx;
    if (o->event->all_day || o->end <= o->start)
        return;
    struct activity_line l = { .from = wall_epoch(o->start), .until = wall_epoch(o->end) };
    snprintf(l.label, sizeof(l.label), "%s", o->event->title);
    int at = (int)(m->nlines < ACTIVITY_LINES ? m->nlines++ : ACTIVITY_LINES);
    for (; at > 0 && m->line[at - 1].until > l.until; at--)
        if (at < ACTIVITY_LINES)
            m->line[at] = m->line[at - 1];
    if (at < ACTIVITY_LINES)
        m->line[at] = l;
}

static void calendar_refresh(void) // the calendars from elsewhere, once an hour
{
    char path[512], country[8];
    struct stat st;
    vel_setting("holidays", country, sizeof(country), "");
    if (country[0] == '\0' && (session_path(path, sizeof(path), ".config/calendar-links") == NULL || stat(path, &st) < 0 || st.st_size == 0))
        return;
    if (events_folder(path, sizeof(path), EVENTS_STAMP) && (stat(path, &st) < 0 || labs((long)(time(NULL) - st.st_mtime)) >= 3600))
        wm_spawn("calendar --refresh");
}

static void calendar_tick(void) // once a second
{
    static long shown = -1;
    long now = wall_time(time(NULL));
    bool changed = events_changed();
    if (changed)
        events_load();
    if (!changed && now == shown)
        return;
    shown = now;
    calendar_refresh();
    struct activity_msg m = { .op = NOTIFY_ACTIVITY };
    events_between(now, now + 1, calendar_line, &m);
    struct activity *a = activity_of(CALENDAR_FD);
    if (a && m.nlines == 0)
        activity_end(a);
    else if (a && memcmp(&a->m, &m, sizeof(m)) != 0)
        activity_take(a, &m);
    else if (a == NULL && m.nlines)
    {
        struct notice from = { .file = "calendar", .prog = "calendar" };
        snprintf(from.app, sizeof(from.app), "%s", _("Calendar"));
        activity_begin(CALENDAR_FD, &from, &m);
    }
}
