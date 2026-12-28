// term (M27): a terminal emulator for wm. Flanterm, the library the kernel console uses (vendored in
// kernel/lib/flanterm), draws into a pixel buffer that a libvui widget shows in the window; a
// program (the user's shell, or the one on the command line) runs on a pty. The keys the widget
// gets are written to the pty's master as the bytes a terminal sends; what the program writes is
// given to Flanterm.
//   wm term                    a shell in a window
//   wm term prog args          that program instead; the window closes when it ends
// M37f: tabs (Ctrl+Shift+T a new one, Ctrl+Shift+W ends the one shown; the window closes when every tab's program has
// ended), profiles (the View menu: the colours, kept as term-profile in the settings) and find (Ctrl+Shift+F: counts
// the matches in what the tab's program wrote and shows the last line with one). term --selftest checks them.
// A click with Ctrl on a place as compilers name it (main.swift:12:5) opens the editor there.
// shortcut: an ended tab stays in the row (libvui's tabs cannot be removed), and find searches the raw output, escape
// sequences included, without highlighting on the screen
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <velos/settings.h>
#include <velos/theme.h>
#include <velos/vui.h>
#include <velos/wm.h>
#include "flanterm.h"
#define FLANTERM_IN_FLANTERM // M39a: the wide-character overlay hooks flanterm's callbacks and reads its grid
#include "flanterm_private.h"
#include "flanterm_backends/fb.h"
#include "flanterm_backends/fb_private.h"

#define COLS 80 // the first size
#define ROWS 24
#define CELL_W 9 // the font's 8 pixels and the one between that new_screen asks Flanterm for
#define CELL_H 16
#define HISTORY 65536

struct term {
    vui_widget base;
    struct flanterm_context *ft;
    uint32_t *px;    // what Flanterm draws, cols * CELL_W by rows * CELL_H
    uint32_t *shown; // as it was when last invalidated, in the same block
    int cols, rows;
    int master;      // the pty's
    // shortcut: a resize starts a new Flanterm screen and plays the last 64 KiB the program wrote into
    // it again (Flanterm cannot change size); the text reflows, but it is not a real scrollback
    char *history;
    size_t hlen;
    struct speech { int state; char number[8]; bool full; } speech; // M64: where the output is, for the screen reader
    int pid;
    bool ended;
    uint32_t bg, fg; // Flanterm's
    // M39a: Flanterm's font has 256 glyphs; a character beyond them it lays out (wide ones over two cells) as a
    // placeholder. Its code point is kept here, by cell, and drawn over the placeholder with libvui's fonts.
    uint32_t *wide;
    void (*putchar_orig)(struct flanterm_context *, uint8_t);
    void (*scroll_orig)(struct flanterm_context *, size_t);
    void (*revscroll_orig)(struct flanterm_context *, size_t);
    void (*clear_orig)(struct flanterm_context *, bool);
    void (*move_orig)(struct flanterm_context *, size_t, size_t, size_t, size_t);
};

// M64: what of the output is words, for the screen reader: escape sequences go, a line's end is a space's worth of pause.
// The echo of what is typed comes this way too. s keeps an escape sequence that the next piece ends.
// shortcut: quiet while a program has the whole screen (vim, less); reading the line the cursor is on when somebody needs it
static size_t spoken(struct speech *s, const char *buf, size_t n, char *out, size_t size)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++)
    {
        unsigned char c = (unsigned char)buf[i];
        size_t have = strlen(s->number);
        if (s->state == 0 && c == 27)
            s->state = 1, s->number[0] = '\0';
        else if (s->state == 1)
            s->state = c == '[' ? 2 : c == ']' ? 3 : c == '(' || c == ')' ? 4 : 0;
        else if (s->state == 2 && c >= 0x40 && c < 0x7F) // the end of ESC [ ... : ?1049h and l are the whole screen
        {
            if ((c == 'h' || c == 'l') && (strcmp(s->number, "?1049") == 0 || strcmp(s->number, "?47") == 0 || strcmp(s->number, "?1047") == 0))
                s->full = c == 'h';
            s->state = 0;
        }
        else if (s->state == 2 && have + 1 < sizeof(s->number))
            s->number[have] = (char)c, s->number[have + 1] = '\0';
        else if (s->state == 3 && (c == 7 || c == 27)) // a title: up to BEL or ESC backslash
            s->state = c == 27 ? 4 : 0;
        else if (s->state == 4)
            s->state = 0;
        else if (s->state == 0 && !s->full && o + 2 < size)
        {
            if (c >= ' ' && c != 127)
                out[o++] = (char)c;
            else if (c == '\n' && o > 0 && out[o - 1] != '\n')
                out[o++] = '\n';
        }
    }
    out[o] = '\0';
    return o;
}

static struct term *term_of(struct flanterm_context *ft);

// the code points move with the cells: the hooks Flanterm calls are wrapped
static void wide_scroll(struct term *t, int count) // count > 0: up, inside the scroll region
{
    struct flanterm_context *c = t->ft;
    int top = (int)c->scroll_top_margin, bottom = (int)c->scroll_bottom_margin;
    for (int k = 0; k < (count > 0 ? count : -count); k++)
    {
        if (count > 0)
            memmove(&t->wide[top * t->cols], &t->wide[(top + 1) * t->cols], (size_t)(bottom - top - 1) * t->cols * 4),
            memset(&t->wide[(bottom - 1) * t->cols], 0, (size_t)t->cols * 4);
        else
            memmove(&t->wide[(top + 1) * t->cols], &t->wide[top * t->cols], (size_t)(bottom - top - 1) * t->cols * 4),
            memset(&t->wide[top * t->cols], 0, (size_t)t->cols * 4);
    }
}

static void hook_putchar(struct flanterm_context *c, uint8_t ch)
{
    struct term *t = term_of(c);
    size_t x, y, x2, y2;
    c->get_cursor_pos(c, &x, &y);
    t->putchar_orig(c, ch);
    c->get_cursor_pos(c, &x2, &y2);
    if (x >= (size_t)t->cols && y2 == y && c->wrap_enabled && c->scroll_enabled) // it wrapped at the bottom: a scroll
        wide_scroll(t, 1);
    if (x2 >= 1 && x2 - 1 < (size_t)t->cols && y2 < (size_t)t->rows)
        t->wide[y2 * t->cols + x2 - 1] = ch == 0xfe && c->code_point >= 0x80 && c->unicode_remaining == 0 ? (uint32_t)c->code_point : 0;
}

static void hook_scroll(struct flanterm_context *c, size_t n) { struct term *t = term_of(c); t->scroll_orig(c, n); wide_scroll(t, (int)n); }
static void hook_revscroll(struct flanterm_context *c, size_t n) { struct term *t = term_of(c); t->revscroll_orig(c, n); wide_scroll(t, -(int)n); }

static void hook_clear(struct flanterm_context *c, bool move)
{
    struct term *t = term_of(c);
    t->clear_orig(c, move);
    memset(t->wide, 0, (size_t)t->cols * t->rows * 4);
}

static void hook_move(struct flanterm_context *c, size_t nx, size_t ny, size_t ox, size_t oy)
{
    struct term *t = term_of(c);
    t->move_orig(c, nx, ny, ox, oy);
    if (nx < (size_t)t->cols && ny < (size_t)t->rows && ox < (size_t)t->cols && oy < (size_t)t->rows)
        t->wide[ny * t->cols + nx] = t->wide[oy * t->cols + ox];
}

#define MAX_TERMS 8
static struct term *terms[MAX_TERMS + 1];
static int nterms, alive;
static struct term *term_of(struct flanterm_context *ft)
{
    for (int i = 0; i < nterms; i++)
        if (terms[i]->ft == ft)
            return terms[i];
    return terms[nterms]; // the tab being opened, not counted yet
}
static vui_widget *tabs, *find_bar, *find_box, *find_result;
static vui_window *win;
static char **program; // what a new tab runs

// the profiles: a name and the background and text colours (Default: the theme's, UI.md's CONTENT_DARK and TEXT)
static const struct { const char *name; uint32_t bg, fg; } profiles[] = {
    { N_("Default"), 0, 0 }, { "Light", 0xF7F8FA, 0x1B1F24 }, { "Green", 0x000000, 0x40FF40 }, { "Contrast", 0x000000, 0xFFFFFF } };
static int profile;

static void free_with_size(void *p, size_t size)
{
    (void)size;
    free(p);
}

// a screen of cols x rows cells; false if out of memory
static bool new_screen(struct term *t, int cols, int rows)
{
    uint32_t *px = calloc((size_t)cols * CELL_W * rows * CELL_H, 2 * 4); // and `shown`
    uint32_t bg = profile ? profiles[profile].bg : vui_palette()->content_dark, fg = profile ? profiles[profile].fg : vui_palette()->text;
    struct flanterm_context *ft = px ? flanterm_fb_init(malloc, free_with_size, px, cols * CELL_W, rows * CELL_H, cols * CELL_W * 4,
                                     8, 16, 8, 8, 8, 0, NULL, NULL, NULL, &bg, &fg, &bg, &fg, NULL, 0, 0, 1, 1, 1, 0, FLANTERM_FB_ROTATE_0, false) : NULL;
    if (ft == NULL)
    {
        free(px);
        return false;
    }
    uint32_t *wide = calloc((size_t)cols * rows, 4);
    if (wide == NULL)
    {
        flanterm_deinit(ft, free_with_size);
        free(px);
        return false;
    }
    if (t->ft)
    {
        flanterm_deinit(t->ft, free_with_size);
        free(t->px);
    }
    free(t->wide);
    t->ft = ft;
    t->bg = bg;
    t->fg = fg;
    t->px = px;
    t->shown = px + (size_t)cols * CELL_W * rows * CELL_H;
    t->wide = wide;
    t->cols = cols;
    t->rows = rows;
    t->putchar_orig = ft->raw_putchar, ft->raw_putchar = hook_putchar;
    t->scroll_orig = ft->scroll, ft->scroll = hook_scroll;
    t->revscroll_orig = ft->revscroll, ft->revscroll = hook_revscroll;
    t->clear_orig = ft->clear, ft->clear = hook_clear;
    t->move_orig = ft->move_character, ft->move_character = hook_move;
    return true;
}

static void term_measure(vui_widget *w, int *pw, int *ph)
{
    struct term *t = (struct term *)w;
    *pw = t->cols * CELL_W;
    *ph = t->rows * CELL_H;
}

// the widget's size changed: as many cells as fit
static void term_layout(vui_widget *w)
{
    struct term *t = (struct term *)w;
    int cols = w->w / CELL_W > 10 ? w->w / CELL_W : 10, rows = w->h / CELL_H > 3 ? w->h / CELL_H : 3;
    if ((cols == t->cols && rows == t->rows) || !new_screen(t, cols, rows))
        return;
    flanterm_write(t->ft, t->history, t->hlen);
    flanterm_flush(t->ft);
    struct winsize ws = { .ws_row = rows, .ws_col = cols, .ws_xpixel = cols * CELL_W, .ws_ypixel = rows * CELL_H };
    ioctl(t->master, TIOCSWINSZ, &ws); // the program gets SIGWINCH
}

static void term_draw(vui_widget *w)
{
    struct term *t = (struct term *)w;
    if (profile == 0 && (t->bg != vui_palette()->content_dark || t->fg != vui_palette()->text) && new_screen(t, t->cols, t->rows)) // the theme changed
    {
        flanterm_write(t->ft, t->history, t->hlen);
        flanterm_flush(t->ft);
    }
    vui_fill(w->win, w->x, w->y, w->w, w->h, t->bg); // around the cells
    vui_blit(w->win, w->x, w->y, t->px, t->cols * CELL_W, t->rows * CELL_H);
    struct flanterm_fb_context *fb = (struct flanterm_fb_context *)t->ft;
    for (int i = 0; i < t->cols * t->rows; i++) // the characters Flanterm has no glyph for, over its placeholders
    {
        struct flanterm_fb_char *c = &fb->grid[i];
        if (t->wide[i] == 0 || c->c != 0xfe)
            continue;
        char u[5] = { 0 };
        uint32_t cp = t->wide[i];
        if (cp < 0x800)
            u[0] = (char)(0xC0 | cp >> 6), u[1] = (char)(0x80 | (cp & 63));
        else if (cp < 0x10000)
            u[0] = (char)(0xE0 | cp >> 12), u[1] = (char)(0x80 | (cp >> 6 & 63)), u[2] = (char)(0x80 | (cp & 63));
        else
            u[0] = (char)(0xF0 | cp >> 18), u[1] = (char)(0x80 | (cp >> 12 & 63)), u[2] = (char)(0x80 | (cp >> 6 & 63)), u[3] = (char)(0x80 | (cp & 63));
        int x = w->x + i % t->cols * CELL_W, y = w->y + i / t->cols * CELL_H, cw = vui_text_width(u) > CELL_W ? 2 * CELL_W : CELL_W;
        vui_fill(w->win, x, y, cw, CELL_H, c->bg_default ? fb->default_bg : c->bg);
        vui_text(w->win, x + (cw - vui_text_width(u)) / 2, y, u, c->fg_default ? fb->default_fg : c->fg);
    }
}

// the place FILE:LINE or FILE:LINE:COLUMN that column at of a line is in, without the ":" after it. false: there is none
static bool place_at(const char *line, int at, char *out, size_t size)
{
    int a = at, b = at, len = (int)strlen(line);
    if (at >= len || line[at] == ' ')
        return false;
    while (a > 0 && !strchr(" \"'()", line[a - 1]))
        a--;
    while (b < len && !strchr(" \"'()", line[b]))
        b++;
    for (int colon = a + 1; colon < b; colon++)
    {
        int end = colon, digits = line[colon] == ':' ? (int)strspn(line + colon + 1, "0123456789") : 0;
        if (digits == 0)
            continue;
        end += 1 + digits;
        digits = line[end] == ':' ? (int)strspn(line + end + 1, "0123456789") : 0;
        end += digits ? 1 + digits : 0;
        return snprintf(out, size, "%.*s", end - a, line + a) < (int)size;
    }
    return false;
}

// shortcut: a name with characters Flanterm has no glyph for is not found; take them from t->wide when somebody has such folders
static void open_place(struct term *t, int col, int row)
{
    struct flanterm_fb_char *grid = ((struct flanterm_fb_context *)t->ft)->grid;
    if (col < 0 || row < 0 || col >= t->cols || row >= t->rows)
        return;
    int first = row, last = row; // a line longer than the screen is wide goes on in the next row
    while (first > 0 && row - first < 4 && grid[first * t->cols - 1].c != ' ')
        first--;
    while (last < t->rows - 1 && last - row < 4 && grid[(last + 1) * t->cols - 1].c != ' ')
        last++;
    int n = (last - first + 1) * t->cols;
    char *line = malloc((size_t)n + 1), place[1024], path[2100], cwd[1024] = "", link[40], word[4300], command[4310];
    if (line == NULL)
        return;
    for (int i = 0; i < n; i++)
        line[i] = grid[first * t->cols + i].c > ' ' && grid[first * t->cols + i].c < 127 ? (char)grid[first * t->cols + i].c : ' ';
    line[n] = '\0';
    bool found = place_at(line, (row - first) * t->cols + col, place, sizeof(place));
    free(line);
    if (!found)
        return;
    snprintf(link, sizeof(link), "/proc/%d/cwd", t->pid); // the shell's folder
    ssize_t len = place[0] == '/' ? 0 : readlink(link, cwd, sizeof(cwd) - 2);
    if (len > 0)
        strcpy(cwd + len, "/");
    snprintf(path, sizeof(path), "%s%s", cwd, place);
    char file[2100];
    strcpy(file, path);
    for (int colons = 0; colons < 2 && access(file, R_OK) < 0 && strrchr(file, ':'); colons++)
        *strrchr(file, ':') = '\0';
    if (access(file, R_OK) < 0) // a time, an address
        return;
    snprintf(command, sizeof(command), "edit %s", wm_quote(word, sizeof(word), path));
    wm_spawn(command);
}

// what a terminal sends for a key: text, the control characters, and xterm's escape sequences for
// the cursor keys. Alt sends Escape first.
static int term_event(vui_widget *w, const struct vui_event *e)
{
    struct term *t = (struct term *)w;
    if (e->type == VUI_POINTER_DOWN && e->button == 0 && (e->mods & VUI_CTRL))
        return open_place(t, (e->x - w->x) / CELL_W, (e->y - w->y) / CELL_H), 1;
    if (e->type != VUI_KEY)
        return 0;
    if ((e->mods & (VUI_CTRL | VUI_SHIFT)) == (VUI_CTRL | VUI_SHIFT) && (e->key == 20 || e->key == 17 || e->key == 33))
    {
        void new_tab(void), show_find(bool);
        if (e->key == 20) // T
            new_tab();
        else if (e->key == 17 && !t->ended) // W: the program gets SIGHUP, as when a terminal closes
            kill(t->pid, SIGHUP);
        else if (e->key == 33) // F
            show_find(true);
        return 1;
    }
    if (t->ended)
        return 0;
    char buf[8];
    int n = 0;
    const char *seq = NULL;
    switch (e->key)
    {
    case VUI_KEY_ENTER:     seq = "\r"; break;
    case VUI_KEY_BACKSPACE: seq = "\x7f"; break;
    case VUI_KEY_TAB:       seq = e->mods & VUI_SHIFT ? "\x1b[Z" : "\t"; break;
    case VUI_KEY_ESC:       seq = "\x1b"; break;
    case VUI_KEY_UP:        seq = "\x1b[A"; break;
    case VUI_KEY_DOWN:      seq = "\x1b[B"; break;
    case VUI_KEY_RIGHT:     seq = "\x1b[C"; break;
    case VUI_KEY_LEFT:      seq = "\x1b[D"; break;
    case VUI_KEY_HOME:      seq = "\x1b[H"; break;
    case VUI_KEY_END:       seq = "\x1b[F"; break;
    case VUI_KEY_DELETE:    seq = "\x1b[3~"; break;
    default:
        if (e->ch == 0)
            return 0;
        if (e->mods & VUI_ALT)
            buf[n++] = '\x1b';
        if (e->ch >= 0x80) // UTF-8
        {
            int c = e->ch;
            if (c < 0x800)
            {
                buf[n++] = (char)(0xC0 | c >> 6);
                buf[n++] = (char)(0x80 | (c & 0x3F));
            }
            else
            {
                buf[n++] = (char)(0xE0 | c >> 12);
                buf[n++] = (char)(0x80 | (c >> 6 & 0x3F));
                buf[n++] = (char)(0x80 | (c & 0x3F));
            }
            break;
        }
        char ch = (char)e->ch;
        if ((e->mods & VUI_CTRL) && ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '[' && ch <= '_')))
            ch &= 0x1f; // Ctrl-C is 3: the tty turns it into SIGINT
        buf[n++] = ch;
    }
    if (seq)
    {
        n = (int)strlen(seq);
        memcpy(buf, seq, n);
    }
    write(t->master, buf, n);
    return 1;
}

static void term_destroy(vui_widget *w)
{
    struct term *t = (struct term *)w;
    flanterm_deinit(t->ft, free_with_size);
    free(t->px);
    free(t->history);
}

static const struct vui_ops term_ops = { term_measure, term_layout, term_draw, term_event, term_destroy };

// what the program wrote, to Flanterm; more is read while there is some, so a burst is drawn once
static void on_master(vui_window *win, int fd, void *ctx)
{
    struct term *t = ctx;
    char buf[4096];
    for (int rounds = 0; rounds < 16; rounds++)
    {
        long n = read(fd, buf, sizeof(buf));
        if (n <= 0) // the program is gone (the master reads EIO), or the pty: this tab ends
        {
            vui_unwatch_fd(win, fd);
            t->ended = true;
            flanterm_write(t->ft, "\r\n[ended]", 9);
            waitpid(t->pid, NULL, WNOHANG);
            if (--alive == 0)
                vui_quit(win);
            break;
        }
        flanterm_write(t->ft, buf, n);
        char say[4096 + 2];
        spoken(&t->speech, buf, n, say, sizeof(say));
        char *rest = say;
        for (char *text; (text = strsep(&rest, "\n")) != NULL;)
            if (text[strspn(text, " -=_*#|+.")] != '\0' || (text[0] > ' ' && text[1] == '\0')) // not a ruler
                vui_say_more(&t->base, text);
        if (t->hlen + n > HISTORY)
        {
            size_t drop = t->hlen + n - HISTORY;
            memmove(t->history, t->history + drop, t->hlen - drop);
            t->hlen -= drop;
        }
        memcpy(t->history + t->hlen, buf, n);
        t->hlen += n;
        struct pollfd more = { .fd = fd, .events = POLLIN };
        if (poll(&more, 1, 0) <= 0 || !(more.revents & POLLIN))
            break;
    }
    flanterm_flush(t->ft);
    // M40c: only the lines that changed; one with characters of ours over Flanterm's always (term_draw)
    size_t line = (size_t)t->cols * CELL_W * CELL_H;
    for (int r = 0; r < t->rows; r++)
    {
        bool wide = false;
        for (int i = 0; i < t->cols && !wide; i++)
            wide = t->wide[r * t->cols + i] != 0;
        if (!wide && memcmp(t->shown + r * line, t->px + r * line, line * 4) == 0)
            continue;
        memcpy(t->shown + r * line, t->px + r * line, line * 4);
        vui_canvas_invalidate(&t->base, 0, r * CELL_H, t->cols * CELL_W, CELL_H);
    }
}

// the program on the slave of a new pty, in a session of its own (so it gets the pty as its
// controlling terminal); the master's fd, or -1
static int start_program(char **argv, int *pid)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    char *slave = m >= 0 && grantpt(m) == 0 && unlockpt(m) == 0 ? ptsname(m) : NULL;
    if (slave == NULL)
        return -1;
    struct winsize ws = { .ws_row = ROWS, .ws_col = COLS, .ws_xpixel = COLS * CELL_W, .ws_ypixel = ROWS * CELL_H };
    ioctl(m, TIOCSWINSZ, &ws);

    *pid = fork();
    if (*pid == 0)
    {
        if (setsid() < 0)
            _exit(126);
        int s = open(slave, O_RDWR);
        if (s < 0)
            _exit(126);
        dup2(s, 0);
        dup2(s, 1);
        dup2(s, 2);
        if (s > 2)
            close(s);
        close(m);
        setenv("TERM", "linux", 1); // Flanterm speaks what the Linux console does
        execv(argv[0], argv);
        dprintf(2, "term: cannot run %s\n", argv[0]);
        _exit(127);
    }
    if (*pid < 0)
    {
        close(m);
        return -1;
    }
    return m;
}

// a tab running `program`; NULL if there is no room or it cannot start
static struct term *open_tab(void)
{
    if (nterms == MAX_TERMS)
        return NULL;
    char name[16];
    snprintf(name, sizeof(name), _("Tab %d"), nterms + 1);
    vui_widget *page = vui_tabs_add(tabs, name);
    struct term *t = calloc(1, sizeof(*t));
    t->history = malloc(HISTORY);
    terms[nterms] = t; // term_of finds it while it is being set up
    if (page == NULL || t->history == NULL || !new_screen(t, COLS, ROWS))
        return free(t ? t->history : NULL), free(t), NULL;
    vui_box_set(page, 0, 0);
    vui_widget_init(&t->base, page, &term_ops);
    t->base.flags = VUI_FOCUSABLE | VUI_WANTS_TAB | VUI_EXPAND;
    t->master = start_program(program, &t->pid);
    if (t->master < 0)
        return NULL;
    flanterm_flush(t->ft); // the first flush paints the empty screen
    vui_watch_fd(win, t->master, on_master, t);
    terms[nterms++] = t;
    alive++;
    vui_tabs_select(tabs, nterms - 1);
    vui_focus(&t->base);
    return t;
}

void new_tab(void) { open_tab(); }

static bool has_wide(struct term *t, uint32_t cp) // M39a, for the self-test: the cell overlay keeps it
{
    for (int i = 0; i < t->cols * t->rows; i++)
        if (t->wide[i] == cp)
            return true;
    return false;
}

// Find: how often the text is in what the shown tab's program wrote, and the last line with it
static int find_text(struct term *t, const char *text, char *line, size_t n)
{
    size_t len = strlen(text);
    int count = 0;
    line[0] = '\0';
    for (size_t i = 0; len && i + len <= t->hlen; i++)
        if (memcmp(t->history + i, text, len) == 0)
        {
            count++;
            size_t a = i, b = i;
            while (a > 0 && t->history[a - 1] != '\n')
                a--;
            while (b < t->hlen && t->history[b] != '\n' && t->history[b] != '\r')
                b++;
            snprintf(line, n, "%.*s", (int)(b - a), t->history + a);
        }
    return count;
}

static void on_find(vui_widget *w, void *ctx)
{
    (void)ctx;
    int i = vui_tabs_selected(tabs);
    if (i < 0 || i >= nterms)
        return;
    char line[128], text[200];
    int n = find_text(terms[i], vui_textbox_text(w), line, sizeof(line));
    snprintf(text, sizeof(text), n ? _("%d found, the last: %s") : _("Not found"), n, line);
    vui_label_set_text(find_result, text);
}

void show_find(bool on)
{
    if (on)
        find_bar->flags &= ~VUI_HIDDEN;
    else
        find_bar->flags |= VUI_HIDDEN;
    vui_changed(vui_root(win));
    if (on)
        vui_focus(find_box);
}

static void on_find_done(vui_widget *w, void *ctx) { (void)w, (void)ctx; show_find(false); }

static void on_view(int item, void *ctx) // a profile, for the tabs opened from now on and this one again
{
    (void)ctx;
    profile = item;
    vel_setting_set("term-profile", profiles[item].name);
    int i = vui_tabs_selected(tabs);
    if (i >= 0 && i < nterms && new_screen(terms[i], terms[i]->cols, terms[i]->rows))
    {
        flanterm_write(terms[i]->ft, terms[i]->history, terms[i]->hlen);
        flanterm_flush(terms[i]->ft);
        vui_invalidate(&terms[i]->base);
    }
}

static void on_file(int item, void *ctx)
{
    (void)ctx;
    int i = vui_tabs_selected(tabs);
    if (item == 0)
        open_tab();
    else if (item == 1 && i >= 0 && i < nterms && !terms[i]->ended)
        kill(terms[i]->pid, SIGHUP);
    else if (item == 2)
        show_find(true);
}

int main(int argc, char **argv)
{
    bool test = argc > 1 && strcmp(argv[1], "--selftest") == 0;
    win = vui_window_new(_("Terminal"), 0, 0);
    if (win == NULL)
    {
        fprintf(stderr, "term: run me from wm\n");
        return 1;
    }
    vui_widget *root = vui_root(win);
    vui_box_set(root, 0, 0);
    char word[16];
    vel_setting("term-profile", word, sizeof(word), "Default");
    for (int i = 0; i < (int)(sizeof(profiles) / sizeof(profiles[0])); i++)
        if (strcmp(word, profiles[i].name) == 0)
            profile = i;
    vui_widget *bar = vui_menubar(root);
    static const char *const file_items[] = { N_("New tab") "\tCtrl Shift T", N_("Close tab") "\tCtrl Shift W", "-" N_("Find\u2026") "\tCtrl Shift F" };
    static const char *const view_items[] = { N_("Default"), N_("Light"), N_("Green"), N_("High contrast") };
    vui_menubar_add(bar, N_("File"), file_items, 3, on_file, NULL);
    vui_menubar_add(bar, N_("View"), view_items, 4, on_view, NULL);
    tabs = vui_tabs(root);
    vui_expand(tabs);
    find_bar = vui_hbox(root);
    vui_label(find_bar, _("Find:"));
    find_box = vui_textbox(find_bar, 20);
    vui_textbox_on_enter(find_box, on_find, NULL);
    find_result = vui_label(find_bar, "");
    vui_button(find_bar, _("Done"), on_find_done, NULL);
    find_bar->flags |= VUI_HIDDEN;

    char *shell[] = { getenv("SHELL") ? getenv("SHELL") : "/bin/sh", NULL };
    static char *one[] = { "/bin/echo", "first-tab \u65e5\u672c", NULL }, *two[] = { "/bin/echo", "second-tab", NULL };
    program = test ? one : argc > 1 ? &argv[1] : shell;
    if (open_tab() == NULL)
    {
        fprintf(stderr, "term: cannot start the program\n");
        return 1;
    }
    if (test) // make test: two tabs, each finds only its own output, and a profile's colours
    {
        program = two;
        open_tab();
        int rc = vui_run(win); // until both programs ended
        char line[128];
        profile = 1; // Light: its background is painted at once
        struct term probe = { 0 };
        struct speech s = { 0 };
        char said[64], more[64];
        spoken(&s, "\033]0;title\007\033[1;32mfile\033[0m one\r\n\r\ntwo\033[", 38, said, sizeof(said));
        spoken(&s, "0m x\033[?1049hvim\033[?1049l y", 25, more, sizeof(more));
        if (strcmp(said, "file one\ntwo") != 0 || strcmp(more, " x y") != 0)
            printf("term-selftest: said '%s', '%s'\n", said, more), rc = 1;
        char place[64];
        if (!place_at("  /a/b.swift:12:5: error: no", 7, place, sizeof(place)) || strcmp(place, "/a/b.swift:12:5") != 0
            || !place_at("(b.c:3)", 1, place, sizeof(place)) || strcmp(place, "b.c:3") != 0 || place_at("error: no", 2, place, sizeof(place)))
            printf("term-selftest: place '%s'\n", place), rc = 1;
        bool ok = rc == 0 && nterms == 2 && find_text(terms[0], "first-tab", line, sizeof(line)) == 1
                  && find_text(terms[1], "first-tab", line, sizeof(line)) == 0 && find_text(terms[1], "second-tab", line, sizeof(line)) == 1
                  && strcmp(line, "second-tab") == 0 && has_wide(terms[0], 0x65E5) && new_screen(&probe, 10, 3) && probe.ft->cols == 10 && (flanterm_flush(probe.ft), probe.px[10 * CELL_W * 3 * CELL_H - 1] == 0xF7F8FA);
        printf(ok ? "term-selftest: ok\n" : "term-selftest: rc %d, %d tabs\n", rc, nterms);
        return !ok;
    }
    int rc = vui_run(win);
    for (int i = 0; i < nterms; i++) // the programs get SIGHUP when their terminal goes
        if (!terms[i]->ended)
        {
            close(terms[i]->master);
            kill(terms[i]->pid, SIGHUP);
            waitpid(terms[i]->pid, NULL, WNOHANG);
        }
    return rc < 0;
}
