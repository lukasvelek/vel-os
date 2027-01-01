// timer (v1.1.0): counts down, five at once at most. The usual lengths are buttons, others are typed; the last five of those
// are buttons too (`timer-recent` in the settings, seconds with commas between). While one runs the window can't be closed,
// only minimized, and all of them are one live activity in the panel (notify.h). One that is over notifies and rings.
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <velos/vui.h>
#include <velos/wm.h>
#include <velos/settings.h>
#include <velos/theme.h>
#include "notify.h"
#include "sound.h"

#define TIMERS 5
#define RECENT 5
#define LONGEST (100 * 3600 - 1) // 99:59:59
#define RING_S 30                // if nobody stops it

enum { FREE, RUNNING, PAUSED, OVER };
static struct countdown {
    int state;
    char name[48];
    int seconds;            // its whole length
    long long end;          // now_ms when it is over (RUNNING), or when it stops ringing (OVER)
    long long left;         // ms, while PAUSED
    vui_widget *time, *bar; // in its row
} timers[TIMERS]; // the free ones last
static vui_window *win;
static vui_widget *recent_row, *rows, *length_box, *name_box, *note;
static int activity = -1, ticking;
static pid_t bell;
static const int usual[] = { 1, 5, 10, 15, 30, 60, 90 }; // minutes

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static int count(int state) // -1: all but the free ones
{
    int n = 0;
    for (int i = 0; i < TIMERS; i++)
        n += state < 0 ? timers[i].state != FREE : timers[i].state == state;
    return n;
}

static long long left_ms(const struct countdown *t)
{
    long long left = t->state == RUNNING ? t->end - now_ms() : t->state == PAUSED ? t->left : 0;
    return left > 0 ? left : 0;
}

// ---- lengths ----

// "12" (minutes), "1:30" or "1:02:03" in seconds, or -1
static int parse_length(const char *s)
{
    int part[3], n = 0;
    while (*s == ' ')
        s++;
    for (;;)
    {
        char *end;
        if (*s < '0' || *s > '9' || n == 3)
            return -1;
        long v = strtol(s, &end, 10);
        if (v > 9999 || (n > 0 && v > 59))
            return -1;
        part[n++] = (int)v;
        s = end;
        while (*s == ' ')
            s++;
        if (*s == '\0')
            break;
        if (*s++ != ':')
            return -1;
    }
    int seconds = n == 1 ? part[0] * 60 : n == 2 ? part[0] * 60 + part[1] : part[0] * 3600 + part[1] * 60 + part[2];
    return seconds >= 1 && seconds <= LONGEST ? seconds : -1;
}

static void clock_text(char *out, size_t size, int s)
{
    if (s < 3600)
        snprintf(out, size, "%d:%02d", s / 60, s % 60);
    else
        snprintf(out, size, "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
}

static void length_text(char *out, size_t size, int s) // "15 min", "1:30"
{
    if (s % 60 == 0)
        snprintf(out, size, _("%d min"), s / 60);
    else
        clock_text(out, size, s);
}

static int recent_read(int *out)
{
    char v[128];
    int n = 0;
    vel_setting("timer-recent", v, sizeof(v), "");
    for (char *s = v, *end; n < RECENT; s = end + 1)
    {
        long l = strtol(s, &end, 10);
        if (end == s)
            break;
        if (l > 0 && l <= LONGEST)
            out[n++] = (int)l;
        if (*end != ',')
            break;
    }
    return n;
}

static void recent_add(int seconds) // first; one of the usual ones has its button already
{
    int old[RECENT], n = recent_read(old), kept = 1;
    for (size_t i = 0; i < sizeof(usual) / sizeof(usual[0]); i++)
        if (usual[i] * 60 == seconds)
            return;
    char v[128];
    snprintf(v, sizeof(v), "%d", seconds);
    for (int i = 0; i < n && kept < RECENT; i++)
        if (old[i] != seconds)
            snprintf(v + strlen(v), sizeof(v) - strlen(v), ",%d", old[i]), kept++;
    vel_setting_set("timer-recent", v);
}

// ---- the sound: a child of ours plays it until it is killed ----

static void ring_stop(void)
{
    if (bell > 0)
    {
        kill(bell, SIGKILL);
        waitpid(bell, NULL, 0);
    }
    bell = 0;
}

static void ring(void)
{
    ring_stop();
    bell = fork();
    if (bell != 0)
        return;
    for (int i = 3; i < 256; i++) // the window and the activity are not its own: they would stay for as long as it rings
        close(i);
    int fd = sound_connect();
    if (fd < 0)
        _exit(1);
    static int16_t second[8000 * 2]; // two notes that fade, then nothing, every second
    for (int i = 0; i < 8000; i++)
    {
        int at = i % 1600;
        double hz = i < 1600 ? 880 : i < 3200 ? 1174.66 : 0, fade = exp(-at / 500.0) * (at < 40 ? at / 40.0 : 1);
        second[2 * i] = second[2 * i + 1] = (int16_t)(9000 * fade * sin(2 * M_PI * hz * at / 8000));
    }
    sound_control(fd, SOUND_RATE, 8000);
    uint32_t head[2] = { SOUND_PCM, sizeof(second) };
    for (int s = 0; s < RING_S; s++) // soundd takes it as fast as it plays
        if (write(fd, head, sizeof(head)) != sizeof(head) || write(fd, second, sizeof(second)) != sizeof(second))
            break;
    _exit(0);
}

// ---- the panel ----

static void show_activity(void)
{
    static struct activity_msg sent;
    struct activity_msg m = { 0 };
    long long now = now_ms(), clock = 0;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    clock = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
    struct countdown *order[TIMERS];
    int n = 0;
    for (int i = 0; i < TIMERS; i++) // the running ones, the first to end first, then the paused ones
        if (timers[i].state == RUNNING || timers[i].state == PAUSED)
        {
            int at = n++;
            while (at > 0 && (order[at - 1]->state > timers[i].state || (order[at - 1]->state == timers[i].state && left_ms(order[at - 1]) > left_ms(&timers[i]))))
                order[at] = order[at - 1], at--;
            order[at] = &timers[i];
        }
    if (n == 0)
    {
        if (activity >= 0)
            close(activity);
        activity = -1;
        return;
    }
    for (int i = 0; i < n; i++)
    {
        struct activity_line *l = &m.line[i];
        snprintf(l->label, sizeof(l->label), "%s", order[i]->name);
        if (order[i]->state == PAUSED)
            clock_text(l->value, sizeof(l->value), (int)((order[i]->left + 999) / 1000));
        else
        {
            l->until = (clock + order[i]->end - now + 500) / 1000;
            l->from = l->until - order[i]->seconds;
        }
    }
    m.nlines = (uint32_t)n;
    m.op = NOTIFY_ACTIVITY;
    bool same = activity >= 0 && sent.nlines == m.nlines;
    for (int i = 0; i < n && same; i++) // a second to and fro is only how the two clocks round; more: somebody set the clock
        same = strcmp(sent.line[i].label, m.line[i].label) == 0 && strcmp(sent.line[i].value, m.line[i].value) == 0 && llabs(sent.line[i].until - m.line[i].until) <= 1;
    if (same)
        return;
    activity = vel_activity(activity, &m);
    sent = m;
}

// ---- the window ----

static void bar_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = 160, *ph = 4; }

static void bar_draw(vui_widget *w)
{
    const struct vel_theme *p = vui_palette();
    vui_fill_round(w->win, w->x, w->y, w->w, w->h, 2, p->control_off);
    for (int i = 0; i < TIMERS; i++)
        if (timers[i].state != FREE && timers[i].bar == w)
        {
            int done = (int)(w->w - w->w * left_ms(&timers[i]) / (timers[i].seconds * 1000LL));
            if (done >= 4)
                vui_fill_round(w->win, w->x, w->y, done, w->h, 2, timers[i].state == PAUSED ? p->text_muted : p->accent);
        }
}
static const struct vui_ops bar_ops = { bar_measure, NULL, bar_draw, NULL, NULL };

static void show(vui_window *w, void *ctx);
static void changed(void) // the rows are made again, but not from one of their buttons
{
    vui_timer(win, 1, false, show, NULL);
}

static void free_timer(int i)
{
    bool rang = timers[i].state == OVER;
    memmove(&timers[i], &timers[i + 1], (size_t)(TIMERS - 1 - i) * sizeof(timers[0]));
    memset(&timers[TIMERS - 1], 0, sizeof(timers[0]));
    if (rang && count(OVER) == 0)
        ring_stop();
}

static void on_pause(vui_widget *w, void *ctx)
{
    (void)w;
    struct countdown *t = &timers[(long)ctx];
    if (t->state == RUNNING)
        t->left = left_ms(t), t->state = PAUSED;
    else if (t->state == PAUSED)
        t->end = now_ms() + t->left, t->state = RUNNING;
    changed();
}

static void on_stop(vui_widget *w, void *ctx)
{
    (void)w;
    free_timer((int)(long)ctx);
    changed();
}

static void time_text(const struct countdown *t, char *out, size_t size)
{
    if (t->state == OVER)
        snprintf(out, size, "%s", _("Time's up"));
    else
        clock_text(out, size, (int)((left_ms(t) + 999) / 1000));
}

static void tick(vui_window *w, void *ctx)
{
    (void)w, (void)ctx;
    bool again = false;
    for (int i = 0; i < TIMERS; i++)
    {
        struct countdown *t = &timers[i];
        if (t->state == RUNNING && now_ms() >= t->end)
        {
            t->state = OVER;
            t->end = now_ms() + RING_S * 1000;
            int fd = notify_send(_("Time's up"), t->name, NOTIFY_URGENT, NULL);
            if (fd >= 0)
                close(fd);
            ring();
            again = true;
        }
        else if (t->state == OVER && now_ms() >= t->end)
            free_timer(i--), again = true;
    }
    if (again)
        return show(NULL, NULL);
    for (int i = 0; i < TIMERS; i++)
        if (timers[i].state == RUNNING && timers[i].time)
        {
            char text[24];
            time_text(&timers[i], text, sizeof(text));
            vui_label_set_text(timers[i].time, text);
            vui_invalidate(timers[i].bar);
        }
    show_activity(); // the clock may have been set, or the panel have started again
}

static void on_usual(vui_widget *w, void *ctx);

static void length_button(vui_widget *row, int seconds)
{
    char text[24];
    length_text(text, sizeof(text), seconds);
    vui_button(row, text, on_usual, (void *)(long)seconds);
}

static void show(vui_window *w, void *ctx)
{
    (void)w, (void)ctx;
    while (recent_row->first)
        vui_destroy(recent_row->first);
    int recent[RECENT], n = recent_read(recent);
    if (n > 0)
        vui_label_look(vui_label(recent_row, _("Last used")), VUI_NORMAL, VUI_COLOUR(text_secondary));
    for (int i = 0; i < n; i++)
        length_button(recent_row, recent[i]);
    while (rows->first)
        vui_destroy(rows->first);
    for (int i = 0; i < TIMERS && timers[i].state != FREE; i++)
    {
        struct countdown *t = &timers[i];
        char text[24];
        vui_line(rows, VUI_COLOUR(row_line));
        vui_widget *row = vui_hbox(rows), *middle = vui_vbox(row), *top = vui_hbox(middle);
        vui_box_set(row, 4, 8);
        vui_box_set(middle, 0, 4);
        vui_box_set(top, 0, 8);
        vui_expand(middle);
        vui_expand(vui_label(top, t->name));
        time_text(t, text, sizeof(text));
        t->time = vui_label(top, text);
        vui_label_look(t->time, VUI_HEADING, t->state == PAUSED ? VUI_COLOUR(text_muted) : VUI_COLOUR(text_strong));
        t->bar = calloc(1, sizeof(vui_widget));
        vui_widget_init(t->bar, middle, &bar_ops);
        if (t->state != OVER)
            vui_tool(row, t->state == PAUSED ? _("Resume") : _("Pause"), t->state == PAUSED ? "play" : "pause", on_pause, (void *)(long)i);
        vui_tool(row, t->state == OVER ? _("OK") : _("Stop"), t->state == OVER ? "check" : "stop", on_stop, (void *)(long)i);
    }
    vui_label_set_text(note, count(-1) == TIMERS ? _("Five timers at once are the most.") : "");
    if (count(RUNNING) + count(OVER) > 0 && ticking <= 0)
        ticking = vui_timer(win, 200, true, tick, NULL);
    else if (count(RUNNING) + count(OVER) == 0 && ticking > 0)
        vui_timer_cancel(win, ticking), ticking = 0;
    show_activity();
    vui_window_fit(win);
}

static bool start(int seconds, const char *name)
{
    int i = count(-1);
    if (i == TIMERS)
        return false;
    struct countdown *t = &timers[i];
    memset(t, 0, sizeof(*t));
    t->state = RUNNING;
    t->seconds = seconds;
    t->end = now_ms() + seconds * 1000LL;
    if (name[0])
        snprintf(t->name, sizeof(t->name), "%s", name);
    else
        length_text(t->name, sizeof(t->name), seconds);
    recent_add(seconds);
    changed();
    return true;
}

static void on_usual(vui_widget *w, void *ctx)
{
    (void)w;
    if (start((int)(long)ctx, vui_textbox_text(name_box)))
        vui_textbox_set_text(name_box, "");
}

static void on_start(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    int seconds = parse_length(vui_textbox_text(length_box));
    if (seconds < 0)
    {
        vui_label_set_text(note, _("Type minutes, or 1:30 for a minute and a half."));
        vui_focus(length_box);
        return;
    }
    if (start(seconds, vui_textbox_text(name_box)))
    {
        vui_textbox_set_text(length_box, "");
        vui_textbox_set_text(name_box, "");
        vui_focus(length_box); // for the next one
    }
}

static void leave(void *ctx)
{
    (void)ctx;
    ring_stop();
    vui_quit(win);
}

static void on_close(vui_window *w, void *ctx) // not while one runs: it would never ring
{
    (void)ctx;
    static vui_window *asked;
    if (count(RUNNING) + count(PAUSED) == 0)
        leave(NULL);
    else if (!vui_logging_out())
        vui_window_minimize(w);
    else if (vui_modal_window() == NULL || vui_modal_window() != asked)
        asked = vui_confirm(_("Timer"), _("Timers are running. Stop them?"), _("Stop"), leave, NULL);
}

// ---- timer --selftest ----

static int selftest(void)
{
    static const struct { const char *text; int seconds; } lengths[] = { { "12", 720 }, { "1:30", 90 }, { " 1:02:03 ", 3723 }, { "0", -1 }, { "0:01", 1 }, { "", -1 },
        { "1:60", -1 }, { "a", -1 }, { "1:", -1 }, { "1:2:3:4", -1 }, { "-5", -1 }, { "99:59:59", LONGEST }, { "100:00:00", -1 }, { "90", 5400 } };
    bool ok = true;
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++)
        if (parse_length(lengths[i].text) != lengths[i].seconds)
            printf("timer-selftest: '%s' is %d\n", lengths[i].text, parse_length(lengths[i].text)), ok = false;
    static const int typed[] = { 90, 300, 125, 90, 61, 62, 63, 64 }; // 300 is one of the usual ones
    for (size_t i = 0; i < sizeof(typed) / sizeof(typed[0]); i++)
        recent_add(typed[i]);
    int recent[RECENT], n = recent_read(recent);
    if (n != 5 || recent[0] != 64 || recent[3] != 61 || recent[4] != 90)
        printf("timer-selftest: %d last used, %d ... %d\n", n, recent[0], recent[4]), ok = false;
    for (int i = 1; i <= TIMERS; i++)
        ok = start(i * 60, i == 1 ? "A name that is quite long for a row" : "") && ok;
    if (start(60, "") || count(RUNNING) != TIMERS)
        printf("timer-selftest: %d run at once\n", count(RUNNING)), ok = false;
    show(NULL, NULL);
    vui_update(win);
    int cut = vui_cut_off(vui_root(win));
    if (cut)
        printf("timer-selftest: %d texts cut off\n", cut), ok = false;
    timers[1].end = now_ms() + 90500; // paused, it stays
    on_pause(NULL, (void *)1L);
    char text[24];
    usleep(20000);
    time_text(&timers[1], text, sizeof(text));
    if (strcmp(text, "1:31") != 0 || timers[1].state != PAUSED)
        printf("timer-selftest: paused at %s\n", text), ok = false;
    on_pause(NULL, (void *)1L);
    timers[0].end = now_ms(); // over: it rings until it is stopped
    tick(NULL, NULL);
    if (timers[0].state != OVER || bell <= 0)
        printf("timer-selftest: one that is over does not ring\n"), ok = false;
    on_stop(NULL, (void *)0L);
    if (bell != 0 || count(-1) != TIMERS - 1 || timers[0].seconds != 120)
        printf("timer-selftest: %d are left after a stop\n", count(-1)), ok = false;
    struct wm_event e = { .type = WM_CLOSE }; // the close box, then a log out
    vui_handle_event(win, &e);
    bool asked = vui_modal_window() != NULL;
    e.a = 1;
    vui_handle_event(win, &e);
    if (asked || vui_modal_window() == NULL)
        printf("timer-selftest: closing %s\n", asked ? "asks" : "at a log out does not ask"), ok = false;
    printf(ok ? "timer-selftest: ok\n" : "timer-selftest: FAILED\n");
    return !ok;
}

int main(int argc, char **argv)
{
    win = vui_window_new(_("Timer"), 0, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    vui_box_set(root, 12, 8);
    vui_widget *row = vui_hbox(root);
    vui_box_set(row, 0, 6);
    for (size_t i = 0; i < sizeof(usual) / sizeof(usual[0]); i++)
        length_button(row, usual[i] * 60);
    recent_row = vui_hbox(root);
    vui_box_set(recent_row, 0, 6);
    row = vui_hbox(root);
    vui_box_set(row, 0, 6);
    length_box = vui_textbox(row, 8);
    vui_textbox_placeholder(length_box, "1:30", false);
    vui_name(length_box, _("Length"));
    name_box = vui_textbox(row, 20);
    vui_textbox_placeholder(name_box, _("Name"), false);
    vui_name(name_box, _("Name"));
    vui_expand(name_box);
    vui_button_set_default(vui_button(row, _("Start"), on_start, NULL));
    vui_textbox_on_enter(length_box, on_start, NULL);
    vui_textbox_on_enter(name_box, on_start, NULL);
    note = vui_label(root, "");
    vui_label_look(note, VUI_NORMAL, VUI_COLOUR(text_secondary));
    rows = vui_vbox(root);
    vui_box_set(rows, 0, 4);
    vui_on_close(win, on_close, NULL);
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
        return selftest();
    show(NULL, NULL);
    vui_focus(length_box);
    int status = vui_run(win) < 0;
    ring_stop();
    return status;
}
