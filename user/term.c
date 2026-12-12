// term (M27): a terminal emulator for wm. Flanterm, the library the kernel console uses (vendored in
// kernel/lib/flanterm), draws into a pixel buffer that a libvui widget shows in the window; a
// program (the user's shell, or the one on the command line) runs on a pty. The keys the widget
// gets are written to the pty's master as the bytes a terminal sends; what the program writes is
// given to Flanterm.
//   wm term                    a shell in a window
//   wm term prog args          that program instead; the window closes when it ends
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
#include <velos/vui.h>
#include "flanterm.h"
#include "flanterm_backends/fb.h"

#define COLS 80 // the first size
#define ROWS 24
#define CELL_W 8
#define CELL_H 16
#define HISTORY 65536

struct term {
    vui_widget base;
    struct flanterm_context *ft;
    uint32_t *px;    // what Flanterm draws, cols * CELL_W by rows * CELL_H
    int cols, rows;
    int master;      // the pty's
    // shortcut: a resize starts a new Flanterm screen and plays the last 64 KiB the program wrote into
    // it again (Flanterm cannot change size); the text reflows, but it is not a real scrollback
    char *history;
    size_t hlen;
};

static void free_with_size(void *p, size_t size)
{
    (void)size;
    free(p);
}

// a screen of cols x rows cells; false if out of memory
static bool new_screen(struct term *t, int cols, int rows)
{
    uint32_t *px = calloc((size_t)cols * CELL_W * rows * CELL_H, 4);
    struct flanterm_context *ft = px ? flanterm_fb_init(malloc, free_with_size, px, cols * CELL_W, rows * CELL_H, cols * CELL_W * 4,
                                     8, 16, 8, 8, 8, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
                                     NULL, 0, 0, 1, 1, 1, 0, FLANTERM_FB_ROTATE_0, false) : NULL;
    if (ft == NULL)
    {
        free(px);
        return false;
    }
    if (t->ft)
    {
        flanterm_deinit(t->ft, free_with_size);
        free(t->px);
    }
    t->ft = ft;
    t->px = px;
    t->cols = cols;
    t->rows = rows;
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
    vui_blit(w->win, w->x, w->y, t->px, t->cols * CELL_W, t->rows * CELL_H);
}

// what a terminal sends for a key: text, the control characters, and xterm's escape sequences for
// the cursor keys. Alt sends Escape first.
static int term_event(vui_widget *w, const struct vui_event *e)
{
    struct term *t = (struct term *)w;
    if (e->type != VUI_KEY)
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
        if (n <= 0) // the program is gone (the master reads EIO), or the pty
        {
            vui_quit(win);
            break;
        }
        flanterm_write(t->ft, buf, n);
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
    vui_invalidate(&t->base);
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

int main(int argc, char **argv)
{
    vui_window *win = vui_window_new("Terminal", 0, 0);
    if (win == NULL)
    {
        fprintf(stderr, "term: run me from wm\n");
        return 1;
    }
    vui_box_set(vui_root(win), 0, 0);

    struct term *t = calloc(1, sizeof(*t));
    t->history = malloc(HISTORY);
    if (t->history == NULL || !new_screen(t, COLS, ROWS))
    {
        fprintf(stderr, "term: out of memory\n");
        return 1;
    }
    vui_widget_init(&t->base, vui_root(win), &term_ops);
    t->base.flags = VUI_FOCUSABLE | VUI_WANTS_TAB | VUI_EXPAND;

    char *shell[] = { getenv("SHELL") ? getenv("SHELL") : "/bin/sh", NULL };
    int pid;
    t->master = start_program(argc > 1 ? &argv[1] : shell, &pid);
    if (t->master < 0)
    {
        fprintf(stderr, "term: cannot start the program\n");
        return 1;
    }
    flanterm_flush(t->ft); // the first flush paints the empty screen
    vui_watch_fd(win, t->master, on_master, t);
    int rc = vui_run(win);

    close(t->master); // the program gets SIGHUP when its terminal goes
    kill(pid, SIGHUP);
    waitpid(pid, NULL, WNOHANG);
    return rc < 0;
}
