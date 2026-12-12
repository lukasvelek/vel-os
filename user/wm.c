// The window server: owns the screen (/dev/fb0) and the input (/dev/input), runs programs with a
// window each (wm.h), and draws the windows over each other with a pointer. Programs are
// separated by "+" (the VEL OS shell has no quotes):
//   wm paint + doom -iwad /doom/doom.wad
// Click a window to raise it; drag its title bar (it shows the title the program set, or its name) to
// move it; its red box asks it to close.
// Keys go to the top window. Ctrl+Alt+Backspace quits; wm also ends when its last program does.
#define _GNU_SOURCE // pipe2
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "raw_syscall.h"
#include "vui/font8x16.h"
#include "wm.h"

#define MAX_CLIENTS 8
#define BAR    18 // title bar height
#define CLOSE  12 // the close box, in the bar's right end
#define KEY_LEFTCTRL 29
#define KEY_LEFTALT  56
#define KEY_BACKSPACE 14

struct client {
    int pid;            // 0: slot free
    int events, requests, acks; // our ends of its pipes
    uint32_t *pixels;   // its buffer, which it draws into
    size_t size;
    uint32_t *frame;    // our copy of what it presented last: what we draw, so it never tears
    size_t frame_size;
    char title[32];     // shown in its bar
    int x, y;           // where its picture goes on the screen (the bar is above it)
    uint32_t w, h;      // 0: no window yet
    uint8_t partial[sizeof(struct wm_request)]; // a request read in part
    size_t npartial;
};

static struct client clients[MAX_CLIENTS];
static int order[MAX_CLIENTS], norder;   // windows, back to front: the last has the keyboard
static struct { uint32_t width, height, pitch, bpp; } screen;
static uint32_t *back;                    // what we draw, then copy to fb0
static int fb, input;
static int px, py, buttons;               // the pointer
static int dragging = -1, drag_dx, drag_dy; // a client whose window follows the pointer
static int dirty_lo = 0, dirty_hi = 1 << 30; // rows to draw again: everything, at first

static const char *const arrow[] = {
    "X", "XX", "X.X", "X..X", "X...X", "X....X", "X.....X", "X......X", "X.......X", "X........X",
    "X.....XXXXX", "X..X..X", "X.X X..X", "XX  X..X", "X    X..X", "     X..X", "      XX",
};
#define ARROW_H (int)(sizeof(arrow) / sizeof(arrow[0]))
#define ARROW_W 11

static void dirty(int y0, int y1)
{
    if (y0 < dirty_lo)
        dirty_lo = y0;
    if (y1 > dirty_hi)
        dirty_hi = y1;
}

static void dirty_window(struct client *c)
{
    dirty(c->y - BAR, c->y + (int)c->h);
}

// ---- drawing, clipped to the screen and to rows [lo, hi) ----

static int lo, hi;

static void fill(int x0, int y0, int x1, int y1, uint32_t color)
{
    if (x0 < 0) x0 = 0;
    if (y0 < lo) y0 = lo;
    if (x1 > (int)screen.width) x1 = screen.width;
    if (y1 > hi) y1 = hi;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            back[y * screen.width + x] = color;
}

// the glyphs of the 8x16 font from x on, none past x_end
static void draw_text(int x, int y, const char *s, int x_end, uint32_t color)
{
    for (; *s && x + 8 <= x_end; s++, x += 8)
        for (int r = 0; r < 16; r++)
        {
            uint8_t bits = vel_font8x16[(uint8_t)*s * 16 + r];
            for (int i = 0; i < 8; i++)
                if (bits & (0x80 >> i))
                    fill(x + i, y + r, x + i + 1, y + r + 1, color);
        }
}

static void draw_window(struct client *c, bool top)
{
    int right = c->x + (int)c->w;
    fill(c->x, c->y - BAR, right, c->y, top ? 0x3070C0 : 0x707070);
    draw_text(c->x + 4, c->y - BAR + 1, c->title, right - CLOSE - 6, 0xFFFFFF);
    fill(right - CLOSE - 3, c->y - BAR + 3, right - 3, c->y - BAR + 3 + CLOSE, 0xD03030);

    int x0 = c->x < 0 ? 0 : c->x, x1 = right > (int)screen.width ? (int)screen.width : right;
    int y0 = c->y < lo ? lo : c->y, y1 = c->y + (int)c->h > hi ? hi : c->y + (int)c->h;
    for (int y = y0; y < y1 && x0 < x1; y++)
        memcpy(&back[y * screen.width + x0], &c->frame[(y - c->y) * c->w + (x0 - c->x)], (x1 - x0) * 4);
}

static void draw_pointer(void)
{
    for (int r = 0; r < ARROW_H; r++)
        for (int i = 0; arrow[r][i]; i++)
            if (arrow[r][i] != ' ')
                fill(px + i, py + r, px + i + 1, py + r + 1, arrow[r][i] == 'X' ? 0 : 0xFFFFFF);
}

static void redraw(void)
{
    lo = dirty_lo < 0 ? 0 : dirty_lo;
    hi = dirty_hi > (int)screen.height ? (int)screen.height : dirty_hi;
    dirty_lo = 1 << 30;
    dirty_hi = 0;
    if (lo >= hi)
        return;

    fill(0, lo, screen.width, hi, 0x204060);
    for (int i = 0; i < norder; i++)
        draw_window(&clients[order[i]], i == norder - 1);
    draw_pointer();

    // devices have no pwrite
    for (int y = lo; y < hi; y++)
        if (screen.pitch == screen.width * 4 && y == lo)
        {
            lseek(fb, (off_t)lo * screen.pitch, SEEK_SET);
            write(fb, &back[lo * screen.width], (size_t)(hi - lo) * screen.pitch);
            break;
        }
        else
        {
            lseek(fb, (off_t)y * screen.pitch, SEEK_SET);
            write(fb, &back[y * screen.width], screen.width * 4);
        }
}

// ---- clients ----

static void send(struct client *c, uint32_t type, int a, int b, int d)
{
    struct wm_event e = { type, a, b, d };
    write(c->events, &e, sizeof(e)); // full: it isn't reading, so it loses the event
}

static int focused = -1; // the window last told it has the keys

// tells the window that lost the top, and the one that got it (WM_FOCUS)
static void update_focus(void)
{
    int t = norder > 0 ? order[norder - 1] : -1;
    if (t == focused)
        return;
    if (focused >= 0 && clients[focused].pid != 0)
        send(&clients[focused], WM_FOCUS, 0, 0, 0);
    focused = t;
    if (t >= 0)
        send(&clients[t], WM_FOCUS, 1, 0, 0);
}

static void raise_window(int idx)
{
    int i = 0;
    while (i < norder && order[i] != idx)
        i++;
    if (i == norder)
        norder++; // a new window
    for (; i < norder - 1; i++)
        order[i] = order[i + 1];
    order[norder - 1] = idx;
    dirty(0, screen.height); // the old top's bar changes colour too
    update_focus();
}

static void forget(int idx)
{
    struct client *c = &clients[idx];
    if (c->w > 0)
        dirty(c->y - BAR, c->y + (int)c->h);
    int j = 0;
    for (int i = 0; i < norder; i++)
        if (order[i] != idx)
            order[j++] = order[i];
    if (j < norder)
        dirty(0, screen.height); // a new top window
    norder = j;
    if (dragging == idx)
        dragging = -1;
    close(c->events);
    close(c->requests);
    close(c->acks);
    munmap(c->pixels, c->size);
    free(c->frame);
    c->pid = 0;
    update_focus(); // after pid = 0: a window that is gone is told nothing
}

// starts argv (NULL-terminated) with a window buffer; -1 on failure
static int spawn(int idx, char **argv)
{
    struct client *c = &clients[idx];
    int ev[2], rq[2], ak[2];
    c->size = (size_t)screen.width * screen.height * 4;
    int shm = RAW1(SYS_SHM, c->size);
    // shortcut: what failed halfway stays open; wm starts few programs, once
    if (shm < 0 || pipe2(ev, O_CLOEXEC) < 0 || pipe2(rq, O_CLOEXEC) < 0 || pipe2(ak, O_CLOEXEC) < 0)
        return -1;
    fcntl(shm, F_SETFD, FD_CLOEXEC);
    c->pixels = mmap(NULL, c->size, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0);
    if (c->pixels == MAP_FAILED)
        return -1;

    int pid = fork();
    if (pid == 0)
    {
        // out of the way first, so no dup2 below overwrites one we still need
        int fds[] = { fcntl(shm, F_DUPFD, 10), fcntl(ev[0], F_DUPFD, 10), fcntl(rq[1], F_DUPFD, 10),
                      fcntl(ak[0], F_DUPFD, 10) };
        for (int i = 0; i < 4; i++)
            if (fds[i] < 0 || dup2(fds[i], WM_FD_PIXELS + i) < 0)
                _exit(126);
        for (int i = 0; i < 4; i++)
            close(fds[i]);

        if (strchr(argv[0], '/') == NULL) // our own search path: login doesn't set PATH
        {
            static const char *const dirs[] = { "/bin/", "/usr/bin/" };
            char path[256];
            for (int i = 0; i < 2; i++)
            {
                snprintf(path, sizeof(path), "%s%s", dirs[i], argv[0]);
                execv(path, argv);
            }
        }
        execv(argv[0], argv);
        fprintf(stderr, "wm: cannot run %s\n", argv[0]);
        _exit(127);
    }

    close(shm);
    close(ev[0]);
    close(rq[1]);
    close(ak[0]);
    if (pid < 0)
    {
        close(ev[1]);
        close(rq[0]);
        close(ak[1]);
        munmap(c->pixels, c->size);
        return -1;
    }
    fcntl(ev[1], F_SETFL, O_NONBLOCK);
    fcntl(rq[0], F_SETFL, O_NONBLOCK);
    fcntl(ak[1], F_SETFL, O_NONBLOCK); // a client that doesn't read its acks only loses them
    *c = (struct client){ .pid = pid, .events = ev[1], .requests = rq[0], .acks = ak[1], .pixels = c->pixels, .size = c->size,
                          .x = 40 + 40 * idx, .y = 40 + BAR + 40 * idx };
    const char *name = strrchr(argv[0], '/');
    snprintf(c->title, sizeof(c->title), "%s", name ? name + 1 : argv[0]);
    return 0;
}

static void present(int idx, const struct wm_request *r)
{
    struct client *c = &clients[idx];
    size_t bytes = (size_t)r->width * r->height * 4;
    if (r->width > 0 && r->height > 0 && bytes <= c->size) // else nonsense: ignored, but still acked
    {
        if (bytes > c->frame_size)
        {
            uint32_t *bigger = realloc(c->frame, bytes);
            if (bigger == NULL)
                goto ack;
            c->frame = bigger;
            c->frame_size = bytes;
        }
        // just the rows the client says changed, when the size is the same and the range makes
        // sense; else the whole picture
        bool same = c->w == r->width && c->h == r->height;
        uint32_t y0 = 0, y1 = r->height;
        if (same && r->y0 < r->y1 && r->y1 <= r->height)
        {
            y0 = r->y0;
            y1 = r->y1;
        }
        size_t row = (size_t)r->width * 4;
        // the client waits for the ack below meanwhile
        memcpy((char *)c->frame + y0 * row, (char *)c->pixels + y0 * row, (y1 - y0) * row);
        if (!same && c->w > 0)
            dirty_window(c); // where it was, if it shrinks
        bool first = c->w == 0;
        c->w = r->width;
        c->h = r->height;
        if (same)
            dirty(c->y + (int)y0, c->y + (int)y1);
        else
            dirty_window(c);
        if (first)
            raise_window(idx);
    }
ack:
    write(c->acks, "", 1); // the buffer is the client's again
}

static void read_requests(int idx)
{
    struct client *c = &clients[idx];
    for (;;)
    {
        uint8_t buf[sizeof(struct wm_request) * 8];
        memcpy(buf, c->partial, c->npartial);
        long n = read(c->requests, buf + c->npartial, sizeof(buf) - c->npartial);
        if (n == 0)
        {
            forget(idx); // it exited, or closed its end
            return;
        }
        if (n < 0)
            return; // nothing waiting (EAGAIN)
        size_t have = c->npartial + n, done = 0;
        for (; have - done >= sizeof(struct wm_request); done += sizeof(struct wm_request))
        {
            struct wm_request r;
            memcpy(&r, buf + done, sizeof(r));
            if (r.type == WM_REQ_PRESENT)
                present(idx, &r);
            else if (r.type == WM_REQ_TITLE)
            {
                snprintf(c->title, sizeof(c->title), "%.31s", r.title); // a client's string may lack the NUL
                if (c->w > 0)
                    dirty(c->y - BAR, c->y);
            }
            // anything else: a request from a newer client, ignored (and not acked)
        }
        c->npartial = have - done;
        memcpy(c->partial, buf + done, c->npartial);
    }
}

// ---- input ----

static int top(void)
{
    return norder > 0 ? order[norder - 1] : -1;
}

// the topmost window whose frame (bar or picture) holds the pointer, or -1
static int window_at(int x, int y)
{
    for (int i = norder - 1; i >= 0; i--)
    {
        struct client *c = &clients[order[i]];
        if (x >= c->x && x < c->x + (int)c->w && y >= c->y - BAR && y < c->y + (int)c->h)
            return order[i];
    }
    return -1;
}

static void pointer_moved(int old_y)
{
    dirty(old_y, old_y + ARROW_H);
    dirty(py, py + ARROW_H);
    if (dragging >= 0)
    {
        struct client *c = &clients[dragging];
        dirty_window(c);
        c->x = px - drag_dx;
        c->y = py - drag_dy;
        dirty_window(c);
    }
}

static void click(void)
{
    int idx = window_at(px, py);
    if (idx < 0)
        return;
    struct client *c = &clients[idx];
    if (idx != top())
        raise_window(idx);
    if (py < c->y) // the bar
    {
        if (px >= c->x + (int)c->w - CLOSE - 3)
            send(c, WM_CLOSE, 0, 0, 0);
        else
        {
            dragging = idx;
            drag_dx = px - c->x;
            drag_dy = py - c->y;
        }
    }
}

// returns false to quit
static bool handle_input(void)
{
    static bool ctrl, alt, moved, clicked;
    struct sys_input_event evs[64];
    long n;
    while ((n = read(input, evs, sizeof(evs))) > 0)
        for (long i = 0; i < n / (long)sizeof(evs[0]); i++)
        {
            struct sys_input_event *e = &evs[i];
            int old_x = px, old_y = py;
            if (e->type == SYS_EV_REL && e->code == SYS_REL_X)
                px += e->value;
            else if (e->type == SYS_EV_REL && e->code == SYS_REL_Y)
                py += e->value;
            else if (e->type == SYS_EV_ABS && e->code == SYS_ABS_X) // a tablet (QEMU's usb-tablet)
                px = e->value;
            else if (e->type == SYS_EV_ABS && e->code == SYS_ABS_Y)
                py = e->value;
            else if (e->type == SYS_EV_KEY && e->code >= SYS_BTN_LEFT && e->code <= SYS_BTN_MIDDLE)
            {
                int bit = 1 << (e->code - SYS_BTN_LEFT);
                buttons = e->value ? buttons | bit : buttons & ~bit;
                if (e->code == SYS_BTN_LEFT && e->value)
                    click();
                if (e->code == SYS_BTN_LEFT && !e->value)
                    dragging = -1;
                clicked = true;
            }
            else if (e->type == SYS_EV_KEY)
            {
                if (e->code == KEY_LEFTCTRL || e->code == 97)
                    ctrl = e->value != 0;
                if (e->code == KEY_LEFTALT || e->code == 100)
                    alt = e->value != 0;
                if (ctrl && alt && e->code == KEY_BACKSPACE && e->value)
                    return false;
                if (top() >= 0)
                    send(&clients[top()], WM_KEY, e->code, e->value != 0, 0);
            }
            else if (e->type == SYS_EV_SYN && (moved || clicked) && top() >= 0)
            {
                // the top window follows the pointer while it is over its picture or a button is held
                struct client *c = &clients[top()];
                if (dragging < 0 && (buttons || window_at(px, py) == top()) && py >= c->y)
                    send(c, WM_POINTER, px - c->x, py - c->y, buttons);
                moved = clicked = false;
            }

            if (px != old_x || py != old_y)
            {
                px = px < 0 ? 0 : px >= (int)screen.width ? (int)screen.width - 1 : px;
                py = py < 0 ? 0 : py >= (int)screen.height ? (int)screen.height - 1 : py;
                pointer_moved(old_y);
                moved = true;
            }
        }
    return true;
}

int main(int argc, char **argv)
{
    // the programs: argv split at each "+"
    char **programs[MAX_CLIENTS];
    int count = 0;
    for (int i = 1; i < argc && count <= MAX_CLIENTS; i++)
    {
        if (strcmp(argv[i], "+") == 0)
            argv[i] = NULL;
        else if (i > 1 && argv[i - 1] != NULL)
            continue; // an argument of the program before
        else if (count++ < MAX_CLIENTS)
            programs[count - 1] = &argv[i];
    }
    if (count == 0 || count > MAX_CLIENTS)
    {
        fprintf(stderr, "usage: wm program [args] [+ program [args]] ... (up to %d programs)\n", MAX_CLIENTS);
        return 1;
    }
    int info = open("/dev/fbinfo", O_RDONLY);
    if (info < 0 || read(info, &screen, sizeof(screen)) != sizeof(screen) || screen.bpp != 32)
    {
        fprintf(stderr, "wm: needs a 32-bit framebuffer\n");
        return 1;
    }
    close(info);
    fb = open("/dev/fb0", O_WRONLY | O_CLOEXEC);
    input = open("/dev/input", O_RDONLY | O_CLOEXEC);
    back = malloc((size_t)screen.width * screen.height * 4);
    if (fb < 0 || input < 0 || back == NULL)
    {
        perror("wm: /dev/fb0 or /dev/input");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN); // a client that exited: its read() of 0 says so
    px = screen.width / 2;
    py = screen.height / 2;

    for (int i = 0; i < count; i++)
        if (spawn(i, programs[i]) < 0)
            fprintf(stderr, "wm: cannot start %s\n", programs[i][0]);

    for (;;)
    {
        if (!handle_input())
            break;
        int alive = 0;
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].pid != 0)
            {
                read_requests(i);
                alive += clients[i].pid != 0;
            }
        while (waitpid(-1, NULL, WNOHANG) > 0)
            ;
        if (alive == 0)
            break;
        redraw();

        // sleep until there is input or a request (or a client closed its end)
        struct pollfd fds[1 + MAX_CLIENTS] = { { .fd = input, .events = POLLIN } };
        int n = 1;
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].pid != 0)
                fds[n++] = (struct pollfd){ .fd = clients[i].requests, .events = POLLIN };
        poll(fds, n, -1); // EINTR (a child exited) just goes round again
    }

    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].pid != 0)
            kill(clients[i].pid, SIGKILL);
    while (wait(NULL) > 0)
        ;
    return 0;
}
