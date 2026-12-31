// The panel's part of notifications (v1.1.0): listens for them (notify.h), finds out whose each is and shows banners.
// Included by panel.c only, whose windows[], apps[] and win it uses.
#include <errno.h>
#include <stdint.h>
#include "notify.h"
#include "vui/reader.h"

struct notice {
    char app[64], file[256], prog[64]; // whose: the name shown, its file in apps[] ("": none has it) and its program
    char title[96], text[256], open[512];
    int urgency;
};

static void show_app(const char *prog, int app); // raises its window or starts it
static long long now_ms(void);

// ---- who sent it ----

static void notice_from_system(struct notice *n)
{
    snprintf(n->app, sizeof(n->app), "%s", _("System"));
    n->file[0] = n->prog[0] = '\0';
}

static bool notice_confined(int pid) // its files are closed (velrun); if it can't be told, they are
{
    char path[40], line[160];
    snprintf(path, sizeof(path), "/proc/%d/status", pid);
    FILE *f = fopen(path, "re");
    bool confined = true;
    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
        if (strncmp(line, "Confined:\t", 10) == 0)
            confined = line[10] != '0';
    if (f != NULL)
        fclose(f);
    return confined;
}

static void notice_from(struct notice *n, int pid)
{
    char link[40], exe[PATH_MAX];
    snprintf(link, sizeof(link), "/proc/%d/exe", pid);
    ssize_t len = readlink(link, exe, sizeof(exe) - 1);
    exe[len > 0 ? len : 0] = '\0';
    const char *base = strrchr(exe, '/') ? strrchr(exe, '/') + 1 : exe;
    bool ours = strncmp(exe, "/bin/", 5) == 0 || strncmp(exe, "/usr/", 5) == 0; // not a program of that name from elsewhere
    if (exe[0] == '\0' || (ours && strcmp(base, "wm") == 0))
        return notice_from_system(n);
    snprintf(n->app, sizeof(n->app), "%s", base);
    snprintf(n->prog, sizeof(n->prog), "%s", base);
    n->file[0] = '\0';
    for (int i = 0; i < napps; i++)
    {
        size_t dir = strlen(apps[i].file);
        if (apps[i].file[0] == '/' ? strncmp(exe, apps[i].file, dir) == 0 && exe[dir] == '/' : ours && strcmp(apps[i].prog, base) == 0)
        {
            snprintf(n->app, sizeof(n->app), "%s", _(apps[i].name));
            snprintf(n->file, sizeof(n->file), "%s", apps[i].file);
            snprintf(n->prog, sizeof(n->prog), "%s", apps[i].prog);
            return;
        }
    }
}

// ---- banners: the newest three, in one window at the top right (vui_window_banner) ----

#define BANNERS 3
#define BANNER_MS 6000
#define CARD_W 320
#define CARD_LINES 3 // of the text at most
#define CARD_X 42    // where the words start, after the icon

struct card {
    vui_widget w;
    struct notice n;
    long long until;                        // now_ms; 0: until it is clicked or closed
    bool hover, pressed, on_close, gone; // gone: taken down at the next banner_tick
};
static vui_window *banner;
static int banner_timer;

// how many bytes of s go on its next line: whole words if at least one fits
static int notice_line(const char *s, int width)
{
    int fit = 0;
    for (int i = 0; s[i];)
    {
        int next = i + 1;
        while ((s[next] & 0xC0) == 0x80)
            next++;
        if (s[i] != ' ' && vui_text_width_as(VUI_NORMAL, s, next) > width)
            return fit ? fit : i ? i : next;
        if (s[i] == ' ')
            fit = next;
        i = next;
    }
    return (int)strlen(s);
}

static int notice_lines(const char *s, int width, int most)
{
    int n = 0;
    for (; *s && n < most; n++)
        s += notice_line(s, width);
    return n;
}

static void notice_text(vui_window *w, int x, int y, const char *s, int width, int most, uint32_t colour)
{
    for (int n = 1; *s && n <= most; n++, y += VUI_FONT_H)
    {
        int len = notice_line(s, width);
        if (n == most && s[len]) // more than there is room for: … at the end
            return vui_text_fit(w, VUI_NORMAL, x, y, s, width, colour);
        vui_text_as(w, VUI_NORMAL, x, y, s, len, colour);
        s += len;
    }
}

static void card_measure(vui_widget *w, int *pw, int *ph)
{
    struct card *c = (struct card *)w;
    *pw = CARD_W;
    *ph = 10 + (2 + notice_lines(c->n.text, CARD_W - CARD_X - 12, CARD_LINES)) * VUI_FONT_H + 10;
}

static void card_draw(vui_widget *w)
{
    struct card *c = (struct card *)w;
    const struct vel_theme *p = vui_palette();
    if (c->hover)
        vui_fill_round(w->win, w->x + 4, w->y + 4, w->w - 8, w->h - 8, THEME_RADIUS_ITEM, c->pressed && !c->on_close ? p->tile_pressed : p->hover);
    if (!vui_icon(w->win, c->n.file[0] ? c->n.file : c->n.prog[0] ? "app" : "about", w->x + 12, w->y + 12, 20, p->icon))
        vui_icon(w->win, "app", w->x + 12, w->y + 12, 20, p->icon);
    int x = w->x + CARD_X, width = w->w - CARD_X - 12;
    vui_text_fit(w->win, VUI_SMALL, x, w->y + 10, c->n.app, width - 20, p->text_secondary);
    if (c->hover)
        vui_icon(w->win, "close", w->x + w->w - 24, w->y + 12, 12, c->on_close ? p->text_strong : p->text_secondary);
    vui_text_fit(w->win, VUI_STRONG, x, w->y + 10 + VUI_FONT_H, c->n.title, width, p->text_strong);
    notice_text(w->win, x, w->y + 10 + 2 * VUI_FONT_H, c->n.text, width, CARD_LINES, p->text);
}

static void notice_open(const struct notice *n)
{
    if (n->open[0])
        wm_spawn(n->open);
    else if (n->prog[0])
        show_app(n->prog, n->file[0] ? app_named(n->file) : -1);
}

static void banner_tick(vui_window *w, void *ctx);

static int card_event(vui_widget *w, const struct vui_event *e)
{
    struct card *c = (struct card *)w;
    bool in = e->type != VUI_POINTER_LEAVE && e->x >= w->x && e->x < w->x + w->w && e->y >= w->y && e->y < w->y + w->h;
    if (e->type != VUI_POINTER_DOWN && e->type != VUI_POINTER_UP && e->type != VUI_POINTER_MOVE && e->type != VUI_POINTER_LEAVE)
        return 0;
    if (c->hover && !in && c->until) // it was being read: a little longer
        c->until = now_ms() + BANNER_MS / 2;
    c->hover = in;
    c->on_close = in && e->x >= w->x + w->w - 30 && e->y < w->y + 30;
    if (e->type == VUI_POINTER_DOWN)
        c->pressed = e->button == 0;
    else if (e->type == VUI_POINTER_UP && e->button == 0)
    {
        if (c->pressed && in)
        {
            if (!c->on_close)
                notice_open(&c->n);
            c->gone = true;
            vui_timer(win, 1, false, banner_tick, NULL); // not from here: it destroys this card
        }
        c->pressed = false;
    }
    vui_invalidate(w);
    return 1;
}

static const struct vui_ops card_ops = { card_measure, NULL, card_draw, card_event, NULL };

// shows these, the newest first: the window's content is made again
static void banner_show(const struct card *cards, int n)
{
    if (n == 0)
    {
        if (banner)
            vui_window_close(banner);
        banner = NULL;
        if (banner_timer > 0)
            vui_timer_cancel(win, banner_timer);
        banner_timer = 0;
        return;
    }
    if (banner == NULL)
    {
        banner = vui_window_new("", 0, 0);
        if (banner == NULL)
            return;
        vui_window_banner(banner);
        vui_box_set(vui_root(banner), 0, 0);
        vui_box_colour(vui_root(banner), VUI_COLOUR(menu));
    }
    while (vui_root(banner)->first)
        vui_destroy(vui_root(banner)->first);
    for (int i = 0; i < n; i++)
    {
        if (i > 0)
            vui_line(vui_root(banner), VUI_COLOUR(separator));
        struct card *c = calloc(1, sizeof(*c));
        c->n = cards[i].n;
        c->until = cards[i].until;
        c->hover = cards[i].hover;
        vui_widget_init(&c->w, vui_root(banner), &card_ops);
    }
    vui_window_fit(banner);
    if (banner_timer <= 0)
        banner_timer = vui_timer(win, 250, true, banner_tick, NULL);
}

static int banner_cards(struct card *out) // the ones that stay up
{
    int n = 0;
    for (vui_widget *w = banner ? vui_root(banner)->first : NULL; w && n < BANNERS; w = w->next)
        if (w->ops == &card_ops)
        {
            const struct card *c = (struct card *)w;
            if (!c->gone && (c->until == 0 || c->hover || now_ms() < c->until))
                out[n++] = *c;
        }
    return n;
}

static void banner_tick(vui_window *w, void *ctx)
{
    (void)w, (void)ctx;
    static struct card keep[BANNERS + 1];
    int shown = 0, n = banner_cards(keep);
    for (vui_widget *c = banner ? vui_root(banner)->first : NULL; c; c = c->next)
        shown += c->ops == &card_ops;
    if (n != shown)
        banner_show(keep, n);
}

// ---- what happens to one ----

// the only place that decides it: rules (an app turned off, silent mode) go in here
enum { NOTICE_NOTHING, NOTICE_CENTER, NOTICE_BANNER };
static int notice_goes(const struct notice *n)
{
    (void)n;
    return NOTICE_BANNER;
}

static void notice_add(const struct notice *n)
{
    if (notice_goes(n) != NOTICE_BANNER)
        return;
    static struct card cards[BANNERS + 1];
    int have = banner_cards(cards + 1);
    for (int i = 1; i <= have; i++) // the same again: the old one goes, so a program that repeats itself has one
        if (strcmp(cards[i].n.app, n->app) == 0 && strcmp(cards[i].n.title, n->title) == 0 && strcmp(cards[i].n.text, n->text) == 0)
            memmove(&cards[i], &cards[i + 1], (size_t)(have-- - i) * sizeof(cards[0])), i--;
    if (have == BANNERS) // the oldest that would have gone by itself, else the oldest
    {
        int out = BANNERS;
        while (out > 1 && cards[out].until == 0)
            out--;
        out = cards[out].until == 0 ? BANNERS : out;
        memmove(&cards[out], &cards[out + 1], (size_t)(BANNERS - out) * sizeof(cards[0]));
        have--;
    }
    memset(&cards[0], 0, sizeof(cards[0]));
    cards[0].n = *n;
    cards[0].until = n->urgency == NOTIFY_URGENT ? 0 : now_ms() + BANNER_MS;
    banner_show(cards, have + 1);
    char said[READER_LINE];
    snprintf(said, sizeof(said), "%s: %s. %s", n->app, n->title, n->text);
    reader_send(READER_THEN, said);
}

// one of the panel's own; its texts are translated already
static void notify_system(const char *title, const char *text, int urgency, const char *open)
{
    struct notice n = { .urgency = urgency };
    notice_from_system(&n);
    snprintf(n.title, sizeof(n.title), "%s", title);
    snprintf(n.text, sizeof(n.text), "%s", text);
    snprintf(n.open, sizeof(n.open), "%s", open);
    notice_add(&n);
}

// ---- the socket ----

static struct { int fd; bool confined; struct notice from; } senders[4]; // connected, their message not here yet
static int nsenders;

static void sender_gone(int i)
{
    vui_unwatch_fd(win, senders[i].fd);
    close(senders[i].fd);
    memmove(&senders[i], &senders[i + 1], (size_t)(--nsenders - i) * sizeof(senders[0]));
}

static void notice_clean(char *s) // one line, and no character cut in half at its end
{
    size_t n = strlen(s), start = n;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < ' ' || s[i] == 0x7F)
            s[i] = ' ';
    while (start > 0 && (s[start - 1] & 0xC0) == 0x80)
        start--;
    if (start > 0 && (s[start - 1] & 0xC0) == 0xC0)
    {
        unsigned char lead = (unsigned char)s[start - 1];
        if (n - (start - 1) < (lead >= 0xF0 ? 4u : lead >= 0xE0 ? 3u : 2u))
            s[start - 1] = '\0';
    }
}

static void on_notice(vui_window *w, int fd, void *ctx)
{
    (void)w, (void)ctx;
    int i = 0;
    while (i < nsenders && senders[i].fd != fd)
        i++;
    if (i == nsenders)
        return;
    static struct notify_msg m;
    ssize_t len = recv(fd, &m, sizeof(m), MSG_DONTWAIT);
    if (len < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    m.title[sizeof(m.title) - 1] = m.text[sizeof(m.text) - 1] = m.open[sizeof(m.open) - 1] = '\0';
    notice_clean(m.title);
    notice_clean(m.text);
    struct notice n = senders[i].from;
    bool confined = senders[i].confined;
    if (len == (ssize_t)sizeof(m))
        send(fd, "", 1, MSG_NOSIGNAL | MSG_DONTWAIT);
    sender_gone(i);
    if (len != (ssize_t)sizeof(m) || m.op != NOTIFY_SHOW || m.title[0] == '\0')
        return;
    snprintf(n.title, sizeof(n.title), "%s", n.prog[0] ? m.title : _(m.title)); // wm's come in English
    strcpy(n.text, m.text);
    if (!confined)
        strcpy(n.open, m.open);
    n.urgency = m.urgency == NOTIFY_URGENT ? NOTIFY_URGENT : NOTIFY_NORMAL;
    notice_add(&n);
}

static void on_sender(vui_window *w, int server, void *ctx)
{
    (void)ctx;
    int fd = accept4(server, NULL, NULL, SOCK_CLOEXEC);
    struct ucred who;
    socklen_t len = sizeof(who);
    if (fd < 0)
        return;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &who, &len) < 0 || (who.uid != 0 && who.uid != getuid()))
    {
        close(fd);
        return;
    }
    if (nsenders == COUNT(senders)) // somebody connects and says nothing: the oldest goes
        sender_gone(0);
    senders[nsenders].fd = fd;
    senders[nsenders].confined = notice_confined(who.pid);
    memset(&senders[nsenders].from, 0, sizeof(senders[0].from));
    notice_from(&senders[nsenders].from, who.pid);
    nsenders++;
    if (vui_watch_fd(w, fd, on_notice, NULL) < 0)
        sender_gone(nsenders - 1);
}

static void notices_listen(void)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    strcpy(a.sun_path, notify_path());
    char dir[sizeof(a.sun_path)];
    strcpy(dir, a.sun_path);
    if (strrchr(dir, '/') == NULL)
        return;
    *strrchr(dir, '/') = '\0';
    mkdir(dir, 0700);
    unlink(a.sun_path); // of a panel that crashed
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || chmod(a.sun_path, 0600) < 0 || listen(fd, 16) < 0
        || vui_watch_fd(win, fd, on_sender, NULL) < 0)
    {
        perror("panel: notifications");
        if (fd >= 0)
            close(fd);
    }
}
