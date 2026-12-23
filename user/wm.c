// The window server: owns the screen (/dev/fb0) and the input (/dev/input), runs programs with a
// window each (wm.h), and draws the windows over each other with a pointer. Programs are
// separated by "+" (the VEL OS shell has no quotes):
//   wm paint + doom -iwad /doom/doom.wad
// Click a window to raise it; drag its title bar (it shows the title the program set, or its name) to
// move it; its red box asks it to close. A program can start others (WM_REQ_SPAWN) and one can be
// the panel (WM_REQ_PANEL): docked at the top, always on top, told about every window. That is
// the desktop session (M27): `wm panel term`, started by init for the user who logged in.
// Keys go to the top window, with what they type in the keyboard layout (layout.h; /etc/keymap or
// WM_REQ_LAYOUT) and repeated while held. Ctrl+Alt+Backspace quits; wm also ends when its last program does.
// Exit status: 0, or what the panel asked for (WM_REQ_QUIT), or 1 if wm could not start.
#define _GNU_SOURCE // pipe2
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>
#include "raw_syscall.h"
#include "layout.h"
#include "png.h"
#include "stb_image.h" // the desktop picture (M32c); the viewer's stb_image, built once (build/user/vui/stbi.o)
#include "vui/font8x16.h"
// the titles' font (M37a): stb_truetype, built once (build/user/vui/stb.o)
// shortcut: titles are DejaVu Sans alone (no fallback fonts, shaping or right to left, M39a), so a Japanese title
// shows boxes; draw them with libvui's text engine when that matters
#include "stb_truetype.h"
#include "settings.h"
#include "reader.h"
#include "theme.h"
#include "wm.h"

#define MAX_CLIENTS 16
#define MAX_WORDS 8 // the words of a spawned program's command line
// M37e: the settings' scale in quarters; the bars, controls and titles are multiplied by it
// shortcut: wm's own menus (the panel's app menus), the dragged label and the pointer stay at 100 %, and SDL programs
// draw at 100 % in a window of the same size; scale them when someone uses 200 % daily
static int ui_scale = 4;
#define SC(v) ((v) * ui_scale / 4)
#define BAR    (SC(THEME_TITLE_H) + 1) // the title bar and the line under it, above the picture
#define BORDER 4  // the frame's reach beside and below the picture: a 1 px outline and 3 px outside it to grab
                  // for resizing (its right and bottom edges)
#define KEY_LEFTCTRL 29
#define KEY_LEFTALT  56
#define KEY_BACKSPACE 14
#define KEY_SYSRQ 99 // Print Screen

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
    bool panel;         // the panel: no bar, at (0, 0), on top of everything (and the dock)
    bool dock;          // M37c: the dock: like the panel, centred at the bottom
    char app[24];       // M37c: its program's name (argv[0]'s last part, or WM_REQ_APP), for the dock
    bool minimized, maximized;
    bool popup;         // M32b: a popup menu: no bar, at the pointer, on top, closed (WM_CLOSE) by a click elsewhere
    bool lock;          // the lock screen (M32c): the only window shown and given input while wm is locked
    bool ime;           // M39b: the input method's candidates: no bar, under the caret, on top, never given the keys
    int caret_x, caret_y, caret_h; // M39b: its text caret (WM_REQ_CARET), in the window
    int sx, sy;         // maximized: where and how big the window was
    uint32_t sw, sh;
    int cursor;         // the shape it asked for
    char menus[32][24]; // M37b: its menu items (WM_REQ_MENU), "Menu\tItem"
    int nmenus;
    uint8_t partial[sizeof(struct wm_request)]; // a request read in part
    size_t npartial;
};

static struct client clients[MAX_CLIENTS];
static int order[MAX_CLIENTS], norder;   // windows (not the panel), back to front: the last has the keyboard
static int panel_idx = -1;
static int dock_idx = -1;                // M37c: the dock, a second surface of the panel's program
static int ime_idx = -1;                 // M39b: the input method's window
static bool ime_on, ime_shown;           // it gets the keys; its candidates show
static int top(void);
static bool ime_visible(void);
static void ime_dirty(void);
static bool dock_autohide, dock_up;      // auto-hide: shown only while the pointer is at the bottom or over it
static bool locked;                      // M32c: only the lock screen is drawn and gets input
static int lock_idx = -1;                // the client wm started as the lock screen; -1 while it is being restarted
static int popup_idx = -1;                // at most one popup
static int drag_src = -1;                 // M32b: the client whose drag (WM_REQ_DRAG) is on: its payload is in a file it wrote
static char drag_label[64];
static char note[48];                    // M32b: the notification on the screen, if any
static long long note_until;
static const struct vel_theme *theme = &vel_theme_dark; // M37a: the palette, theme in the settings (read_settings)
static uint32_t wallpaper = 0x2B3038; // the desktop colour (DESKTOP): read_settings
static void read_settings(void);
static int hover_controls = -1; // the window whose three controls the pointer is over: they show their glyphs
static uint32_t *wall_px;     // the desktop picture, screen sized, or NULL (load_wall)
static char wall_path[PATH_MAX];
static bool relock;                      // it died while locked: start another
static int focused = -1;                  // the window last told it has the keys
static struct { uint32_t width, height, pitch, bpp; } screen;
static uint32_t *back;                    // what we draw, then copy to fb0
static int fb, input;
static int px, py, buttons;               // the pointer
static int dragging = -1, drag_dx, drag_dy; // a client whose window follows the pointer
static int sizing = -1, sizing_mode;       // a client whose window is being resized by its edge: 1 right, 2 bottom, 3 both
static int size_px, size_py;               // the pointer when the resize began
static uint32_t size_w, size_h;            // and the window's size then
static int bar_click_idx = -1;             // the last click on a bar, for double clicks
static long long bar_click_ms;
static int shape;                          // the pointer's shape now
static uint32_t max_w, max_h;              // the screen's size at the start: a window's buffer is that big
static int cursorfd = -1;                  // /dev/fbcursor: the host draws the pointer
static bool hw_cursor;
static int grab = -1;                     // the client a pressed button went down over: gets the pointer until it is up
static int pointer_in = -1;               // the client the pointer was last reported to
struct area { int x0, y0, x1, y1; };
#define MAX_DAMAGE 8
static struct area damage[MAX_DAMAGE] = { { 0, 0, 1 << 14, 1 << 14 } }; // M40c: what to draw again: everything, at first
static int ndamage = 1;
static int exit_status;
static int layout;                        // index in layouts[]
// the key held down, repeated after repeat_delay and then every repeat_rate ms, to the window that has the keys
// (M37d: from the settings, key-delay and key-rate)
static int repeat_delay = 400, repeat_rate = 35;
static int pointer_speed = 2;     // M37d: relative motion times speed / 2
static bool natural_scroll;       // the wheel turns the other way
static int repeat_code, repeat_target = -1;
static long long repeat_due;
static bool quit;
static long long quit_deadline;          // M37b: a log out waits for the windows to close until then (0: none asked)
static int menus_shown = -1;             // the window whose menus the panel shows

// pointer shapes (WM_CURSOR_*, then the ones wm uses for the frame): the arrow is X black and . white;
// the others are X only and get a white outline when drawn
enum { SHAPE_ARROW, SHAPE_TEXT, SHAPE_WE, SHAPE_NS, SHAPE_NWSE };
static const char *const arrow[] = {
    "X", "XX", "X.X", "X..X", "X...X", "X....X", "X.....X", "X......X", "X.......X", "X........X",
    "X.....XXXXX", "X..X..X", "X.X X..X", "XX  X..X", "X    X..X", "     X..X", "      XX", NULL,
};
static const char *const ibeam[] = { "XXXXX", "..X..", "..X..", "..X..", "..X..", "..X..", "..X..", "..X..", "..X..",
                                     "..X..", "..X..", "..X..", "..X..", "..X..", "XXXXX", NULL };
static const char *const size_we[] = { "..X.......X..", ".XX.......XX.", "XXXXXXXXXXXXX", ".XX.......XX.", "..X.......X..", NULL };
static const char *const size_ns[] = { "..X..", ".XXX.", "XXXXX", "..X..", "..X..", "..X..", "..X..", "..X..", "..X..",
                                       "..X..", "XXXXX", ".XXX.", "..X..", NULL };
static const char *const size_nwse[] = { "XXXX.....", "XXX......", "XXXX.....", "X..XX....", "....XX...", ".....XX.X",
                                         "......XXX", ".....XXXX", "....XXXXX", NULL };
static const struct { const char *const *rows; int hx, hy; bool outline; } shapes[] = {
    { arrow, 0, 0, false }, { ibeam, 2, 7, true }, { size_we, 6, 2, true }, { size_ns, 2, 6, true }, { size_nwse, 4, 4, true },
};
#define ARROW_H 17

static long long now_ms(void);
static void set_resolution(const char *mode);

// M40c: adds a rectangle to redraw. It joins one it is near when that costs no more pixels than the two apart, and the
// last one when the list is full.
static void dirty_rect(int x0, int y0, int x1, int y1)
{
    struct area a = { x0 < 0 ? 0 : x0, y0 < 0 ? 0 : y0, x1 > (int)screen.width ? (int)screen.width : x1, y1 > (int)screen.height ? (int)screen.height : y1 };
    if (a.x0 >= a.x1 || a.y0 >= a.y1)
        return;
    for (int i = 0; i < ndamage; i++)
    {
        struct area *d = &damage[i], u = { a.x0 < d->x0 ? a.x0 : d->x0, a.y0 < d->y0 ? a.y0 : d->y0, a.x1 > d->x1 ? a.x1 : d->x1, a.y1 > d->y1 ? a.y1 : d->y1 };
        long apart = (long)(a.x1 - a.x0) * (a.y1 - a.y0) + (long)(d->x1 - d->x0) * (d->y1 - d->y0);
        if ((long)(u.x1 - u.x0) * (u.y1 - u.y0) > apart && (i < MAX_DAMAGE - 1 || ndamage < MAX_DAMAGE))
            continue;
        a = u; // it may now be near another
        *d = damage[--ndamage];
        i = -1;
    }
    damage[ndamage++] = a;
}

static void dirty(int y0, int y1) // whole rows
{
    dirty_rect(0, y0, screen.width, y1);
}

static void dirty_window(struct client *c)
{
    int e = c->panel ? 0 : BORDER; // the outline
    dirty_rect(c->x - e, c->y - (c->panel ? 0 : BAR + 1), c->x + (int)c->w + e, c->y + (int)c->h + e);
}

static void dirty_bar(struct client *c)
{
    dirty_rect(c->x, c->y - BAR, c->x + (int)c->w, c->y);
}

// the pointer's picture at (x, y), and the label of what is dragged, which hangs from it
static void dirty_pointer(int x, int y)
{
    if (drag_src >= 0)
        dirty_rect(x - 8, y - 8, screen.width, y + 40);
    else
        dirty_rect(x - 8, y - 8, x + ARROW_H + 3, y + ARROW_H + 3);
}

// where windows may start: below the panel
static int top_edge(void)
{
    return panel_idx >= 0 ? (int)clients[panel_idx].h : 0;
}

#define DOCK_GAP 6 // the dock floats this far above the bottom

static bool dock_shown(void)
{
    return dock_idx >= 0 && clients[dock_idx].w > 0 && !locked && (!dock_autohide || dock_up);
}

// where windows end: above the dock (the whole screen when it hides itself)
static int bottom_edge(void)
{
    return dock_idx >= 0 && clients[dock_idx].w > 0 && !dock_autohide ? clients[dock_idx].y - DOCK_GAP : (int)screen.height;
}

// the panel and the dock are the shell: they may raise, hide, close and kill windows
static bool is_shell(int idx)
{
    return idx >= 0 && (idx == panel_idx || idx == dock_idx);
}

// ---- drawing, clipped to the rectangle [xlo, xhi) x [lo, hi), which is inside the screen ----

static int xlo, xhi, lo, hi;

static void fill(int x0, int y0, int x1, int y1, uint32_t color)
{
    if (x0 < xlo) x0 = xlo;
    if (y0 < lo) y0 = lo;
    if (x1 > xhi) x1 = xhi;
    if (y1 > hi) y1 = hi;
    for (int y = y0; y < y1; y++)
    {
        uint32_t *row = &back[y * screen.width]; // a local: the compiler makes SSE2 stores of the loop
        for (int x = x0; x < x1; x++)
            row[x] = color;
    }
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

// ---- the window chrome (M37a, docs/UI.md) ----

// TrueType titles: DejaVu Sans at the UI size, glyphs cached by code, blended onto the bar's colour
#define TITLE_FONT "/usr/share/fonts/DejaVuSans.ttf"
static stbtt_fontinfo title_font;
static float title_scale;
static int title_ascent, font_state; // 1 loaded, -1 none (then the bitmap font)
static struct { unsigned char *alpha; int w, h, xo, yo, adv; bool done; } title_glyphs[0x250]; // to Latin Extended-B, and one place for what is above
static int title_other; // the character in the last place

static bool title_font_ready(void)
{
    if (font_state == 0)
    {
        font_state = -1;
        int fd = open(TITLE_FONT, O_RDONLY | O_CLOEXEC);
        struct stat st;
        if (fd >= 0 && fstat(fd, &st) == 0)
        {
            void *data = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (data != MAP_FAILED && stbtt_InitFont(&title_font, data, 0))
            {
                title_scale = stbtt_ScaleForMappingEmToPixels(&title_font, THEME_FONT_UI * ui_scale / 4.0f);
                int asc, desc, gap;
                stbtt_GetFontVMetrics(&title_font, &asc, &desc, &gap);
                title_ascent = (int)(asc * title_scale + 0.5f);
                font_state = 1;
            }
        }
        if (fd >= 0)
            close(fd);
    }
    return font_state == 1;
}

// the glyph of the UTF-8 character at *s, before end; *s goes past it
static int glyph_of(const char **s, const char *end)
{
    const unsigned char *p = (const unsigned char *)*s;
    int n = p[0] < 0x80 ? 1 : p[0] >= 0xC2 && p[0] < 0xE0 ? 2 : (p[0] & 0xF0) == 0xE0 ? 3 : 0;
    int c = n == 1 ? p[0] : n == 2 ? p[0] & 31 : p[0] & 15;
    for (int i = 1; i < n && c >= 0; i++)
        c = (const char *)p + i < end && (p[i] & 0xC0) == 0x80 ? c << 6 | (p[i] & 63) : -1;
    if (n == 0 || c < 32 || c == 127)
        c = '?', n = 1;
    *s += n;
    int code = c;
    if (c >= 0x24F)
    {
        c = 0x24F;
        if (title_other != code)
        {
            stbtt_FreeBitmap(title_glyphs[c].alpha, NULL);
            title_glyphs[c].alpha = NULL;
            title_glyphs[c].done = false;
            title_other = code;
        }
    }
    if (!title_glyphs[c].done)
    {
        int adv, lsb;
        stbtt_GetCodepointHMetrics(&title_font, code, &adv, &lsb);
        title_glyphs[c].adv = (int)(adv * title_scale + 0.5f);
        title_glyphs[c].alpha = stbtt_GetCodepointBitmap(&title_font, title_scale, title_scale, code, &title_glyphs[c].w,
                                                         &title_glyphs[c].h, &title_glyphs[c].xo, &title_glyphs[c].yo);
        title_glyphs[c].done = true;
    }
    return c;
}

// shortcut: a title with Hebrew in it is drawn backwards as a whole, Latin words and numbers too (libvui has FriBidi)
static const char *title_order(const char *s, size_t *n)
{
    static char out[64];
    size_t len = strnlen(s, *n), at = 0;
    bool hebrew = false;
    for (size_t i = 0; i < len; i++)
        hebrew |= (unsigned char)s[i] == 0xD6 || (unsigned char)s[i] == 0xD7;
    if (!hebrew || len >= sizeof(out))
        return s;
    for (size_t end = len; end > 0;)
    {
        size_t i = end - 1;
        while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80)
            i--;
        memcpy(out + at, s + i, end - i);
        at += end - i;
        end = i;
    }
    *n = len;
    return out;
}

static int title_width(const char *s, size_t n)
{
    int w = 0;
    n = strnlen(s, n);
    for (const char *end = s + n; font_state == 1 && s < end;)
        w += title_glyphs[glyph_of(&s, end)].adv;
    if (font_state != 1)
        w = 8 * (int)n;
    return w;
}

static uint32_t mix(uint32_t bg, uint32_t fg, unsigned a)
{
    uint32_t r = (((fg >> 16) & 255) * a + ((bg >> 16) & 255) * (255 - a)) / 255;
    uint32_t g = (((fg >> 8) & 255) * a + ((bg >> 8) & 255) * (255 - a)) / 255;
    uint32_t b = ((fg & 255) * a + (bg & 255) * (255 - a)) / 255;
    return r << 16 | g << 8 | b;
}

// n bytes of s with the top of the line at y, blended onto bg
static void draw_title(int x, int y, const char *s, size_t n, uint32_t fg, uint32_t bg)
{
    if (font_state != 1)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "%.*s", (int)n, s);
        draw_text(x, y - 2, buf, screen.width, fg);
        return;
    }
    s = title_order(s, &n);
    for (const char *end = s + strnlen(s, n); s < end;)
    {
        int c = glyph_of(&s, end);
        for (int r = 0; r < title_glyphs[c].h; r++)
            for (int k = 0; k < title_glyphs[c].w; k++)
            {
                unsigned a = title_glyphs[c].alpha[r * title_glyphs[c].w + k];
                int gx = x + title_glyphs[c].xo + k, gy = y + title_ascent + title_glyphs[c].yo + r;
                if (a && gx >= xlo && gx < xhi && gy >= lo && gy < hi)
                    back[gy * screen.width + gx] = mix(bg, fg, a);
            }
        x += title_glyphs[c].adv;
    }
}

// how far row i (0: the outermost) of a corner of radius r is cut in
static int corner_inset(int r, int i)
{
    if (i >= r)
        return 0;
    double d = r - i - 0.5;
    int in = 0;
    while (in < r && (r - in - 0.5) * (r - in - 0.5) + d * d > (double)r * r)
        in++;
    return in;
}

// a rectangle with its top (top) and bottom (bottom) corners rounded to radius r
// shortcut: corners are cut, not blended: an anti-aliased edge needs the colour under it, which is being drawn over
static void fill_round(int x0, int y0, int x1, int y1, int r, bool top, bool bottom, uint32_t colour)
{
    for (int y = y0; y < y1; y++)
    {
        int in = top && y - y0 < r ? corner_inset(r, y - y0) : bottom && y1 - 1 - y < r ? corner_inset(r, y1 - 1 - y) : 0;
        fill(x0 + in, y, x1 - in, y + 1, colour);
    }
}

static void fill_circle(int cx, int cy, int d, uint32_t colour)
{
    fill_round(cx - d / 2, cy - d / 2, cx - d / 2 + d, cy - d / 2 + d, d / 2, true, true, colour);
}

// c's picture, clipped, at its place on the screen
static void draw_picture(struct client *c)
{
    int right = c->x + (int)c->w;
    int x0 = c->x < xlo ? xlo : c->x, x1 = right > xhi ? xhi : right;
    int y0 = c->y < lo ? lo : c->y, y1 = c->y + (int)c->h > hi ? hi : c->y + (int)c->h;
    for (int y = y0; y < y1 && x0 < x1; y++)
        memcpy(&back[y * screen.width + x0], &c->frame[(y - c->y) * c->w + (x0 - c->x)], (x1 - x0) * 4);
}

// the centres of a window's three controls (close, minimize, maximize) and the bar's middle
static int control_x(const struct client *c, int i)
{
    return c->x - 1 + SC(THEME_CONTROL_X0) + i * SC(THEME_CONTROL_STEP);
}

static int bar_mid(const struct client *c)
{
    return c->y - BAR + SC(THEME_TITLE_H) / 2;
}

// which control of c is at (x, y): 0 close, 1 minimize, 2 maximize, -1 none
static int control_at(const struct client *c, int x, int y)
{
    for (int i = 0; i < 3; i++)
        if (abs(x - control_x(c, i)) <= SC(THEME_CONTROL_HIT) / 2 && abs(y - bar_mid(c)) <= SC(THEME_CONTROL_HIT) / 2)
            return i;
    return -1;
}

static void draw_window(struct client *c, bool top)
{
    int left = c->x - 1, right = c->x + (int)c->w + 1, ytop = c->y - BAR - 1, ybot = c->y + (int)c->h + 1;
    uint32_t bar = top ? theme->title_focused : theme->title_unfocused;
    // the outline, the bar inside it with the line under it, then the picture
    // shortcut: only the top corners are round; rounding the bottom ones would hide the program's corner pixels
    fill_round(left, ytop, right, ybot, SC(THEME_RADIUS_WINDOW), true, false, theme->outline);
    fill_round(left + 1, ytop + 1, right - 1, c->y - 1, SC(THEME_RADIUS_WINDOW) - 1, true, false, bar);
    fill(c->x, c->y - 1, c->x + (int)c->w, c->y, theme->title_line);
    draw_picture(c);

    bool hover = hover_controls == (int)(c - clients);
    const uint32_t on[3] = { theme->close, theme->minimize, theme->maximize };
    const uint32_t glyph[3] = { theme->close_glyph, theme->minimize_glyph, theme->maximize_glyph };
    for (int i = 0; i < 3; i++)
    {
        int cx = control_x(c, i), cy = bar_mid(c);
        fill_circle(cx, cy, SC(THEME_CONTROL_D), top || hover ? on[i] : theme->control_off);
        if (!hover)
            continue;
        if (i == 0) // ×
            for (int k = -3; k <= 3; k++)
            {
                fill(cx + k, cy + k, cx + k + 1, cy + k + 1, glyph[i]);
                fill(cx + k, cy - k, cx + k + 1, cy - k + 1, glyph[i]);
            }
        fill(cx - 3, cy, cx + 4, cy + 1, glyph[i]); // – (and +'s bar; × gets its middle again)
        if (i == 2)
            fill(cx, cy - 3, cx + 1, cy + 4, glyph[i]);
    }

    // the title, centred on the window with room kept for the controls, cut with "..." if too long
    title_font_ready(); // else the bitmap font
    {
        size_t n = strlen(c->title);
        int room = right - left - 2 * SC(THEME_TITLE_RESERVE);
        bool cut = false;
        while (n > 0 && title_width(c->title, n) + (cut ? title_width("...", 3) : 0) > room)
            do n--; while (cut = true, n > 0 && (c->title[n] & 0xC0) == 0x80);
        int w = title_width(c->title, n) + (cut ? title_width("...", 3) : 0);
        int x = left + (right - left - w) / 2, y = c->y - BAR + (SC(THEME_TITLE_H) - SC(16)) / 2 + 1;
        uint32_t fg = top ? theme->text_strong : theme->text_muted;
        if (room > 0)
        {
            draw_title(x, y, c->title, n, fg, bar);
            if (cut)
                draw_title(x + title_width(c->title, n), y, "...", 3, fg, bar);
        }
    }
}

static void draw_pointer(void)
{
    if (hw_cursor)
        return;
    const char *const *rows = shapes[shape].rows;
    int hx = shapes[shape].hx, hy = shapes[shape].hy;
    bool outline = shapes[shape].outline;
    if (outline)
        for (int r = 0; rows[r]; r++)
            for (int i = 0; rows[r][i]; i++)
                if (rows[r][i] == 'X')
                    fill(px - hx + i - 1, py - hy + r - 1, px - hx + i + 2, py - hy + r + 2, 0xFFFFFF);
    for (int r = 0; rows[r]; r++)
        for (int i = 0; rows[r][i]; i++)
            if (rows[r][i] == 'X' || (rows[r][i] == '.' && !outline))
                fill(px - hx + i, py - hy + r, px - hx + i + 1, py - hy + r + 1, rows[r][i] == 'X' ? 0 : 0xFFFFFF);
}

// draws the rectangle [xlo, xhi) x [lo, hi) into back
static void compose(void)
{
    // the highest window that covers all of it hides the desktop and the windows below
    int first = norder - 1;
    for (; first >= 0; first--)
    {
        struct client *c = &clients[order[first]];
        if (c->x <= xlo && c->y <= lo && c->x + (int)c->w >= xhi && c->y + (int)c->h >= hi)
            break;
    }
    if (first >= 0 && !locked)
        ;
    else if (wall_px && !locked)
        for (int y = lo; y < hi; y++)
            memcpy(&back[y * screen.width + xlo], &wall_px[y * screen.width + xlo], (size_t)(xhi - xlo) * 4);
    else
        fill(xlo, lo, xhi, hi, locked ? 0x000000 : wallpaper);
    for (int i = first < 0 ? 0 : first; !locked && i < norder; i++)
    {
        struct client *c = &clients[order[i]];
        if (c->x - 1 < xhi && c->x + (int)c->w + 1 > xlo && c->y - BAR - 1 < hi && c->y + (int)c->h + 1 > lo)
            draw_window(c, i == norder - 1);
    }
    if (!locked && panel_idx >= 0 && clients[panel_idx].w > 0)
        draw_picture(&clients[panel_idx]);
    if (dock_shown())
        draw_picture(&clients[dock_idx]);
    if (!locked && popup_idx >= 0 && clients[popup_idx].w > 0)
    {
        struct client *p = &clients[popup_idx];
        fill(p->x - 1, p->y - 1, p->x + (int)p->w + 1, p->y + (int)p->h + 1, theme->outline);
        draw_picture(p);
    }
    if (ime_visible()) // M39b: the input method's candidates
    {
        struct client *m = &clients[ime_idx];
        fill(m->x - 1, m->y - 1, m->x + (int)m->w + 1, m->y + (int)m->h + 1, theme->outline);
        draw_picture(m);
    }
    if (locked && lock_idx >= 0 && clients[lock_idx].w > 0)
        draw_picture(&clients[lock_idx]);
    if (note[0] && !locked)
    {
        int w = (int)strlen(note) * 8 + 16, x = (int)screen.width - w - 10, y = top_edge() + 8;
        fill_round(x - 1, y - 1, x + w + 1, y + 27, THEME_RADIUS_MENU, true, true, theme->outline);
        fill_round(x, y, x + w, y + 26, THEME_RADIUS_MENU - 1, true, true, theme->menu);
        draw_text(x + 8, y + 5, note, x + w, theme->text);
    }
    if (drag_src >= 0 && !locked) // the label of what is being dragged, by the pointer
    {
        int len = (int)strlen(drag_label) * 8;
        fill(px + 10, py + 10, px + 14 + len, py + 30, theme->menu);
        draw_text(px + 12, py + 12, drag_label, screen.width, theme->text);
    }
    draw_pointer();
}

static void redraw(void)
{
    int n = ndamage;
    ndamage = 0;
    for (int i = 0; i < n; i++)
    {
        xlo = damage[i].x0, xhi = damage[i].x1 > (int)screen.width ? (int)screen.width : damage[i].x1;
        lo = damage[i].y0, hi = damage[i].y1 > (int)screen.height ? (int)screen.height : damage[i].y1; // the mode may be smaller now
        if (xlo >= xhi || lo >= hi)
            continue;
        compose();
        if (screen.pitch == screen.width * 4 && 2 * (xhi - xlo) > (int)screen.width) // a wide one: whole rows in one write
        {
            lseek(fb, (off_t)lo * screen.pitch, SEEK_SET);
            write(fb, &back[lo * screen.width], (size_t)(hi - lo) * screen.pitch);
            continue;
        }
        for (int y = lo; y < hi; y++) // devices have no pwrite
        {
            lseek(fb, (off_t)y * screen.pitch + xlo * 4, SEEK_SET);
            write(fb, &back[y * screen.width + xlo], (size_t)(xhi - xlo) * 4);
        }
    }
}

// M32b: a notification for four seconds; the main loop takes it down
static long long now_ms(void);
static void show_note(const char *text)
{
    snprintf(note, sizeof(note), "%s", text);
    note_until = now_ms() + 4000;
    reader_send(READER_THEN, note);
    dirty(top_edge() + 7, top_edge() + 36);
}

// ---- clients ----

static void send_event(struct client *c, uint32_t type, int a, int b, int d, const char *text)
{
    struct wm_event e = { .type = type, .a = a, .b = b, .c = d };
    if (text)
        snprintf(e.text, sizeof(e.text), "%s", text);
    write(c->events, &e, sizeof(e)); // full: it isn't reading, so it loses the event
}

static void tell(struct client *c, uint32_t type, int a, int b, int d)
{
    send_event(c, type, a, b, d, NULL);
}

// tells the panel about window idx: open (or changed), or gone
static void tell_panel(int idx, bool open)
{
    if (panel_idx < 0 || clients[panel_idx].pid == 0 || idx == panel_idx)
        return;
    if (open)
        send_event(&clients[panel_idx], WM_APP, idx, 0, 0, clients[idx].app);
    send_event(&clients[panel_idx], WM_WINDOW, idx, open ? (clients[idx].minimized ? 2 : 1) : 0, idx == focused, clients[idx].title);
}

// M37b: the panel shows window idx's menus (-1: none)
static void show_menus(int idx)
{
    menus_shown = idx;
    if (panel_idx < 0 || clients[panel_idx].pid == 0)
        return;
    send_event(&clients[panel_idx], WM_MENU, -1, idx, 0, NULL);
    for (int i = 0; idx >= 0 && i < clients[idx].nmenus; i++)
        send_event(&clients[panel_idx], WM_MENU, i, idx, 0, clients[idx].menus[i]);
}

// tells the window that lost the top, and the one that got it (WM_FOCUS)
static void update_focus(void)
{
    int t = norder > 0 ? order[norder - 1] : -1;
    if (t == focused)
        return;
    int old = focused;
    if (old >= 0 && clients[old].pid != 0)
        tell(&clients[old], WM_FOCUS, 0, 0, 0);
    focused = t;
    if (t >= 0)
        tell(&clients[t], WM_FOCUS, 1, 0, 0);
    if (old >= 0 && clients[old].pid != 0)
        tell_panel(old, true);
    if (t >= 0)
        tell_panel(t, true);
    if (t < 0 || (!clients[t].popup && !clients[t].lock)) // a menu that opens keeps the menus of the window under it
        show_menus(t);
}

static void raise_window(int idx)
{
    if (locked && idx != lock_idx)
        return; // M32c: nothing comes up over the lock screen
    clients[idx].minimized = false;
    dirty_window(&clients[idx]);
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
        dirty_window(c);
    c->nmenus = 0;
    if (menus_shown == idx)
        show_menus(-1);
    int j = 0;
    for (int i = 0; i < norder; i++)
        if (order[i] != idx)
            order[j++] = order[i];
    if (j < norder)
        dirty(0, screen.height); // a new top window
    norder = j;
    if (dragging == idx)
        dragging = -1;
    if (sizing == idx)
        sizing = -1;
    if (bar_click_idx == idx)
        bar_click_idx = -1;
    if (grab == idx)
        grab = -1;
    if (pointer_in == idx)
        pointer_in = -1;
    close(c->events);
    close(c->requests);
    close(c->acks);
    munmap(c->pixels, c->size);
    free(c->frame);
    c->pid = 0;
    c->w = 0;
    c->lock = false;
    c->popup = false;
    if (idx == popup_idx)
    {
        popup_idx = -1;
        dirty(0, screen.height);
    }
    if (idx == drag_src)
        drag_src = -1;
    if (idx == lock_idx)
    {
        lock_idx = -1; // it exited without WM_REQ_UNLOCK (it was killed): still locked, start another
        relock = locked;
        dirty(0, screen.height);
    }
    if (idx == ime_idx) // M39b: the input method is gone: off
    {
        ime_dirty();
        ime_idx = -1;
        ime_on = ime_shown = false;
        if (panel_idx >= 0)
            tell(&clients[panel_idx], WM_IME, 0, 0, 0);
    }
    else if (idx == panel_idx || idx == dock_idx)
    {
        panel_idx = idx == panel_idx ? -1 : panel_idx;
        dock_idx = idx == dock_idx ? -1 : dock_idx;
        dirty(0, screen.height);
    }
    else
        tell_panel(idx, false);
    update_focus(); // after pid = 0: a window that is gone is told nothing
}

static void update_cursor(void);

// hides a window: it leaves the stack (so another one gets the keys) but its program keeps running
static void minimize_window(int idx)
{
    struct client *c = &clients[idx];
    if (c->minimized || c->panel || c->w == 0)
        return;
    dirty_window(c);
    int j = 0;
    for (int i = 0; i < norder; i++)
        if (order[i] != idx)
            order[j++] = order[i];
    norder = j;
    c->minimized = true;
    if (dragging == idx)
        dragging = -1;
    if (sizing == idx)
        sizing = -1;
    if (grab == idx)
        grab = -1;
    dirty(0, screen.height);
    update_focus();
    tell_panel(idx, true);
    update_cursor();
}

// fills the screen below the panel, or goes back; the program is asked to draw at the new size
static void maximize(int idx, bool on)
{
    struct client *c = &clients[idx];
    if (c->panel || c->w == 0 || c->maximized == on)
        return;
    dirty_window(c);
    c->maximized = on;
    if (on)
    {
        c->sx = c->x; c->sy = c->y; c->sw = c->w; c->sh = c->h;
        c->x = 0;
        c->y = top_edge() + BAR;
        tell(c, WM_RESIZE, screen.width, bottom_edge() - c->y, 0);
    }
    else
    {
        c->x = c->sx;
        c->y = c->sy;
        tell(c, WM_RESIZE, c->sw, c->sh, 0);
    }
    dirty_window(c);
    update_cursor();
}

// a window's buffer and pipes: the program's ends go in fds[] (pixels, events, requests, acks), ours
// in clients[idx], whose pid is -1 (a window of a program that wm doesn't wait for) until spawn says
static int open_channel(int idx, int fds[4])
{
    struct client *c = &clients[idx];
    int ev[2], rq[2], ak[2];
    size_t size = (size_t)max_w * max_h * 4; // whatever mode the screen is in
    int shm = RAW1(SYS_SHM, size);
    // shortcut: what failed halfway stays open; wm opens few windows, and they are the user's own
    if (shm < 0 || pipe2(ev, O_CLOEXEC) < 0 || pipe2(rq, O_CLOEXEC) < 0 || pipe2(ak, O_CLOEXEC) < 0)
        return -1;
    fcntl(shm, F_SETFD, FD_CLOEXEC);
    uint32_t *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0);
    if (pixels == MAP_FAILED)
        return -1;
    fcntl(ev[1], F_SETFL, O_NONBLOCK);
    fcntl(rq[0], F_SETFL, O_NONBLOCK);
    fcntl(ak[1], F_SETFL, O_NONBLOCK); // a client that doesn't read its acks only loses them
    *c = (struct client){ .pid = -1, .events = ev[1], .requests = rq[0], .acks = ak[1], .pixels = pixels, .size = size,
                          .x = 40 + 30 * idx, .y = 40 + BAR + 30 * idx };
    snprintf(c->title, sizeof(c->title), "window");
    fds[0] = shm;
    fds[1] = ev[0];
    fds[2] = rq[1];
    fds[3] = ak[0];
    return 0;
}

// starts argv (NULL-terminated) with a window buffer; -1 on failure
static int spawn(int idx, char **argv)
{
    int fds[4];
    if (open_channel(idx, fds) < 0)
        return -1;
    int pid = fork();
    if (pid == 0)
    {
        // out of the way first, so no dup2 below overwrites one we still need
        int moved[4];
        for (int i = 0; i < 4; i++)
            moved[i] = fcntl(fds[i], F_DUPFD, 10);
        for (int i = 0; i < 4; i++)
            if (moved[i] < 0 || dup2(moved[i], WM_FD_PIXELS + i) < 0)
                _exit(126);
        for (int i = 0; i < 4; i++)
            close(moved[i]);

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
    for (int i = 0; i < 4; i++)
        close(fds[i]);
    struct client *c = &clients[idx];
    if (pid < 0)
    {
        close(c->events);
        close(c->requests);
        close(c->acks);
        munmap(c->pixels, c->size);
        c->pid = 0;
        return -1;
    }
    c->pid = pid;
    const char *name = strrchr(argv[0], '/');
    snprintf(c->title, sizeof(c->title), "%s", name ? name + 1 : argv[0]);
    snprintf(c->app, sizeof(c->app), "%s", c->title);
    return 0;
}

// the listening socket for more windows (M28c): its path is in $WM_SOCKET for the programs
static int listener = -1;
static char socket_path[48];

// one descriptor with a byte (SCM_RIGHTS)
static int send_fd(int s, int fd)
{
    char byte = 'F';
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
    memset(&u, 0, sizeof(u));
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
    struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(h), &fd, sizeof(int));
    return sendmsg(s, &msg, 0) == 1 ? 0 : -1;
}

// a program connected: it gets the four descriptors of a new window (wm_open_window), or nothing if
// there are too many
static void accept_window(void)
{
    int conn = accept(listener, NULL, NULL);
    if (conn < 0)
        return;
    for (int idx = 0; idx < MAX_CLIENTS; idx++)
        if (clients[idx].pid == 0)
        {
            int fds[4];
            if (open_channel(idx, fds) < 0)
                break;
            bool ok = true;
            for (int i = 0; i < 4; i++)
                ok = ok && send_fd(conn, fds[i]) == 0;
            for (int i = 0; i < 4; i++)
                close(fds[i]);
            if (!ok)
                forget(idx);
            break;
        }
    close(conn);
}

// WM_REQ_SPAWN: a program named by a line of words
static int spawn_line(const char *line)
{
    static char copy[64];
    char *argv[MAX_WORDS + 1];
    int n = 0;
    snprintf(copy, sizeof(copy), "%s", line);
    for (char *p = strtok(copy, " "); p && n < MAX_WORDS; p = strtok(NULL, " "))
        argv[n++] = p;
    argv[n] = NULL;
    if (n == 0)
        return -1;
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].pid == 0)
        {
            if (spawn(i, argv) < 0)
            {
                fprintf(stderr, "wm: cannot start %s\n", argv[0]);
                return -1;
            }
            return i;
        }
    fprintf(stderr, "wm: too many programs\n");
    return -1;
}

// M32c: the lock screen is `lock`, started by wm (so nothing else can claim the part); false if it can't start
static bool start_lock(void)
{
    if (popup_idx >= 0)
        tell(&clients[popup_idx], WM_CLOSE, 0, 0, 0);
    drag_src = -1;
    int idx = spawn_line("lock");
    if (idx < 0)
        return false;
    lock_idx = idx;
    clients[idx].lock = true;
    locked = true;
    dirty(0, screen.height);
    return true;
}

// where a window's picture goes the first time it is shown: the middle of the screen if it is the
// only one, else a step below the one before
static void place(struct client *c)
{
    if (c->popup)
    {
        c->x = px + (int)c->w > (int)screen.width ? (int)screen.width - (int)c->w : px;
        c->y = py + (int)c->h > (int)screen.height ? (int)screen.height - (int)c->h : py;
        c->x = c->x < 0 ? 0 : c->x;
        c->y = c->y < 0 ? 0 : c->y;
        return;
    }
    if (c->lock)
    {
        c->x = ((int)screen.width - (int)c->w) / 2;
        c->y = ((int)screen.height - (int)c->h) / 2;
        return;
    }
    int edge = top_edge() + BAR;
    if (norder == 0)
    {
        c->x = ((int)screen.width - (int)c->w) / 2;
        c->y = edge + (bottom_edge() - edge - (int)c->h) / 2;
    }
    else
    {
        c->x = 40 + 30 * (norder % 8);
        c->y = edge + 20 + 30 * (norder % 8);
    }
    if (c->x < 0)
        c->x = 0;
    if (c->y < edge)
        c->y = edge;
}

// ---- the input method (M39b) ----
static bool ime_visible(void)
{
    return !locked && ime_on && ime_shown && ime_idx >= 0 && clients[ime_idx].w > 0;
}

static void ime_dirty(void) // where the candidates are, with their outline
{
    if (ime_idx >= 0)
        dirty_rect(clients[ime_idx].x - 1, clients[ime_idx].y - 1, clients[ime_idx].x + (int)clients[ime_idx].w + 1, clients[ime_idx].y + (int)clients[ime_idx].h + 1);
}

// the candidates go under the caret of the window with the keys, or above it when there is no room
static void ime_place(void)
{
    if (ime_idx < 0)
        return;
    struct client *m = &clients[ime_idx];
    ime_dirty();
    int x = ((int)screen.width - (int)m->w) / 2, y = (int)screen.height / 2, h = 0;
    if (top() >= 0)
    {
        struct client *t = &clients[top()];
        x = t->x + t->caret_x;
        y = t->y + t->caret_y + t->caret_h + 2;
        h = t->caret_h;
    }
    if (y + (int)m->h > (int)screen.height)
        y -= (int)m->h + h + 4;
    m->x = x + (int)m->w > (int)screen.width ? (int)screen.width - (int)m->w : x < 0 ? 0 : x;
    m->y = y < 0 ? 0 : y;
    ime_dirty();
}

static void ime_set(bool on)
{
    if (ime_idx < 0 || on == ime_on)
        return;
    ime_on = on;
    tell(&clients[ime_idx], WM_IME, on, 0, 0);
    if (panel_idx >= 0)
        tell(&clients[panel_idx], WM_IME, on, 0, 0);
    if (!on && top() >= 0)
        send_event(&clients[top()], WM_PREEDIT, 0, 0, 0, "");
    ime_place();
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
        if (first && !c->panel)
            place(c);
        if (c->dock && !same) // centred at the bottom, whatever its size
        {
            c->x = ((int)screen.width - (int)c->w) / 2;
            c->y = (int)screen.height - (int)c->h - DOCK_GAP;
            dirty(0, screen.height); // the work area changed
        }
        if (same)
            dirty_rect(c->x, c->y + (int)y0, c->x + (int)c->w, c->y + (int)y1);
        else
            dirty_window(c);
        if (c->ime)
            ime_place();
        if (first && c->panel && !c->ime)
            for (int i = 0; i < norder; i++) // a panel that comes late: the windows that are there
                tell_panel(order[i], true);
        else if (first && !c->popup && !c->ime)
        {
            raise_window(idx);
            tell_panel(idx, true);
        }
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
            r.text[sizeof(r.text) - 1] = '\0'; // a client's string may lack the NUL
            switch (r.type)
            {
            case WM_REQ_PRESENT:
                present(idx, &r);
                break;
            case WM_REQ_TITLE:
                snprintf(c->title, sizeof(c->title), "%s", r.text);
                if (c->w > 0 && !c->panel)
                {
                    dirty_bar(c);
                    tell_panel(idx, true);
                }
                break;
            case WM_REQ_PANEL:
                if (panel_idx < 0 && c->w == 0)
                {
                    panel_idx = idx;
                    c->panel = true;
                    c->x = c->y = 0;
                }
                break;
            case WM_REQ_SPAWN:
                spawn_line(r.text);
                break;
            case WM_REQ_RAISE:
                if (is_shell(idx) && r.width < MAX_CLIENTS && clients[r.width].pid != 0 && clients[r.width].w > 0
                    && !clients[r.width].panel)
                    raise_window(r.width);
                break;
            case WM_REQ_CURSOR:
                c->cursor = r.width <= WM_CURSOR_TEXT ? (int)r.width : 0;
                update_cursor();
                break;
            case WM_REQ_MAXIMIZE:
                maximize(idx, r.width != 0);
                break;
            case WM_REQ_MINIMIZE:
                if (is_shell(idx) && r.width < MAX_CLIENTS && clients[r.width].pid != 0)
                    minimize_window(r.width);
                break;
            case WM_REQ_KILL: // M37b: Force quit; wm notices the death as for any program that exits
                if (is_shell(idx) && r.width < MAX_CLIENTS && clients[r.width].pid > 0 && !clients[r.width].panel
                    && !clients[r.width].lock)
                    kill(clients[r.width].pid, SIGKILL);
                break;
            case WM_REQ_LOCK:
                if (idx == panel_idx && !locked)
                    start_lock();
                break;
            case WM_REQ_RESOLUTION:
                set_resolution(r.text);
                break;
            case WM_REQ_LAYOUT:
                if (layout_find(r.text) >= 0)
                    layout = layout_find(r.text);
                break;
            case WM_REQ_NOTIFY:
                show_note(r.text);
                break;
            case WM_REQ_POPUP:
                if (c->w == 0 && !c->panel && !c->lock && idx != popup_idx)
                {
                    if (popup_idx >= 0)
                        tell(&clients[popup_idx], WM_CLOSE, 0, 0, 0);
                    popup_idx = idx;
                    c->popup = true;
                }
                break;
            case WM_REQ_DRAG:
                if (grab == idx && (buttons & 1) && !locked) // only while its left button is down
                {
                    drag_src = idx;
                    snprintf(drag_label, sizeof(drag_label), "%s", r.text);
                    dirty_pointer(px, py);
                }
                break;
            case WM_REQ_UNLOCK:
                if (idx == lock_idx && locked)
                {
                    locked = false;
                    lock_idx = -1;
                    c->lock = false;
                    dirty(0, screen.height);
                }
                break;
            case WM_REQ_QUIT: // the windows are asked to close; the main loop ends wm when they have
                if (idx == panel_idx)
                {
                    exit_status = (int)r.width;
                    quit_deadline = now_ms() + 30000;
                    for (int i = 0; i < MAX_CLIENTS; i++)
                        if (clients[i].pid > 0 && !clients[i].panel && !clients[i].lock)
                            tell(&clients[i], WM_CLOSE, 0, 0, 0);
                }
                break;
            case WM_REQ_DOCK: // M37c
                if (dock_idx < 0 && c->w == 0 && !c->panel && !c->popup && !c->lock)
                {
                    dock_idx = idx;
                    c->panel = c->dock = true;
                    dock_autohide = r.width != 0;
                }
                else if (idx == dock_idx && dock_autohide != (r.width != 0))
                {
                    dock_autohide = r.width != 0;
                    dirty(0, screen.height);
                }
                break;
            case WM_REQ_APP:
                snprintf(c->app, sizeof(c->app), "%s", r.text);
                if (c->w > 0 && !c->panel && !c->popup)
                    tell_panel(idx, true);
                break;
            case WM_REQ_RELOAD: // M37d: the settings changed: wm's own, then every window's
                read_settings();
                for (int i = 0; i < MAX_CLIENTS; i++)
                    if (clients[i].pid != 0)
                        tell(&clients[i], WM_RELOAD, 0, 0, 0);
                break;
            case WM_REQ_CLOSE: // M37c: the dock's Quit
                if (is_shell(idx) && r.width < MAX_CLIENTS && clients[r.width].pid != 0 && !clients[r.width].panel)
                    tell(&clients[r.width], WM_CLOSE, 0, 0, 0);
                break;
            case WM_REQ_MENU:
                if (r.y0 == 1)
                    c->nmenus = 0;
                if (r.height == (uint32_t)c->nmenus && c->nmenus < 32)
                {
                    snprintf(c->menus[c->nmenus], sizeof(c->menus[0]), "%s", r.text);
                    if (menus_shown == idx && panel_idx >= 0)
                        send_event(&clients[panel_idx], WM_MENU, c->nmenus, idx, 0, c->menus[c->nmenus]);
                    c->nmenus++;
                }
                else if (r.y0 == 1 && menus_shown == idx)
                    show_menus(idx);
                break;
            case WM_REQ_IME: // M39b
                if (ime_idx < 0 && c->w == 0 && !c->panel && !c->popup && !c->lock)
                {
                    ime_idx = idx;
                    c->panel = c->ime = true;
                }
                if (idx == ime_idx)
                {
                    ime_dirty();
                    ime_shown = r.width != 0;
                    ime_place();
                }
                break;
            case WM_REQ_IME_PREEDIT:
            case WM_REQ_IME_COMMIT:
                if (idx == ime_idx && top() >= 0)
                    send_event(&clients[top()], r.type == WM_REQ_IME_COMMIT ? WM_KEY : WM_PREEDIT, 0, 1, 1, r.text);
                break;
            case WM_REQ_IME_KEY:
                if (idx == ime_idx && top() >= 0)
                    send_event(&clients[top()], WM_KEY, (int)r.width, 1, 1, r.text);
                break;
            case WM_REQ_IME_TOGGLE:
                ime_set(r.width == 2 ? !ime_on : r.width != 0);
                break;
            case WM_REQ_CARET:
                c->caret_x = (int)r.width, c->caret_y = (int)r.height, c->caret_h = (int)r.y0;
                if (idx == top() && ime_visible())
                    ime_place();
                break;
            case WM_REQ_MENU_PICK:
                if (idx == panel_idx && r.width < MAX_CLIENTS && clients[r.width].pid > 0 && r.height < (uint32_t)clients[r.width].nmenus)
                    tell(&clients[r.width], WM_MENU, (int)r.height, 0, 1);
                break;
            default:
                break; // a request from a newer client: ignored (and not acked)
            }
        }
        c->npartial = have - done;
        memcpy(c->partial, buf + done, c->npartial);
        if (clients[idx].pid == 0)
            return;
    }
}

// ---- input ----

static int top(void)
{
    if (locked)
        return lock_idx; // M32c: -1 while it is being restarted: the keys go nowhere
    return norder > 0 ? order[norder - 1] : -1;
}

// the panel or the dock under the pointer, or -1
static int shell_at(int x, int y)
{
    if (locked)
        return -1;
    if (panel_idx >= 0 && clients[panel_idx].w > 0 && x < (int)clients[panel_idx].w && y < (int)clients[panel_idx].h)
        return panel_idx;
    if (dock_shown())
    {
        struct client *c = &clients[dock_idx];
        if (x >= c->x && x < c->x + (int)c->w && y >= c->y && y < c->y + (int)c->h)
            return dock_idx;
    }
    return -1;
}

static bool in_picture(struct client *c, int x, int y)
{
    return x >= c->x && x < c->x + (int)c->w && y >= c->y && y < c->y + (int)c->h;
}

// the topmost window whose frame (bar, borders or picture) holds the pointer, or -1
static int window_at(int x, int y)
{
    if (locked)
        return lock_idx >= 0 && in_picture(&clients[lock_idx], x, y) ? lock_idx : -1;
    for (int i = norder - 1; i >= 0; i--)
    {
        struct client *c = &clients[order[i]];
        if (x >= c->x - BORDER && x < c->x + (int)c->w + BORDER && y >= c->y - BAR && y < c->y + (int)c->h + BORDER)
            return order[i];
    }
    return -1;
}

// what the frame under the pointer is for: 1 right edge, 2 bottom, 3 both (a corner), 0 neither
static int edge_at(struct client *c, int x, int y)
{
    if (c->maximized || y < c->y || in_picture(c, x, y))
        return 0;
    return (x >= c->x + (int)c->w ? 1 : 0) | (y >= c->y + (int)c->h ? 2 : 0);
}

static int cursor_wanted(void)
{
    if (sizing >= 0)
        return sizing_mode == 1 ? SHAPE_WE : sizing_mode == 2 ? SHAPE_NS : SHAPE_NWSE;
    if (dragging >= 0)
        return SHAPE_ARROW;
    if (shell_at(px, py) >= 0)
        return clients[shell_at(px, py)].cursor;
    int t = window_at(px, py);
    if (t < 0)
        return SHAPE_ARROW;
    if (in_picture(&clients[t], px, py))
        return clients[t].cursor;
    int mode = edge_at(&clients[t], px, py);
    return mode == 1 ? SHAPE_WE : mode == 2 ? SHAPE_NS : mode == 3 ? SHAPE_NWSE : SHAPE_ARROW;
}

// the shape as the host's 64x64 ARGB pointer: X black with a white outline (the arrow has its own white)
static bool upload_cursor(int which)
{
    static int32_t image[2 + 64 * 64];
    uint32_t *pixels = (uint32_t *)&image[2];
    memset(image, 0, sizeof(image));
    const char *const *rows = shapes[which].rows;
    image[0] = shapes[which].hx;
    image[1] = shapes[which].hy;
    for (int pass = 0; pass < 2; pass++)
        for (int r = 0; rows[r] && r < 62; r++)
            for (int i = 0; rows[r][i] && i < 62; i++)
            {
                char ch = rows[r][i];
                if (pass == 0 && shapes[which].outline && ch == 'X')
                {
                    for (int dy = 0; dy < 3; dy++)
                        for (int dx = 0; dx < 3; dx++)
                            pixels[(r + dy) * 64 + i + dx] = 0xFFFFFFFF; // the pixel's own place is at +1, +1: see below
                }
                else if (pass == 1 && (ch == 'X' || (ch == '.' && !shapes[which].outline)))
                    pixels[(r + 1) * 64 + i + 1] = ch == 'X' ? 0xFF000000 : 0xFFFFFFFF;
            }
    image[0] += 1; // everything is drawn one pixel in, to leave room for the outline
    image[1] += 1;
    return write(cursorfd, image, sizeof(image)) == (ssize_t)sizeof(image);
}

static void update_cursor(void)
{
    int want = cursor_wanted();
    if (want != shape)
    {
        if (!hw_cursor)
            dirty_pointer(px, py);
        shape = want;
        if (hw_cursor && !upload_cursor(want))
        {
            hw_cursor = false; // the device stopped taking images: draw it ourselves
            dirty(0, screen.height);
        }
    }
}

// the host's pointer to the pointer's place
static void move_hw_cursor(void)
{
    int32_t v[3] = { px, py, 1 };
    if (hw_cursor && write(cursorfd, v, sizeof(v)) != (ssize_t)sizeof(v))
    {
        hw_cursor = false;
        dirty(0, screen.height);
    }
}

// WM_REQ_RESOLUTION: asks the kernel, then tells everyone
static void set_resolution(const char *mode)
{
    int fd = open("/dev/fbmode", O_WRONLY);
    if (fd < 0)
        return;
    int r = write(fd, mode, strlen(mode));
    close(fd);
    int info = open("/dev/fbinfo", O_RDONLY);
    if (r < 0 || info < 0 || read(info, &screen, sizeof(screen)) != sizeof(screen))
    {
        if (info >= 0)
            close(info);
        return;
    }
    close(info);
    px = px >= (int)screen.width ? (int)screen.width - 1 : px;
    py = py >= (int)screen.height ? (int)screen.height - 1 : py;
    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        struct client *c = &clients[i];
        if (c->pid == 0 || c->w == 0)
            continue;
        if (c->dock)
        {
            c->x = ((int)screen.width - (int)c->w) / 2;
            c->y = (int)screen.height - (int)c->h - DOCK_GAP;
        }
        else if (c->panel)
            tell(c, WM_RESIZE, screen.width, c->h, 0);
        else if (c->maximized)
            tell(c, WM_RESIZE, screen.width, bottom_edge() - top_edge() - BAR, 0);
        else
        {
            if (c->x + (int)c->w > (int)screen.width)
                c->x = (int)screen.width - (int)c->w;
            if (c->x < 0)
                c->x = 0;
            if (c->y + (int)c->h > (int)screen.height)
                c->y = (int)screen.height - (int)c->h;
            if (c->y < top_edge() + BAR)
                c->y = top_edge() + BAR;
        }
    }
    dirty(0, screen.height);
    move_hw_cursor();
}

static void pointer_moved(int old_x, int old_y)
{
    int w = dragging < 0 && sizing < 0 && !locked ? window_at(px, py) : -1;
    int h = w >= 0 && py < clients[w].y && px >= control_x(&clients[w], 0) - SC(THEME_CONTROL_HIT) / 2
            && px <= control_x(&clients[w], 2) + SC(THEME_CONTROL_HIT) / 2 && abs(py - bar_mid(&clients[w])) <= SC(THEME_CONTROL_HIT) / 2 ? w : -1;
    if (h != hover_controls)
    {
        if (hover_controls >= 0 && clients[hover_controls].pid != 0)
            dirty_bar(&clients[hover_controls]);
        if (h >= 0)
            dirty_bar(&clients[h]);
        hover_controls = h;
    }
    if (drag_src >= 0 || !hw_cursor) // the label follows the pointer
    {
        dirty_pointer(old_x, old_y);
        dirty_pointer(px, py);
    }
    if (sizing >= 0)
    {
        struct client *c = &clients[sizing];
        int nw = (int)size_w + (sizing_mode & 1 ? px - size_px : 0), nh = (int)size_h + (sizing_mode & 2 ? py - size_py : 0);
        nw = nw < THEME_MIN_W ? THEME_MIN_W : nw > (int)screen.width ? (int)screen.width : nw;
        nh = nh < THEME_MIN_H ? THEME_MIN_H : nh > (int)screen.height - c->y ? (int)screen.height - c->y : nh;
        static int asked_w, asked_h;
        if (nw != asked_w || nh != asked_h) // the program redraws and presents; until then the window keeps its size
        {
            asked_w = nw;
            asked_h = nh;
            tell(c, WM_RESIZE, nw, nh, 0);
        }
    }
    update_cursor();
    if (dragging >= 0)
    {
        struct client *c = &clients[dragging];
        dirty_window(c);
        c->x = px - drag_dx;
        c->y = py - drag_dy;
        if (c->y < top_edge() + BAR) // never under the panel
            c->y = top_edge() + BAR;
        dirty_window(c);
    }
}

// a button went down at the pointer: the panel or a window's picture gets the pointer until it is
// up; a left click also raises a window and, on its bar, drags it, closes, maximizes or minimizes
// it (a double click maximizes), or on its edge resizes it
static void click(bool left)
{
    if (!locked && popup_idx >= 0 && clients[popup_idx].w > 0) // M32b
    {
        if (in_picture(&clients[popup_idx], px, py))
        {
            grab = popup_idx;
            return;
        }
        tell(&clients[popup_idx], WM_CLOSE, 0, 0, 0); // a click elsewhere: the click goes on
    }
    if (shell_at(px, py) >= 0)
    {
        grab = shell_at(px, py);
        return;
    }
    int idx = window_at(px, py);
    if (idx < 0)
        return;
    struct client *c = &clients[idx];
    int control = left && py < c->y ? control_at(c, px, py) : -1;
    if (control == 0) // the controls act on a back window without raising it
        return tell(c, WM_CLOSE, 0, 0, 0);
    if (control == 1)
        return minimize_window(idx);
    if (control == 2)
        return maximize(idx, !c->maximized);
    if (left && idx != top())
        raise_window(idx);
    if (in_picture(c, px, py))
    {
        grab = idx;
        return;
    }
    if (!left)
        return;
    if (py < c->y) // the bar
    {
        if (bar_click_idx == idx && now_ms() - bar_click_ms < 400)
        {
            bar_click_idx = -1;
            maximize(idx, !c->maximized);
        }
        else
        {
            bar_click_idx = idx;
            bar_click_ms = now_ms();
            if (!c->maximized)
            {
                dragging = idx;
                drag_dx = px - c->x;
                drag_dy = py - c->y;
            }
        }
    }
    else if (edge_at(c, px, py))
    {
        sizing = idx;
        sizing_mode = edge_at(c, px, py);
        size_px = px;
        size_py = py;
        size_w = c->w;
        size_h = c->h;
    }
}

// the wheel turned: to the window under the pointer
static void scroll(int notches)
{
    int t = !locked && popup_idx >= 0 && clients[popup_idx].w > 0 && in_picture(&clients[popup_idx], px, py) ? popup_idx
            : shell_at(px, py) >= 0 ? shell_at(px, py) : window_at(px, py);
    if (t >= 0 && py >= clients[t].y)
        tell(&clients[t], WM_SCROLL, notches, px - clients[t].x, py - clients[t].y);
}

// the pointer's new place and buttons, to whoever should have them
static void report_pointer(void)
{
    int t = -1;
    if (grab >= 0) // also for the release: it is cleared after this
        t = grab;
    else if (!locked && popup_idx >= 0 && clients[popup_idx].w > 0 && in_picture(&clients[popup_idx], px, py))
        t = popup_idx;
    else if (shell_at(px, py) >= 0)
        t = shell_at(px, py);
    else if (dragging < 0 && sizing < 0 && top() >= 0 && window_at(px, py) == top() && in_picture(&clients[top()], px, py))
        t = top();
    if (pointer_in >= 0 && pointer_in != t && clients[pointer_in].pid != 0)
        tell(&clients[pointer_in], WM_POINTER, -1, -1, 0); // it left that window
    pointer_in = t;
    if (t >= 0)
        tell(&clients[t], WM_POINTER, px - clients[t].x, py - clients[t].y, buttons);
}

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int key_mods; // 1 shift, 2 caps lock, 4 AltGr
static bool ctrl, alt;

// a key press or release to the top window, with its text (M39b: a press to the input method while it is on)
static void send_key(int code, bool pressed)
{
    if (top() < 0)
        return;
    struct client *c = &clients[top()];
    static struct layout_keys keys; // M39a: a dead key or Compose waiting for the next key
    char both[24];
    const char *text = pressed ? layout_text(layout, code, key_mods & 1, key_mods >> 1 & 1, key_mods >> 2 & 1) : "";
    if (pressed)
        text = layout_feed(&keys, code, text, both);
    bool modifier = code == 42 || code == 54 || code == 29 || code == 97 || code == 56 || code == 100 || code == 58;
    if (ime_on && ime_idx >= 0 && pressed && !locked && !modifier && !ctrl && !alt && code != 15)
        c = &clients[ime_idx];
    send_event(c, WM_KEY, code, pressed, 1, text);
}

// modifiers and Ctrl and Alt never repeat
static bool repeats(int code)
{
    return code != 42 && code != 54 && code != 29 && code != 97 && code != 56 && code != 100 && code != 58;
}

// the held key's next repeat, if it is due; returns ms until the next one (-1: none)
static int repeat_tick(void)
{
    if (repeat_code == 0)
        return -1;
    long long now = now_ms();
    if (repeat_target != top())
    {
        repeat_code = 0;
        return -1;
    }
    while (repeat_due <= now)
    {
        send_key(repeat_code, true);
        repeat_due += repeat_rate;
    }
    return (int)(repeat_due - now);
}

// returns false to quit
// M32b: the left button went up: a drag ends. The window under the pointer, if it is not the one the drag started in, gets WM_DROP.
static void finish_drag(void)
{
    if (drag_src < 0)
        return;
    int src = drag_src, t = -1;
    drag_src = -1;
    dirty_pointer(px, py);
    if (!locked && popup_idx >= 0 && clients[popup_idx].w > 0 && in_picture(&clients[popup_idx], px, py))
        t = popup_idx;
    else if (shell_at(px, py) < 0)
        t = window_at(px, py);
    if (t >= 0 && t != src && in_picture(&clients[t], px, py))
        send_event(&clients[t], WM_DROP, px - clients[t].x, py - clients[t].y, 0, NULL);
}

// the desktop colour (wallpaper in the settings, RRGGBB; default the theme's DESKTOP) and picture (wallpaper-image:
// a file scaled to cover the screen, the middle kept)

static void load_wall(const char *path)
{
    free(wall_px);
    wall_px = NULL;
    snprintf(wall_path, sizeof(wall_path), "%s", path);
    int w, h, n;
    unsigned char *img = path[0] ? stbi_load(path, &w, &h, &n, 4) : NULL;
    if (img && (wall_px = malloc((size_t)screen.width * screen.height * 4)) != NULL)
    {
        // shortcut: nearest neighbour; the whole picture is decoded again only when the path changes
        long sw = screen.width, sh = screen.height;
        long cw = w * sh > h * sw ? h * sw / sh : w, ch = w * sh > h * sw ? h : w * sh / sw; // the part used
        long ox = (w - cw) / 2, oy = (h - ch) / 2;
        for (long y = 0; y < sh; y++)
            for (long x = 0; x < sw; x++)
            {
                const unsigned char *p = img + 4 * ((oy + y * ch / sh) * w + ox + x * cw / sw);
                wall_px[y * sw + x] = (uint32_t)p[0] << 16 | p[1] << 8 | p[2];
            }
    }
    if (img)
        stbi_image_free(img);
    dirty(0, screen.height);
}

// M64: the screen reader, on by the `reader` setting or Ctrl+Alt+S (which at the greeter is all there is)
static pid_t reader;
static volatile sig_atomic_t reader_ready; // it says so with SIGUSR1

static void on_reader_ready(int sig) { (void)sig; reader_ready = 1; }

static void run_reader(bool on)
{
    if (!on && reader > 0)
        kill(reader, SIGTERM), reader = 0;
    if (!on || reader > 0)
        return;
    signal(SIGUSR1, on_reader_ready);
    if ((reader = fork()) == 0)
    {
        execl("/bin/reader", "reader", "--wm", (char *)NULL);
        _exit(127);
    }
}

static int idle_secs;

// M63: the session's language, for every program wm starts: the user's setting, else /etc/locale (the login screen's)
static void set_language(void)
{
    static const char *const known[][2] = { { "en", "C.UTF-8" }, { "cs", "cs_CZ.UTF-8" }, { "he", "he_IL.UTF-8" } };
    char code[8] = "";
    vel_setting("language", code, sizeof(code), "");
    FILE *f = code[0] ? NULL : fopen("/etc/locale", "r");
    if (f)
    {
        if (fscanf(f, "%7s", code) != 1)
            code[0] = '\0';
        fclose(f);
    }
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (strcmp(code, known[i][0]) == 0)
            setenv("LANG", known[i][1], 1);
}

// M37d: wm's settings (<velos/settings.h>), at the start and on WM_REQ_RELOAD
static void read_settings(void)
{
    char word[16], pic[PATH_MAX];
    vel_setting("theme", word, sizeof(word), "dark");
    const struct vel_theme *want = vel_theme_named(word);
    long pct = vel_setting_int("scale", 100);
    pct = pct <= 2 ? pct * 100 : pct;
    int q = pct >= 200 ? 8 : pct >= 150 ? 6 : pct >= 125 ? 5 : 4; // as libvui reads it
    if (q != ui_scale)
    {
        ui_scale = q;
        for (size_t i = 0; i < sizeof(title_glyphs) / sizeof(title_glyphs[0]); i++) // the title glyphs at the new size
            free(title_glyphs[i].alpha), title_glyphs[i].alpha = NULL, title_glyphs[i].done = false;
        if (font_state == 1)
        {
            int asc, desc, gap;
            title_scale = stbtt_ScaleForMappingEmToPixels(&title_font, THEME_FONT_UI * ui_scale / 4.0f);
            stbtt_GetFontVMetrics(&title_font, &asc, &desc, &gap);
            title_ascent = (int)(asc * title_scale + 0.5f);
        }
        dirty(0, screen.height);
    }
    if (want != theme)
    {
        theme = want;
        dirty(0, screen.height);
    }
    if (getenv("HOME"))
        run_reader(vel_setting_int("reader", 0) == 1);
    char hex[16];
    unsigned c = theme->desktop;
    if (vel_setting("wallpaper", hex, sizeof(hex), "") && sscanf(hex, "%x", &c) != 1)
        c = theme->desktop;
    if ((c & 0xFFFFFF) != wallpaper)
    {
        wallpaper = c & 0xFFFFFF;
        dirty(0, screen.height);
    }
    vel_setting("wallpaper-image", pic, sizeof(pic), "");
    if (strcmp(pic, wall_path) != 0)
        load_wall(pic);
    long v = vel_setting_int("lock-idle", 0);
    idle_secs = v > 0 && v < 100000 ? (int)v : 0;
    v = vel_setting_int("key-delay", 400);
    repeat_delay = v >= 100 && v <= 2000 ? (int)v : 400;
    v = vel_setting_int("key-rate", 35);
    repeat_rate = v >= 10 && v <= 500 ? (int)v : 35;
    v = vel_setting_int("pointer-speed", 2);
    pointer_speed = v >= 1 && v <= 4 ? (int)v : 2;
    natural_scroll = vel_setting_int("natural-scroll", 0) == 1;
}

// M32c: ~/.config/autostart, one command line per line, started with the session (after its programs)
static void run_autostart(void)
{
    char path[PATH_MAX + 32], line[64];
    const char *home = getenv("HOME");
    FILE *f = home && snprintf(path, sizeof(path), "%s/.config/autostart", home) < (int)sizeof(path) ? fopen(path, "r") : NULL;
    while (f && fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\n")] = '\0';
        if (line[0] && line[0] != '#')
            spawn_line(line);
    }
    if (f)
        fclose(f);
    if (getuid() != 0 && vel_setting_int("welcome", 0) == 1) // M61b: a new user's first login
        spawn_line("welcome");
}

// M32c: the seconds of no input after which wm locks, lock-idle in the settings (0: never); the greeter's wm (root,
// no settings) never locks
static long long last_input_ms;

static int idle_seconds(void)
{
    return idle_secs;
}

// Print Screen (M32c): the screen as it is now (the picture wm last drew, with the pointer if wm draws it) to
// ~/screenshot-TIME.png, or /tmp. shortcut: a second screenshot in the same second replaces the first, and
// nothing says it was taken
static void screenshot(void)
{
    char path[PATH_MAX + 48];
    const char *home = getenv("HOME");
    snprintf(path, sizeof(path), "%s/screenshot-%ld.png", home ? home : "/tmp", (long)time(NULL));
    bool saved = png_write(path, back, screen.width, screen.height) == 0;
    if (!saved && home)
    {
        snprintf(path, sizeof(path), "/tmp/screenshot-%ld.png", (long)time(NULL));
        saved = png_write(path, back, screen.width, screen.height) == 0;
    }
    show_note(saved ? "Screenshot saved" : "Screenshot failed");
}

static bool handle_input(void)
{
    static bool moved, clicked;
    struct sys_input_event evs[64];
    long n;
    while ((n = read(input, evs, sizeof(evs))) > 0)
        for (long i = 0; i < n / (long)sizeof(evs[0]); i++)
        {
            struct sys_input_event *e = &evs[i];
            int old_x = px, old_y = py;
            last_input_ms = now_ms();
            static int rest_x, rest_y; // what speed / 2 left over
            if (e->type == SYS_EV_REL && e->code == SYS_REL_X)
            {
                rest_x += e->value * pointer_speed;
                px += rest_x / 2;
                rest_x %= 2;
            }
            else if (e->type == SYS_EV_REL && e->code == SYS_REL_Y)
            {
                rest_y += e->value * pointer_speed;
                py += rest_y / 2;
                rest_y %= 2;
            }
            else if (e->type == SYS_EV_REL && e->code == SYS_REL_WHEEL)
                scroll(natural_scroll ? -e->value : e->value);
            else if (e->type == SYS_EV_ABS && e->code == SYS_ABS_X) // a tablet (QEMU's usb-tablet)
                px = e->value;
            else if (e->type == SYS_EV_ABS && e->code == SYS_ABS_Y)
                py = e->value;
            else if (e->type == SYS_EV_KEY && e->code >= SYS_BTN_LEFT && e->code <= SYS_BTN_MIDDLE)
            {
                int bit = 1 << (e->code - SYS_BTN_LEFT);
                buttons = e->value ? buttons | bit : buttons & ~bit;
                if (e->value)
                    click(e->code == SYS_BTN_LEFT);
                if (e->code == SYS_BTN_LEFT && !e->value)
                    finish_drag();
                if (e->code == SYS_BTN_LEFT && !e->value)
                    dragging = sizing = -1;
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
                if (ctrl && alt && e->code == 38) // Ctrl+Alt+L: lock (M32c)
                {
                    if (e->value == 1 && !locked)
                        start_lock();
                    continue;
                }
                if (ctrl && alt && e->code == 31) // Ctrl+Alt+S: the screen reader (M64), on the lock screen too
                {
                    if (e->value == 1)
                    {
                        bool on = reader <= 0;
                        run_reader(on);
                        if (getenv("HOME"))
                            vel_setting_set("reader", on ? "1" : "0");
                    }
                    continue;
                }
                if (ctrl && alt && e->code == 1) // Ctrl+Alt+Esc: the panel's Force quit (M37b)
                {
                    if (e->value == 1 && !locked && panel_idx >= 0)
                        tell(&clients[panel_idx], WM_FORCE_QUIT, 0, 0, 0);
                    continue;
                }
                if ((e->code == 125 || e->code == 126 || (alt && e->code == 59)) && !locked && panel_idx >= 0)
                {   // Super or Alt+F1: the vel menu, so the desktop works without a mouse (M37e)
                    if (e->value == 1)
                        tell(&clients[panel_idx], WM_VEL_MENU, 0, 0, 0);
                    continue;
                }
                if (ctrl && e->code == 57 && ime_idx >= 0 && !locked) // Ctrl+Space: the input method on or off (M39b)
                {
                    if (e->value == 1)
                        ime_set(!ime_on);
                    continue;
                }
                if (e->code == 1 && popup_idx >= 0 && !locked) // Escape closes a popup (M32b)
                {
                    if (e->value == 1)
                        tell(&clients[popup_idx], WM_CLOSE, 0, 0, 0);
                    continue;
                }
                if (e->code == KEY_SYSRQ)
                {
                    if (e->value == 1)
                        screenshot();
                    continue;
                }
                if (alt && e->code == 15) // Alt+Tab: the window at the bottom comes up, so they take turns
                {
                    if (e->value == 1 && norder > 1)
                        raise_window(order[0]);
                    continue;
                }
                if (e->code == 42 || e->code == 54)
                    key_mods = e->value ? key_mods | 1 : key_mods & ~1;
                else if (e->code == 100)
                    key_mods = e->value ? key_mods | 4 : key_mods & ~4;
                else if (e->code == 58 && e->value == 1)
                    key_mods ^= 2;
                if (e->value == 2) // the kernel's own repeat, if a device sends it: wm repeats
                    continue;
                send_key(e->code, e->value != 0);
                if (e->value && repeats(e->code) && top() >= 0)
                {
                    repeat_code = e->code;
                    repeat_target = top();
                    repeat_due = now_ms() + repeat_delay;
                }
                else if (!e->value && e->code == repeat_code)
                    repeat_code = 0;
            }
            else if (e->type == SYS_EV_SYN && (moved || clicked))
            {
                report_pointer();
                if (buttons == 0)
                    grab = -1;
                update_cursor();
                moved = clicked = false;
            }

            if (px != old_x || py != old_y)
            {
                px = px < 0 ? 0 : px >= (int)screen.width ? (int)screen.width - 1 : px;
                py = py < 0 ? 0 : py >= (int)screen.height ? (int)screen.height - 1 : py;
                pointer_moved(old_x, old_y);
                move_hw_cursor();
                if (dock_autohide && dock_idx >= 0) // M37c: the bottom 2 px show it; it hides when the pointer leaves it
                {
                    bool up = py >= (int)screen.height - 2 || (dock_up && py >= clients[dock_idx].y - DOCK_GAP);
                    if (up != dock_up)
                    {
                        dock_up = up;
                        dirty(clients[dock_idx].y, (int)screen.height);
                    }
                }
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
    max_w = screen.width;
    max_h = screen.height;
    fb = open("/dev/fb0", O_WRONLY | O_CLOEXEC);
    input = open("/dev/input", O_RDONLY | O_CLOEXEC);
    back = malloc((size_t)screen.width * screen.height * 4);
    if (fb < 0 || input < 0 || back == NULL)
    {
        perror("wm: /dev/fb0 or /dev/input");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN); // a client that exited: its read() of 0 says so
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    snprintf(socket_path, sizeof(socket_path), "/tmp/wm-%d.sock", (int)getpid());
    strcpy(addr.sun_path, socket_path);
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    unlink(socket_path);
    if (listener >= 0 && bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(listener, 4) == 0)
    {
        chmod(socket_path, 0600); // only whoever runs wm
        setenv("WM_SOCKET", socket_path, 1);
        set_language();
    }
    else
    {
        if (listener >= 0)
            close(listener);
        listener = -1; // programs then have one window each
    }
    FILE *km = fopen("/etc/keymap", "r"); // one word, a layout's name
    char name[16] = "";
    if (km && fscanf(km, "%15s", name) == 1 && layout_find(name) >= 0)
        layout = layout_find(name);
    if (km)
        fclose(km);
    px = screen.width * 3 / 4; // not under the first window, which is in the middle
    py = screen.height * 3 / 4;
    cursorfd = open("/dev/fbcursor", O_WRONLY | O_CLOEXEC);
    hw_cursor = cursorfd >= 0 && upload_cursor(SHAPE_ARROW); // virtio-gpu draws it on the host
    move_hw_cursor();

    last_input_ms = now_ms();
    read_settings();
    for (int i = 0; i < count; i++)
        if (spawn(i, programs[i]) < 0)
            fprintf(stderr, "wm: cannot start %s\n", programs[i][0]);
    run_autostart();

    for (;;)
    {
        if (!handle_input() || quit)
            break;
        int alive = 0;
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].pid != 0)
            {
                read_requests(i);
                alive += clients[i].pid != 0 && i != ime_idx; // M39b: the input method alone does not keep wm going
            }
        for (pid_t gone; (gone = waitpid(-1, NULL, WNOHANG)) > 0;)
            if (gone == reader)
                reader = 0;
        if (reader_ready) // the window with the keys introduces itself
        {
            reader_ready = 0;
            if (focused >= 0)
                tell(&clients[focused], WM_FOCUS, 1, 0, 0);
        }
        if (alive == 0 || quit)
            break;
        if (quit_deadline) // M37b: a log out ends wm once only the panel (and the lock screen) are left
        {
            int left = 0;
            for (int i = 0; i < MAX_CLIENTS; i++)
                left += clients[i].pid > 0 && !clients[i].panel && !clients[i].lock;
            if (left == 0)
                break;
            if (now_ms() >= quit_deadline)
            {
                quit_deadline = 0;
                show_note(exit_status == 0 ? "Log out cancelled" : exit_status == WM_EXIT_REBOOT ? "Restart cancelled" : "Shut down cancelled");
            }
        }
        static long long lock_started_ms;
        if (relock && now_ms() - lock_started_ms >= 1000) // a lock screen that was killed: another, at most one a second
        {
            relock = false;
            lock_started_ms = now_ms();
            start_lock();
        }
        if (note[0] && now_ms() >= note_until)
        {
            note[0] = '\0';
            dirty(top_edge() + 7, top_edge() + 36);
        }
        int idle = locked ? 0 : idle_seconds();
        if (idle > 0 && now_ms() - last_input_ms >= idle * 1000LL)
        {
            last_input_ms = now_ms();
            lock_started_ms = last_input_ms;
            start_lock();
        }
        redraw();

        // sleep until there is input or a request (or a client closed its end)
        struct pollfd fds[2 + MAX_CLIENTS] = { { .fd = input, .events = POLLIN } };
        int n = 1;
        if (listener >= 0)
            fds[n++] = (struct pollfd){ .fd = listener, .events = POLLIN };
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].pid != 0)
                fds[n++] = (struct pollfd){ .fd = clients[i].requests, .events = POLLIN };
        int wait = repeat_tick();
        long long idle_left = idle > 0 ? idle * 1000LL - (now_ms() - last_input_ms) : -1;
        if (idle_left >= 0 && (wait < 0 || idle_left < wait))
            wait = idle_left > 0 ? (int)idle_left : 1;
        if (note[0] && (wait < 0 || wait > note_until - now_ms()))
            wait = note_until - now_ms() > 0 ? (int)(note_until - now_ms()) : 1;
        if (relock && (wait < 0 || wait > 200))
            wait = 200;
        poll(fds, n, wait); // EINTR (a child exited) just goes round again
        if (listener >= 0 && (fds[1].revents & POLLIN))
            accept_window();
    }

    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].pid != 0)
            if (clients[i].pid > 0)
                kill(clients[i].pid, SIGKILL);
    run_reader(false);
    while (wait(NULL) > 0)
        ;
    if (listener >= 0)
        unlink(socket_path);
    return exit_status;
}
