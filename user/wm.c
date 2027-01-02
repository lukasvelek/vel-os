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
#include <sys/inotify.h>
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
#include "picture.h" // the desktop picture (M32c)
#include "vui/font8x16.h"
// the titles' font (M37a): stb_truetype, built once (build/user/vui/stb.o)
// shortcut: titles are Noto Sans and DejaVu Sans alone (no other fallback fonts, shaping or right to left, M39a), so a Japanese title
// shows boxes; draw them with libvui's text engine when that matters
#include "stb_truetype.h"
#include "settings.h"
#include "reader.h"
#include "theme.h"
#include "round.h"
#include "toolbar.h"
#include "wm.h"
#include "notify.h"
#include "areas.h"
#include "remote.h"
#include "keysym.h"

#define MAX_CLIENTS 16
#define MAX_WORDS 8 // the words of a spawned program's command line
#define MAX_COMMAND (2 * PATH_MAX + 512) // its length: a quoted path and more
// M37e: the settings' scale in quarters; the bars, controls and titles are multiplied by it
// shortcut: the pointer stays at 100 %, and SDL programs draw at 100 % in a window of the same size; scale them when
// someone uses 200 % daily
static int ui_scale = 4;
#define SC(v) ((v) * ui_scale / 4)
#define BAR    (SC(THEME_TITLE_H) + 1) // the title bar and the line under it, above the picture
#define BORDER 4  // the frame's reach around the picture and the bar: a 1 px outline and 3 px outside it to grab for
                  // resizing, with 3 px inside it
#define CORNER 12 // this far along an edge from a corner, both edges move
#define KEY_LEFTCTRL 29
#define KEY_LEFTALT  56
#define KEY_BACKSPACE 14
#define KEY_SYSRQ 99 // Print Screen

// where a popup goes: by a rectangle in another window of its program (WM_REQ_POPUP_AT), or at the pointer
struct anchor { bool set; int parent, x, y, w, h; char side; };

struct client {
    int pid;            // 0: slot free, -1: a window its program opened itself (wm_open_window)
    int owner;          // the process that opened it itself, 0 if it can't be told
    int events, requests, acks; // our ends of its pipes
    uint32_t *pixels;   // its buffer, which it draws into
    size_t size;
    uint32_t *frame;    // our copy of what it presented last: what we draw, so it never tears
    size_t frame_size;
    char title[64];     // shown in its bar
    int x, y;           // where its picture goes on the screen (the bar is above it)
    uint32_t w, h;      // 0: no window yet
    char *command;      // the parts of a long command so far (WM_REQ_SPAWN_PART)
    bool command_bad;   // it got too long
    bool panel;         // the panel: no bar, at (0, 0), on top of everything (and the dock)
    bool dock;          // M37c: the dock: like the panel, centred at the bottom
    bool banner;        // the panel's notifications: like the dock, at the top right
    bool desktop;       // the desktop: like the panel, but as big as the screen and under the windows
    bool confined;      // M54c: an app without the permission for the user's files (WM_REQ_CONFINE)
    char app[24];       // M37c: its program's name (argv[0]'s last part, or WM_REQ_APP), for the dock
    bool minimized;
    int maximized;      // FREE, or what of the screen it fills: WHOLE, or its LEFT or RIGHT half
    bool popup;         // M32b: a popup menu: no bar, at the pointer, on top, closed (WM_CLOSE) by a click elsewhere
    bool keys, tip;     // a popup that gets the keys while it is open; one that is a tooltip (only shown)
    struct anchor anchor;
    int pinned, pin_x, pin_y; // being resized by its left (4) or top (8) edge: where its right and bottom edges stay
    bool toolbar;       // TOOLBAR_WINDOW: the top of its picture is its bar
    bool card;          // WM_REQ_POPUP 4, and the lock screen: no bar, in the middle of the screen
    bool lock;          // the lock screen (M32c): the only window shown and given input while wm is locked
    bool ime;           // M39b: the input method's candidates: no bar, under the caret, on top, never given the keys
    int caret_x, caret_y, caret_h; // M39b: its text caret (WM_REQ_CARET), in the window
    int sx, sy;         // maximized: where and how big the window was
    uint32_t sw, sh;
    int cursor;         // the shape it asked for
    char menus[32][64]; // M37b: its menu items (WM_REQ_MENU), "Menu\tItem\tCtrl S"
    int nmenus;
    int anim, anim_at;  // what it is doing on the screen (OPENING...), and how many ms of it are over (-1: no frame yet)
    uint8_t partial[sizeof(struct wm_request)]; // a request read in part
    size_t npartial;
};

enum { FREE, WHOLE, LEFT, RIGHT };
#define GHOSTS 4 // pictures of windows that are gone, while they fade (pid 0, as a free slot: only drawing looks at them)
static struct client clients[MAX_CLIENTS + GHOSTS];
static int order[MAX_CLIENTS], norder;   // windows (not the panel), back to front: the last has the keyboard
static int panel_idx = -1;
static int dock_idx = -1;                // M37c: the dock, a second surface of the panel's program
static int banner_idx = -1;              // the panel's notifications
static int ime_idx = -1;                 // M39b: the input method's window
static int desk_idx = -1;                // the desktop (WM_REQ_DESKTOP)
static bool desk_keys;                   // it was clicked: it has the keys though windows are open
static pid_t desk_pid;                   // its process, to start another after a crash
static bool redesk;
static bool ime_on, ime_shown;           // it gets the keys; its candidates show
static int top(void);
static bool ime_visible(void);
static void ime_dirty(void);
static void read_requests(int idx);
static bool in_picture(struct client *c, int x, int y);
static int shell_at(int x, int y);
static bool dock_autohide, dock_up;      // auto-hide: shown only while the pointer is at the bottom or over it
static bool locked;                      // M32c: only the lock screen is drawn and gets input
static int lock_idx = -1;                // the client wm started as the lock screen; -1 while it is being restarted
static int popups[8], npopups;            // the open menu and its submenus: each opened from the one before
static int tip_idx = -1;                  // the tooltip
static struct anchor next_anchor;         // for the next popup
static int pressed_idx = -1, pressed_control; // the window control the button went down on: it acts on release
static int drag_src = -1;                 // M32b: the client whose drag (WM_REQ_DRAG) is on: its payload is in a file it wrote
static bool drag_on_dock;                 // it is over the dock, which was told so
static char drag_label[64];
static const struct vel_theme *theme = &vel_theme_dark; // M37a: the palette, theme in the settings (read_settings)
static uint32_t wallpaper = 0x2B3038; // the desktop colour (DESKTOP): read_settings
static void read_settings(void);
static void load_wall(const char *path);
static int hover_controls = -1; // the window whose three controls the pointer is over: they show their glyphs
static uint32_t *wall_px;     // the desktop picture, screen sized, or NULL (load_wall)
static char wall_path[PATH_MAX];
static bool relock;                      // it died while locked: start another
static pid_t panel_pid;                  // the panel's process and program, to start another after a crash
static char panel_app[24];
static bool repanel;
static int focused = -1;                  // the window last told it has the keys
static struct { uint32_t width, height, pitch, bpp; } screen;
static uint32_t *back;                    // what we draw, then copy to fb0
static int fb, input;
static int seat = -1;                     // M55a: init's end of the screen: 'S' to it asks for another user's turn, 'P' and 'R' from it
static bool paused;                       // another user has the screen: nothing is drawn or read, the programs go on
static bool headless;                     // M55a: shown over the network: fb is a file, input a socket (remote.h)
static bool damage_lost;                  // the viewer missed some damage: it hears of everything once there is room
static int key_level = -1;                // a keysym's own Shift and AltGr (as key_mods), whatever keys the viewer holds
static char key_text[8];                  // what it types if no key of the layout does
static int px, py, buttons;               // the pointer
static int dragging = -1, drag_dx, drag_dy; // a client whose window follows the pointer
static int drag_x, drag_y;                 // where it was before
static int snap;                           // what it will fill if it is let go here (FREE: nothing)
static int sizing = -1, sizing_mode;       // a client whose window is being resized by its edges: 1 right, 2 bottom, 4 left, 8 top
static int size_px, size_py;               // the pointer when the resize began
static uint32_t size_w, size_h;            // and the window's size then
static int bar_click_idx = -1;             // the last click on a bar, for double clicks
static long long bar_click_ms;
static int double_click_ms = 400;
static int shape;                          // the pointer's shape now
static uint32_t max_w, max_h;              // the screen's size at the start: a window's buffer is that big
static int cursorfd = -1;                  // /dev/fbcursor: the host draws the pointer
static bool hw_cursor;
static int grab = -1;                     // the client a pressed button went down over: gets the pointer until it is up
static int pointer_in = -1;               // the client the pointer was last reported to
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
enum { SHAPE_ARROW, SHAPE_TEXT, SHAPE_WE, SHAPE_NS, SHAPE_NWSE, SHAPE_NESW };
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
static const char *const size_nesw[] = { ".....XXXX", "......XXX", ".....XXXX", "....XX..X", "...XX....", "X.XX.....",
                                         "XXX......", "XXXX.....", "XXXXX....", NULL };
static const struct { const char *const *rows; int hx, hy; bool outline; } shapes[] = {
    { arrow, 0, 0, false }, { ibeam, 2, 7, true }, { size_we, 6, 2, true }, { size_ns, 2, 6, true }, { size_nwse, 4, 4, true }, { size_nesw, 4, 4, true },
};
#define ARROW_H 17

static long long now_ms(void);
static void set_resolution(const char *mode);

static void dirty_rect(int x0, int y0, int x1, int y1) // M40c: adds a rectangle to redraw
{
    area_add(damage, &ndamage, MAX_DAMAGE,
             (struct area){ x0 < 0 ? 0 : x0, y0 < 0 ? 0 : y0, x1 > (int)screen.width ? (int)screen.width : x1, y1 > (int)screen.height ? (int)screen.height : y1 });
}

static void dirty(int y0, int y1) // whole rows
{
    dirty_rect(0, y0, screen.width, y1);
}

// UI.md's shadow, under windows, menus and the dock: black that fades out over 14 px around them, 4 px down. `shadow` 0 in
// the settings turns it off
static bool shadows = true;
#define SHADOW_DOWN SC(4)

static int shadow_reach(void) // how far from a window's outline there may be some
{
    return shadows && theme->shadow_alpha ? SC(14) + SHADOW_DOWN : 0;
}

// Windows and menus that come and go: only the picture fades and moves, the window is at its place at once, for clicks too.
// `animations` 0 in the settings turns it off; there is none over the network, where each step is a picture to send
enum { STILL, OPENING, CLOSING, MINIMIZING, POPPING, DOCK_IN, DOCK_OUT };
static const int anim_ms[] = { 1, 160, 120, 180, 90, 160, 160 };
static bool animations = true;
#define ANIM_STEP 40 // ms at most from one frame to the next: a slow one (a program's start) does not swallow the animation

static int anim_fall(const struct client *c) // how far below its place it starts or ends
{
    return c->anim == OPENING ? SC(12) : c->anim == CLOSING ? SC(8) : c->anim == MINIMIZING ? SC(56)
         : c->anim == DOCK_IN || c->anim == DOCK_OUT ? (int)screen.height - c->y + shadow_reach() : 0;
}

static int bar_of(const struct client *c) { return c->toolbar ? 0 : BAR; } // what wm adds above its picture

static void dirty_window(struct client *c)
{
    int e = c->panel && !c->dock && !c->banner ? 0 : BORDER + shadow_reach(); // the outline
    dirty_rect(c->x - e, c->y - (c->panel || c->popup ? e : bar_of(c) + e), c->x + (int)c->w + e, c->y + (int)c->h + e + anim_fall(c));
}

static void start_anim(struct client *c, int anim)
{
    if (!animations || headless || locked || paused)
        return;
    c->anim = anim;
    c->anim_at = -1;
    dirty_window(c);
}

// a window that goes: its picture stays for a moment. keep: the window still needs it
static void leave_ghost(struct client *c, int anim, bool keep)
{
    if (!animations || headless || locked || paused || c->w == 0 || c->frame == NULL || c->minimized || c->panel || c->popup || c->lock || c->ime)
        return;
    struct client *g = &clients[MAX_CLIENTS];
    for (int i = 1; i < GHOSTS && g->anim; i++) // a free one, else the last
        g = &clients[MAX_CLIENTS + i];
    size_t bytes = (size_t)c->w * c->h * 4;
    uint32_t *copy = keep ? malloc(bytes) : c->frame;
    if (copy == NULL)
        return;
    if (keep)
        memcpy(copy, c->frame, bytes);
    else
        c->frame = NULL;
    if (g->anim)
        dirty_window(g);
    free(g->frame);
    *g = (struct client){ .frame = copy, .x = c->x, .y = c->y, .w = c->w, .h = c->h, .maximized = c->maximized };
    memcpy(g->title, c->title, sizeof(g->title));
    start_anim(g, anim);
}

// before a frame: what moves is drawn again. Returns the ms until the next one is due, -1 if nothing moves
static int animate(void)
{
    static long long last;
    long long now = now_ms();
    bool any = false;
    for (int i = 0; i < MAX_CLIENTS + GHOSTS && !any; i++)
        any = clients[i].anim != STILL;
    if (!any)
        return -1;
    int step = now - last < ANIM_STEP ? (int)(now - last) : ANIM_STEP;
    if (step < 16)
        return 16 - step;
    last = now;
    for (int i = 0; i < MAX_CLIENTS + GHOSTS; i++)
    {
        struct client *c = &clients[i];
        if (c->anim == STILL)
            continue;
        dirty_window(c);
        c->anim_at = c->anim_at < 0 ? 0 : c->anim_at + step;
        if (c->anim_at < anim_ms[c->anim])
            continue;
        c->anim = STILL;
        if (i >= MAX_CLIENTS)
        {
            free(c->frame);
            c->frame = NULL;
        }
    }
    return 16;
}

static void dirty_bar(struct client *c)
{
    dirty_rect(c->x, c->y - bar_of(c), c->x + (int)c->w, c->toolbar ? c->y + SC(TOOLBAR_H) : c->y);
}

// the pointer's picture at (x, y), and the label of what is dragged, which hangs from it
static void dirty_pointer(int x, int y)
{
    if (drag_src >= 0)
        dirty_rect(x - 8, y - 8, screen.width, y + 12 + SC(20));
    else
        dirty_rect(x - 8, y - 8, x + ARROW_H + 3, y + ARROW_H + 3);
}

// where windows may start: below the panel
static int top_edge(void)
{
    return panel_idx >= 0 ? (int)clients[panel_idx].h : 0;
}

#define DOCK_GAP SC(10) // the dock floats this far above the bottom (its picture has a 1 px outline around it)

static bool dock_shown(void)
{
    return dock_idx >= 0 && clients[dock_idx].w > 0 && !locked && (!dock_autohide || dock_up || clients[dock_idx].anim == DOCK_OUT);
}

static bool desk_shown(void)
{
    return desk_idx >= 0 && clients[desk_idx].w > 0;
}

// who has the keys when the screen is not locked: the top window, or the desktop
static int top_unlocked(void)
{
    return desk_shown() && (desk_keys || norder == 0) ? desk_idx : norder > 0 ? order[norder - 1] : -1;
}

// where windows end: above the dock (the whole screen when it hides itself)
static int bottom_edge(void)
{
    return dock_idx >= 0 && clients[dock_idx].w > 0 && !dock_autohide ? clients[dock_idx].y - 1 : (int)screen.height;
}

// the panel and the dock are the shell: they may raise, hide, close and kill windows
static bool is_shell(int idx)
{
    return idx >= 0 && (idx == panel_idx || idx == dock_idx);
}

// where a window that fills `how` goes: its left edge and width
static int fill_x(int how) { return how == RIGHT ? (int)screen.width / 2 : 0; }
static int fill_w(int how) { return how == WHOLE ? (int)screen.width : how == LEFT ? (int)screen.width / 2 : (int)screen.width - (int)screen.width / 2; }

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

// TrueType titles: Noto Sans at the UI size, DejaVu Sans for what it lacks; glyphs cached by code and by where in a pixel
// they start (as libvui's), blended onto the bar's colour
static const char *const title_files[] = { "/usr/share/fonts/noto/NotoSans-Regular.ttf", "/usr/share/fonts/DejaVuSans.ttf" };
static stbtt_fontinfo title_fonts[2];
static int ntitle_fonts, font_state; // 1 loaded, -1 none (then the bitmap font)
static struct { struct { unsigned char *alpha; int w, h, xo, yo; bool done; } at[4]; int font, adv; bool done; } title_glyphs[0x250]; // to Latin Extended-B, and one place for what is above; adv in 64ths of a pixel
static int title_other; // the character in the last place

static bool title_font_ready(void)
{
    if (font_state == 0)
    {
        for (int i = 0; i < 2; i++)
        {
            int fd = open(title_files[i], O_RDONLY | O_CLOEXEC);
            struct stat st;
            void *data = fd >= 0 && fstat(fd, &st) == 0 ? mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
            if (data != MAP_FAILED && stbtt_InitFont(&title_fonts[ntitle_fonts], data, 0))
                ntitle_fonts++;
            if (fd >= 0)
                close(fd);
        }
        font_state = ntitle_fonts > 0 ? 1 : -1;
    }
    return font_state == 1;
}

static float title_scale(int font) { return stbtt_ScaleForMappingEmToPixels(&title_fonts[font], THEME_FONT_UI * ui_scale / 4.0f); }

static void forget_glyph(int c)
{
    for (int q = 0; q < 4; q++)
        free(title_glyphs[c].at[q].alpha);
    memset(&title_glyphs[c], 0, sizeof(title_glyphs[c]));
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
            forget_glyph(c);
            title_other = code;
        }
    }
    if (!title_glyphs[c].done)
    {
        int adv, lsb, f = ntitle_fonts > 1 && stbtt_FindGlyphIndex(&title_fonts[0], code) == 0 ? 1 : 0;
        stbtt_GetCodepointHMetrics(&title_fonts[f], code, &adv, &lsb);
        title_glyphs[c].font = f;
        title_glyphs[c].adv = (int)(adv * title_scale(f) * 64 + 0.5f);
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
    return font_state == 1 ? (w + 63) / 64 : 8 * (int)n;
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
    int pen = x * 64 + 8; // to the nearest quarter of a pixel
    for (const char *end = s + strnlen(s, n); s < end;)
    {
        int c = glyph_of(&s, end), q = pen >> 4 & 3, f = title_glyphs[c].font;
        typeof(&title_glyphs[c].at[q]) g = &title_glyphs[c].at[q];
        if (!g->done)
            g->alpha = stbtt_GetCodepointBitmapSubpixel(&title_fonts[f], title_scale(f), title_scale(f), q / 4.0f, 0,
                                                        c == 0x24F ? title_other : c, &g->w, &g->h, &g->xo, &g->yo);
        g->done = true;
        for (int r = 0; g->alpha && r < g->h; r++)
            for (int k = 0; k < g->w; k++)
            {
                unsigned a = g->alpha[r * g->w + k];
                int gx = (pen >> 6) + g->xo + k, gy = y + SC(11) + g->yo + r;
                if (a && gx >= xlo && gx < xhi && gy >= lo && gy < hi)
                    back[gy * screen.width + gx] = mix_text(bg, fg, a);
            }
        pen += title_glyphs[c].adv;
    }
}

// a rectangle with its top (top) and bottom (bottom) corners rounded to radius r, blended with what is under them
static void fill_round(int x0, int y0, int x1, int y1, int r, bool top, bool bottom, uint32_t colour)
{
    const unsigned char *m = r > 0 ? corner_mask(r) : NULL;
    for (int y = y0 < lo ? lo : y0; y < y1 && y < hi; y++)
    {
        int row = top && y - y0 < r ? y - y0 : bottom && y1 - 1 - y < r ? y1 - 1 - y : r;
        int in = row < r ? r : 0;
        fill(x0 + in, y, x1 - in, y + 1, colour);
        for (int k = 0; k < in; k++)
            for (int side = 0; side < 2; side++)
            {
                int x = side ? x1 - 1 - k : x0 + k;
                if (x >= xlo && x < xhi)
                    back[y * screen.width + x] = mix(back[y * screen.width + x], colour, m[row * r + k]);
            }
    }
}

static void fill_circle(int cx, int cy, int d, uint32_t colour)
{
    fill_round(cx - d / 2, cy - d / 2, cx - d / 2 + d, cy - d / 2 + d, (d + 1) / 2, true, true, colour);
}

// c's picture, clipped, at its place on the screen, with its bottom (and top) corners rounded to radius r
static void draw_picture(struct client *c, int r, bool top)
{
    const unsigned char *m = r > 0 ? corner_mask(r) : NULL;
    int right = c->x + (int)c->w, bottom = c->y + (int)c->h;
    int x0 = c->x < xlo ? xlo : c->x, x1 = right > xhi ? xhi : right;
    int y0 = c->y < lo ? lo : c->y, y1 = bottom > hi ? hi : bottom;
    for (int y = y0; y < y1 && x0 < x1; y++)
    {
        uint32_t *to = &back[y * screen.width];
        const uint32_t *from = &c->frame[(y - c->y) * c->w];
        int row = top && y - c->y < r ? y - c->y : bottom - 1 - y;
        if (row >= r)
        {
            memcpy(&to[x0], &from[x0 - c->x], (x1 - x0) * 4);
            continue;
        }
        for (int x = x0; x < x1; x++)
        {
            int col = x - c->x < right - 1 - x ? x - c->x : right - 1 - x;
            to[x] = col < r ? mix(to[x], from[x - c->x], m[row * r + col]) : from[x - c->x];
        }
    }
}

// (r + g) x (r + g) strengths (0-255) of the shadow at a corner of radius r, from its outer pixel: all of it at the frame's
// edge, less and less over the g pixels around
static const unsigned char *shadow_mask(int r, int g)
{
    static struct { int r, g; unsigned char *m; } made[4]; // a window's, a menu's, the dock's
    static int next;
    for (int i = 0; i < 4; i++)
        if (made[i].m && made[i].r == r && made[i].g == g)
            return made[i].m;
    int R = r + g, i = next++ % 4;
    made[i].m = realloc(made[i].m, (size_t)R * R);
    if (made[i].m == NULL)
        abort();
    made[i].r = r, made[i].g = g;
    for (int k = 0; k < R * R; k++)
    {
        int x = 2 * (R - k % R) - 1, y = 2 * (R - k / R) - 1, d = 0; // in half pixels from the circle's centre
        while ((d + 1) * (d + 1) <= 4 * (x * x + y * y)) // d: the distance in quarters of a pixel
            d++;
        int left = 4 * R - d; // of 4 * g
        left = left < 0 ? 0 : left > 4 * g ? 4 * g : left;
        made[i].m[k] = (unsigned char)(255 * left * left / (16 * g * g));
    }
    return made[i].m;
}

// the shadow of a frame with corners of radius r, but not under its opaque part; strength is in quarters
static void draw_shadow(int x0, int y0, int x1, int y1, int r, int strength)
{
    if (shadow_reach() == 0)
        return;
    int g = SC(14), left = x0 - g, right = x1 + g, top = y0 - g + SHADOW_DOWN, bottom = y1 + g + SHADOW_DOWN, R = r + g;
    unsigned a = theme->shadow_alpha * strength / 4;
    const unsigned char *m = shadow_mask(r, g);
    for (int y = top < lo ? lo : top; y < bottom && y < hi; y++)
    {
        int row = y - top < bottom - 1 - y ? y - top : bottom - 1 - y;
        int inset = y < y0 + r || y >= y1 - r ? r : 0;
        int in = y < y0 || y >= y1 ? right : x0 + inset, out = in == right ? right : x1 - inset; // the frame covers these
        const unsigned char *line = &m[(row < R ? row : R - 1) * R]; // beside a corner it is as at the corner's end
        for (int x = left < xlo ? xlo : left; x < right && x < xhi; x++)
        {
            if (x >= in && x < out && (x = out) >= xhi)
                break;
            int col = x - left < right - 1 - x ? x - left : right - 1 - x;
            unsigned keep = 256 - a * line[col < R ? col : R - 1] / 255;
            uint32_t p = back[y * screen.width + x];
            back[y * screen.width + x] = ((p & 0xFF00FF) * keep >> 8 & 0xFF00FF) | ((p & 0x00FF00) * keep >> 8 & 0x00FF00);
        }
    }
}

// the dock, a popup, the candidates: a picture with rounded corners and a 1 px outline around it
static void draw_framed(struct client *c, int r)
{
    if (c->anchor.set && c->anchor.side == 'f')
        return draw_picture(c, 0, false);
    if (c->dock || c->popup || c->banner || c->card)
        draw_shadow(c->x - 1, c->y - 1, c->x + (int)c->w + 1, c->y + (int)c->h + 1, r, c->popup ? 5 : 4); // a menu's is stronger
    fill_round(c->x - 1, c->y - 1, c->x + (int)c->w + 1, c->y + (int)c->h + 1, r, true, true, theme->outline);
    draw_picture(c, r - 1, true);
}

// the popup that fills the screen (vui_window_full: the apps), under the panel and the dock; -1: none, also while a drag from it goes on
static int full_popup(void)
{
    int idx = npopups > 0 && !locked ? popups[0] : -1;
    return idx >= 0 && clients[idx].anchor.set && clients[idx].anchor.side == 'f' && clients[idx].w > 0 && idx != drag_src ? idx : -1;
}

static int window_radius(const struct client *c)
{
    if (c->maximized)
        return 0;
    return SC((int)c->h < SC(THEME_MIN_H) ? 8 : THEME_RADIUS_WINDOW); // a tiny window keeps more of its picture (the SDL port's test counts it)
}

// the centres of a window's three controls (close, minimize, maximize) and the bar's middle
static int control_x(const struct client *c, int i)
{
    return c->x - 1 + SC(THEME_CONTROL_X0) + i * SC(THEME_CONTROL_STEP);
}

static int bar_mid(const struct client *c)
{
    return c->toolbar ? c->y + SC(TOOLBAR_H) / 2 : c->y - BAR + SC(THEME_TITLE_H) / 2;
}

// which control of c is at (x, y): 0 close, 1 minimize, 2 maximize, -1 none
static int control_at(const struct client *c, int x, int y)
{
    for (int i = 0; i < 3 && !c->card; i++)
        if (abs(x - control_x(c, i)) <= SC(THEME_CONTROL_HIT) / 2 && abs(y - bar_mid(c)) <= SC(THEME_CONTROL_HIT) / 2)
            return i;
    return -1;
}

static void draw_window(struct client *c, bool top)
{
    int left = c->x - 1, right = c->x + (int)c->w + 1, ytop = c->y - bar_of(c) - 1, ybot = c->y + (int)c->h + 1;
    uint32_t bar = theme->window;
    if (c->card)
        return draw_framed(c, window_radius(c));
    // the outline, the bar inside it with the line under it, then the picture
    int r = window_radius(c);
    if (!c->maximized)
        draw_shadow(left, ytop, right, ybot, r, 4);
    fill_round(left, ytop, right, ybot, r, true, true, theme->outline);
    if (!c->toolbar)
    {
        fill_round(left + 1, ytop + 1, right - 1, c->y - 1, r ? r - 1 : 0, true, false, bar);
        fill(c->x, c->y - 1, c->x + (int)c->w, c->y, theme->title_line);
    }
    draw_picture(c, r ? r - 1 : 0, c->toolbar);

    bool hover = hover_controls == (int)(c - clients);
    const uint32_t on[3] = { theme->close, theme->minimize, theme->maximize };
    const uint32_t glyph[3] = { theme->close_glyph, theme->minimize_glyph, theme->maximize_glyph };
    for (int i = 0; i < 3; i++)
    {
        int cx = control_x(c, i), cy = bar_mid(c);
        bool pressed = pressed_idx == (int)(c - clients) && pressed_control == i;
        uint32_t face = top || hover ? on[i] : theme->control_off;
        fill_circle(cx, cy, SC(THEME_CONTROL_D), pressed ? mix(face, 0, 38) : face); // 15 % darker
        if (!hover)
            continue;
        int arm = SC(3), thick = ui_scale >= 6 ? 2 : 1;
        if (i == 0) // ×
            for (int k = -arm; k <= arm; k++)
            {
                fill(cx + k, cy + k, cx + k + thick, cy + k + 1, glyph[i]);
                fill(cx + k, cy - k, cx + k + thick, cy - k + 1, glyph[i]);
            }
        else // – and +'s bar
            fill(cx - arm, cy, cx + arm + 1, cy + thick, glyph[i]);
        if (i == 2)
            fill(cx, cy - arm, cx + thick, cy + arm + 1, glyph[i]);
    }

    if (c->toolbar) // it has its title itself
        return;
    // the title, centred on the window with room kept for the controls, cut with "..." if too long
    title_font_ready(); // else the bitmap font
    {
        size_t n = strlen(c->title);
        int room = right - left - 2 * SC(THEME_TITLE_RESERVE);
        bool cut = false, centred = title_width(c->title, n) <= room;
        if (!centred) // a small dialog's: what is right of the controls
            room = right - left - SC(THEME_TITLE_RESERVE) - SC(12);
        while (n > 0 && title_width(c->title, n) + (cut ? title_width("...", 3) : 0) > room)
            do n--; while (cut = true, n > 0 && (c->title[n] & 0xC0) == 0x80);
        int w = title_width(c->title, n) + (cut ? title_width("...", 3) : 0);
        int x = centred ? left + (right - left - w) / 2 : left + SC(THEME_TITLE_RESERVE), y = c->y - bar_of(c) + (SC(THEME_TITLE_H) - SC(16)) / 2 + 1;
        uint32_t fg = top ? theme->text_strong : theme->text_muted;
        if (room > 0)
        {
            draw_title(x, y, c->title, n, fg, bar);
            if (cut)
                draw_title(x + title_width(c->title, n), y, "...", 3, fg, bar);
        }
    }
}

// draws c with draw_window or draw_framed (arg is theirs), as far as its animation is
static void draw_moving(struct client *c, bool framed, int arg)
{
    static uint32_t *under; // what is below it
    int y = c->y, a = 256;
    if (c->anim)
    {
        int rest = 256 - (c->anim_at < 0 ? 0 : c->anim_at) * 256 / anim_ms[c->anim];
        rest = rest * rest / 256 * rest / 256; // fast, then slower
        bool goes = c->anim == CLOSING || c->anim == MINIMIZING, dock = c->anim == DOCK_IN || c->anim == DOCK_OUT;
        a = dock ? 256 : goes ? rest : 256 - rest;
        c->y += anim_fall(c) * (goes || c->anim == DOCK_OUT ? 256 - rest : rest) / 256;
    }
    if (a < 256 && under == NULL && (under = malloc((size_t)max_w * max_h * 4)) == NULL)
        a = 256;
    size_t row = (size_t)(xhi - xlo) * 4;
    for (int r = lo; a < 256 && r < hi; r++)
        memcpy(&under[r * screen.width + xlo], &back[r * screen.width + xlo], row);
    if (framed)
        draw_framed(c, arg);
    else
        draw_window(c, arg);
    c->y = y;
    for (int r = lo; a < 256 && r < hi; r++)
    {
        uint32_t *to = &back[r * screen.width];
        const uint32_t *from = &under[r * screen.width];
        for (int x = xlo; x < xhi; x++)
            to[x] = (((from[x] & 0xFF00FF) * (256 - a) + (to[x] & 0xFF00FF) * a) >> 8 & 0xFF00FF)
                  | (((from[x] & 0x00FF00) * (256 - a) + (to[x] & 0x00FF00) * a) >> 8 & 0x00FF00);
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
        int r = window_radius(c); // its bottom corners show what is below
        if (!c->anim && c->x <= xlo && c->y <= lo && c->x + (int)c->w >= xhi && c->y + (int)c->h >= hi
            && ((hi <= c->y + (int)c->h - r && (!c->toolbar || lo >= c->y + r)) || (xlo >= c->x + r && xhi <= c->x + (int)c->w - r)))
            break;
    }
    int full = full_popup();
    if (full >= 0 && !clients[full].anim)
        first = norder; // it hides them all
    struct client *desk = desk_shown() && !locked ? &clients[desk_idx] : NULL;
    if ((first >= 0 && !locked) || (desk && xhi <= (int)desk->w && hi <= (int)desk->h))
        ;
    else if (wall_px)
        for (int y = lo; y < hi; y++)
            memcpy(&back[y * screen.width + xlo], &wall_px[y * screen.width + xlo], (size_t)(xhi - xlo) * 4);
    else
        fill(xlo, lo, xhi, hi, wallpaper);
    if (desk && first < 0)
        draw_picture(desk, 0, false);
    for (int i = first < 0 ? 0 : first; !locked && i < norder; i++)
    {
        struct client *c = &clients[order[i]];
        int e = 1 + shadow_reach();
        if (c->x - e < xhi && c->x + (int)c->w + e > xlo && c->y - bar_of(c) - e < hi && c->y + (int)c->h + e + anim_fall(c) > lo)
            draw_moving(c, false, order[i] == top_unlocked());
    }
    for (int i = MAX_CLIENTS; !locked && i < MAX_CLIENTS + GHOSTS; i++)
        if (clients[i].anim)
            draw_moving(&clients[i], false, true);
    if (full >= 0)
        draw_moving(&clients[full], true, 0);
    if (!locked && panel_idx >= 0 && clients[panel_idx].w > 0)
        draw_picture(&clients[panel_idx], 0, false);
    if (dock_shown())
        draw_moving(&clients[dock_idx], true, SC(18));
    if (!locked && banner_idx >= 0 && clients[banner_idx].w > 0)
        draw_moving(&clients[banner_idx], true, SC(THEME_RADIUS_MENU));
    for (int i = 0; !locked && i < npopups; i++)
        if (clients[popups[i]].w > 0 && clients[popups[i]].anchor.side != 'f')
            draw_moving(&clients[popups[i]], true, SC(THEME_RADIUS_MENU));
    if (!locked && tip_idx >= 0 && clients[tip_idx].w > 0)
        draw_moving(&clients[tip_idx], true, SC(THEME_RADIUS_ITEM));
    if (ime_visible()) // M39b: the input method's candidates
        draw_framed(&clients[ime_idx], SC(THEME_RADIUS_MENU));
    if (locked && lock_idx >= 0 && clients[lock_idx].w > 0)
        draw_framed(&clients[lock_idx], window_radius(&clients[lock_idx]));
    title_font_ready();
    if (snap != FREE && dragging >= 0 && !locked) // what the dragged window would fill
    {
        int x0 = fill_x(snap), x1 = x0 + fill_w(snap), y0 = top_edge(), y1 = bottom_edge(), t = SC(3);
        fill(x0, y0, x1, y0 + t, theme->accent);
        fill(x0, y1 - t, x1, y1, theme->accent);
        fill(x0, y0, x0 + t, y1, theme->accent);
        fill(x1 - t, y0, x1, y1, theme->accent);
    }
    if (drag_src >= 0 && !locked) // the label of what is being dragged, by the pointer
    {
        int w = title_width(drag_label, sizeof(drag_label)) + SC(12);
        fill_round(px + 10, py + 10, px + 10 + w, py + 10 + SC(20), SC(THEME_RADIUS_ITEM), true, true, theme->menu);
        draw_title(px + 10 + SC(6), py + 10 + SC(3), drag_label, sizeof(drag_label), theme->text, theme->menu);
    }
    draw_pointer();
}

static bool remote_send(struct remote_msg m)
{
    return write(input, &m, sizeof(m)) == sizeof(m);
}

static void remote_damage(int x0, int y0, int x1, int y1)
{
    if (damage_lost)
        x0 = y0 = 0, x1 = (int)screen.width, y1 = (int)screen.height;
    damage_lost = !remote_send((struct remote_msg){ REMOTE_DAMAGE, x0, y0, x1, y1 });
}

static void redraw(void)
{
    if (paused)
        return;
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
            if (headless)
                remote_damage(xlo, lo, xhi, hi);
            continue;
        }
        for (int y = lo; y < hi; y++) // devices have no pwrite
        {
            lseek(fb, (off_t)y * screen.pitch + xlo * 4, SEEK_SET);
            write(fb, &back[y * screen.width + xlo], (size_t)(xhi - xlo) * 4);
        }
        if (headless)
            remote_damage(xlo, lo, xhi, hi);
    }
}

// a notification of wm's own; without a panel nobody shows it
#define N_(s) s // the panel translates it
static void show_note(const char *text, const char *open)
{
    int fd = notify_send(text, "", NOTIFY_NORMAL, open);
    if (fd >= 0)
        close(fd);
}

// ---- clients ----

// a window that a log out asks to close and waits for
static bool closes_first(const struct client *c)
{
    return c->pid != 0 && !c->panel && !c->lock && !c->popup;
}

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
    if (panel_idx < 0 || clients[panel_idx].pid == 0 || idx == panel_idx || idx == desk_idx)
        return;
    if (open)
        send_event(&clients[panel_idx], WM_APP, idx, 0, 0, clients[idx].app);
    send_event(&clients[panel_idx], WM_WINDOW, idx, open ? (clients[idx].minimized ? 2 : 1) : 0, idx == focused, clients[idx].title);
}

// a menu item to the panel: as many events as its text needs
static void tell_menu(int idx, int item)
{
    const char *s = clients[idx].menus[item];
    size_t n = strlen(s);
    for (size_t at = 0; at == 0 || at < n; at += 23)
        send_event(&clients[panel_idx], WM_MENU, item, idx, at ? 2 : 0, s + at);
}

// M37b: the panel shows window idx's menus (-1: none)
static void show_menus(int idx)
{
    menus_shown = idx;
    if (panel_idx < 0 || clients[panel_idx].pid == 0)
        return;
    send_event(&clients[panel_idx], WM_MENU, -1, idx, 0, NULL);
    for (int i = 0; idx >= 0 && i < clients[idx].nmenus; i++)
        tell_menu(idx, i);
}

// tells the window that lost the top, and the one that got it (WM_FOCUS)
static void update_focus(void)
{
    int t = top_unlocked();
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
    desk_keys = idx == desk_idx;
    if (desk_keys) // it gets the keys, but stays under the windows
    {
        dirty(0, screen.height);
        update_focus();
        return;
    }
    if (clients[idx].minimized)
        start_anim(&clients[idx], OPENING);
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

static void drop_popup(int idx)
{
    int j = 0;
    for (int i = 0; i < npopups; i++)
        if (popups[i] != idx)
            popups[j++] = popups[i];
    npopups = j;
    dirty_window(&clients[idx]);
}

// asks the popups to close that were not opened from popup `keep` (or from one before it); -1: all of them
static void close_popups(int keep)
{
    while (npopups > 0 && popups[npopups - 1] != keep)
    {
        tell(&clients[popups[npopups - 1]], WM_CLOSE, 0, 0, 0);
        drop_popup(popups[npopups - 1]);
    }
}

static int popup_at(int x, int y)
{
    for (int i = npopups - 1; i >= 0 && !locked; i--)
        if (clients[popups[i]].w > 0 && (clients[popups[i]].anchor.side != 'f' || (popups[i] == full_popup() && shell_at(x, y) < 0))
            && in_picture(&clients[popups[i]], x, y))
            return popups[i];
    return -1;
}

static void forget(int idx)
{
    struct client *c = &clients[idx];
    if (c->w > 0)
        dirty_window(c);
    leave_ghost(c, CLOSING, false);
    c->anim = STILL;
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
    free(c->command);
    c->command = NULL;
    c->pid = 0;
    c->lock = false;
    if (idx == tip_idx)
        tip_idx = -1;
    if (idx == banner_idx)
        banner_idx = -1;
    if (idx == pressed_idx)
        pressed_idx = -1;
    drop_popup(idx);
    c->w = 0;
    c->popup = c->card = c->toolbar = false;
    if (idx == drag_src)
        dirty_pointer(px, py), drag_src = -1;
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
    else if (idx == desk_idx)
    {
        desk_idx = -1;
        desk_keys = false;
        load_wall(wall_path); // wm's own again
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
static int window_at(int x, int y);
static void bar_pressed(int idx);

// hides a window: it leaves the stack (so another one gets the keys) but its program keeps running
static void minimize_window(int idx)
{
    struct client *c = &clients[idx];
    if (c->minimized || c->panel || c->card || c->w == 0)
        return;
    dirty_window(c);
    leave_ghost(c, MINIMIZING, true);
    c->anim = STILL;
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

// fills the screen between the panel and the dock, or half of it, or goes back; the program is asked to draw at the new size
static void maximize(int idx, int how)
{
    struct client *c = &clients[idx];
    if (c->panel || c->card || c->w == 0 || c->maximized == how)
        return;
    dirty_window(c);
    if (c->maximized == FREE)
        c->sx = c->x, c->sy = c->y, c->sw = c->w, c->sh = c->h;
    c->maximized = how;
    c->pinned = 0;
    if (how != FREE)
    {
        c->x = fill_x(how);
        c->y = top_edge() + bar_of(c);
        tell(c, WM_RESIZE, fill_w(how), bottom_edge() - c->y, 0);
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

// the process at the other end of a connection, 0 if it can't be told
static int peer_pid(int conn)
{
    struct ucred who;
    socklen_t len = sizeof(who);
    return getsockopt(conn, SOL_SOCKET, SO_PEERCRED, &who, &len) < 0 ? 0 : (int)who.pid;
}

// M54c: whether a process is one whose files are closed. If it can't be told, it is
static bool confined_process(int pid)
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

// a program connected: it gets the four descriptors of a new window (wm_open_window), or nothing if
// there are too many
static void accept_window(void)
{
    int conn = accept(listener, NULL, NULL);
    if (conn < 0)
        return;
    for (int i = 0; i < MAX_CLIENTS; i++) // what its program asked before it (WM_REQ_POPUP_AT)
        if (clients[i].pid != 0)
            read_requests(i);
    for (int idx = 0; idx < MAX_CLIENTS; idx++)
        if (clients[idx].pid == 0)
        {
            int fds[4];
            if (open_channel(idx, fds) < 0)
                break;
            clients[idx].owner = peer_pid(conn);
            clients[idx].confined = confined_process(clients[idx].owner);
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

// M54c: what a confined app may ask for: nothing that reaches beyond its own windows
static bool for_confined(uint32_t type)
{
    return type == WM_REQ_PRESENT || type == WM_REQ_TITLE || type == WM_REQ_CURSOR || type == WM_REQ_MAXIMIZE || type == WM_REQ_MINIMIZE || type == WM_REQ_POPUP || type == WM_REQ_POPUP_AT
        || type == WM_REQ_DRAG || type == WM_REQ_MENU || type == WM_REQ_APP || type == WM_REQ_CARET || type == WM_REQ_CONFINE;
}

// ends the program of a window, but never the panel or the lock screen, whose dialogs are windows they opened themselves
static void force_quit(const struct client *c)
{
    int pid = c->pid > 0 ? c->pid : c->pid < 0 ? c->owner : 0;
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].pid != 0 && (clients[i].panel || clients[i].lock) && (clients[i].pid == pid || clients[i].owner == pid))
            return;
    if (pid > 0)
        kill(pid, SIGKILL);
}

// WM_REQ_SPAWN: a program named by a line of words; a backslash keeps the character after it (a space in a path)
static unsigned presses, apps_closed = -1u; // the press that closed the apps: when it was on their tile in the dock, its release opens nothing
#define ALL_APPS "search --apps"

static int spawn_line(const char *line)
{
    static char copy[MAX_COMMAND];
    char *argv[MAX_WORDS + 1], *out = copy;
    int n = 0;
    if (strlen(line) >= sizeof(copy))
        return -1;
    while (n < MAX_WORDS)
    {
        line += strspn(line, " ");
        if (*line == '\0')
            break;
        argv[n++] = out;
        for (; *line && *line != ' '; line++)
        {
            if (*line == '\\' && line[1])
                line++;
            *out++ = *line;
        }
        *out++ = '\0';
    }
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
    close_popups(-1);
    drag_src = -1;
    int idx = spawn_line("lock");
    if (idx < 0)
        return false;
    lock_idx = idx;
    clients[idx].lock = clients[idx].card = true;
    locked = true;
    load_wall(wall_path); // the desktop's window, which draws it else, is not shown: the files on it are private
    return true;
}

static int clamp(int v, int least, int most) { return v < least || most < least ? least : v > most ? most : v; }

// where a window's picture goes the first time it is shown: the middle of the work area, each next one 24 px right and
// down of the one before until it would leave the area
static void place(struct client *c)
{
    int sw = (int)screen.width, sh = (int)screen.height, w = (int)c->w, h = (int)c->h;
    if (c->popup)
    {
        struct anchor a = c->anchor;
        if (!a.set || clients[a.parent].pid == 0)
            a = (struct anchor){ .x = px, .y = py, .side = 'p' };
        else
            a.x += clients[a.parent].x, a.y += clients[a.parent].y;
        if (a.side == 'f') // the apps
        {
            c->x = c->y = 0;
            return;
        }
        if (a.side == 'c') // the search overlay
        {
            c->x = clamp((sw - w) / 2, 0, sw - w);
            c->y = clamp(sh / 5, 0, sh - h);
            return;
        }
        int right = a.x + a.w, below = a.y + a.h;
        if (a.side == 'r' || a.side == 'l') // beside it: a submenu
        {
            bool fits_right = right + w <= sw, fits_left = a.x - w >= 0;
            c->x = a.side == 'r' ? (fits_right || !fits_left ? right : a.x - w) : (fits_left || !fits_right ? a.x - w : right);
            c->y = a.y;
        }
        else if (a.side == 'a') // over its middle
            c->x = a.x + (a.w - w) / 2, c->y = a.y - h < 0 ? below : a.y - h;
        else
        {
            c->x = a.side == 'B' ? right - w : a.side == 'p' && a.x + w > sw ? a.x - w : a.x;
            c->y = below + h > sh && a.y - h >= 0 ? a.y - h : below;
        }
        c->x = clamp(c->x, SC(6), sw - w - SC(6));
        c->y = clamp(c->y, 0, sh - h);
        return;
    }
    if (c->lock)
    {
        c->x = (sw - w) / 2;
        c->y = (sh - h) / 2;
        return;
    }
    static int step;
    if (c->card)
    {
        c->x = (sw - w) / 2;
        c->y = (sh - h) / 2;
        return;
    }
    int edge = top_edge() + bar_of(c), x = (sw - w) / 2, y = edge + (bottom_edge() - edge - h) / 2;
    step = norder == 0 ? 0 : step + SC(24);
    if (x + step + w > sw || y + step + h > bottom_edge())
        step = 0;
    c->x = x + step < 0 ? 0 : x + step;
    c->y = y + step < edge ? edge : y + step;
}

static void place_banner(struct client *c) // under the panel's right end, whatever its size
{
    c->x = (int)screen.width - (int)c->w - SC(10) - 1;
    c->y = top_edge() + SC(8) + 1;
}

static void place_dock(struct client *c) // centred at the bottom, whatever its size
{
    c->x = ((int)screen.width - (int)c->w) / 2;
    c->y = (int)screen.height - (int)c->h - DOCK_GAP - 1;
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
        // just the areas it names, inside those rows; else all of the rows
        struct area areas[WM_AREAS];
        int n = 0;
        memcpy(areas, r->text, sizeof(areas));
        while (same && n < WM_AREAS && areas[n].x0 >= 0 && areas[n].x0 < areas[n].x1 && areas[n].x1 <= (int)r->width
               && areas[n].y0 >= (int)y0 && areas[n].y0 < areas[n].y1 && areas[n].y1 <= (int)y1)
            n++;
        if (n == 0)
            areas[n++] = (struct area){ 0, (int)y0, (int)r->width, (int)y1 };
        // the client waits for the ack below meanwhile
        for (int i = 0; i < n; i++)
            for (size_t y = areas[i].y0; y < (size_t)areas[i].y1; y++)
                memcpy((char *)c->frame + y * row + areas[i].x0 * 4, (char *)c->pixels + y * row + areas[i].x0 * 4, (size_t)(areas[i].x1 - areas[i].x0) * 4);
        if (!same && c->w > 0)
            dirty_window(c); // where it was, if it shrinks
        bool first = c->w == 0;
        bool grew = !first && !c->panel && !c->popup && !c->card && !c->maximized && !c->pinned && sizing != idx;
        bool over_x = grew && r->width > c->w && c->x + (int)c->w <= (int)screen.width && c->x + (int)r->width > (int)screen.width;
        bool over_y = grew && r->height > c->h && c->y + (int)c->h <= bottom_edge() && c->y + (int)r->height > bottom_edge();
        c->w = r->width;
        c->h = r->height;
        if (over_x) // it grew past the screen's edge by itself (a new scale): back as far as there is room
            c->x = c->w < screen.width ? (int)(screen.width - c->w) / 2 : 0;
        if (over_y)
            c->y = clamp(bottom_edge() - (int)c->h, top_edge() + bar_of(c), (int)screen.height);
        if ((first && !c->panel) || (!same && (c->card || (c->popup && c->anchor.set)))) // a popup that changes stays at its place, also above it
            place(c);
        int tallest = bottom_edge() - top_edge() - bar_of(c);
        if ((first || over_x || over_y) && !c->panel && !c->popup && !c->card && !c->lock && !c->ime && (c->w > screen.width || (int)c->h > tallest))
            tell(c, WM_RESIZE, c->w > screen.width ? (int)screen.width : (int)c->w, (int)c->h > tallest ? tallest : (int)c->h, 0); // at 200 %, say
        if (c->banner && !same)
            place_banner(c), dirty_window(c);
        if (first && (!c->panel || c->banner) && !c->lock && !c->ime)
            start_anim(c, c->popup || c->banner ? POPPING : OPENING);
        if (c->pinned & 4)
            c->x = c->pin_x - (int)c->w;
        if (c->pinned & 8)
            c->y = c->pin_y - (int)c->h;
        if (c->maximized == RIGHT) // a program that did not get as narrow stays on the screen
            c->x = clamp((int)(screen.width - c->w), 0, fill_x(RIGHT));
        if (c->dock && !same)
        {
            place_dock(c);
            dirty(0, screen.height); // the work area changed
        }
        for (int i = 0; same && i < n; i++)
            dirty_rect(c->x + areas[i].x0, c->y + areas[i].y0, c->x + areas[i].x1, c->y + areas[i].y1);
        if (!same)
            dirty_window(c);
        if (c->ime)
            ime_place();
        if (first && idx == panel_idx && c->w != screen.width) // the size changed while it started
            send_event(c, WM_RESIZE, (int)screen.width, (int)c->h, (int)screen.height, NULL);
        if (first && c->popup && c->anchor.side == 'f' && (c->w != screen.width || c->h != screen.height)) // the size changed while it started
            send_event(c, WM_RESIZE, (int)screen.width, (int)screen.height, (int)screen.height, NULL);
        if (first && c->desktop)
        {
            if (c->w != screen.width || c->h != screen.height) // the size changed while it started
                send_event(c, WM_RESIZE, (int)screen.width, (int)screen.height, 0, NULL);
            load_wall(wall_path); // frees wm's: this window has the wallpaper now
            update_focus();
        }
        else if (first && c->panel && !c->ime && !c->banner)
        {
            for (int i = 0; i < norder; i++) // a panel that comes late: the windows that are there
                tell_panel(order[i], true);
            if (idx == panel_idx)
                show_menus(menus_shown);
        }
        else if (first && !c->popup && !c->ime && !c->banner)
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
            if (c->confined && !for_confined(r.type))
                continue;
            switch (r.type)
            {
            case WM_REQ_CONFINE:
                c->confined = true;
                break;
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
                    panel_pid = c->pid;
                    memcpy(panel_app, c->app, sizeof(panel_app));
                    c->panel = true;
                    c->x = c->y = 0;
                }
                break;
            case WM_REQ_SPAWN_PART:
            case WM_REQ_SPAWN:
            {
                size_t len = c->command ? strlen(c->command) : 0, more = strlen(r.text);
                char *all = len + more < MAX_COMMAND ? realloc(c->command, len + more + 1) : NULL;
                if (all != NULL)
                {
                    memcpy(all + len, r.text, more + 1);
                    c->command = all;
                }
                else
                    c->command_bad = true; // too long: not started at all, rather than cut
                if (r.type == WM_REQ_SPAWN_PART)
                    break;
                if (!c->command_bad && !(is_shell(idx) && strcmp(c->command, ALL_APPS) == 0 && apps_closed == presses))
                    spawn_line(c->command);
                free(c->command);
                c->command = NULL;
                c->command_bad = false;
                break;
            }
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
                else if (c->w > 0 && !c->panel && !c->popup && !c->lock)
                    minimize_window(idx);
                break;
            case WM_REQ_KILL: // M37b: Force quit; wm notices the death as for any program that exits
                if (is_shell(idx) && r.width < MAX_CLIENTS)
                    force_quit(&clients[r.width]);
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
            case WM_REQ_POPUP:
                if (r.width == 3) // the panel's notifications
                {
                    if (banner_idx < 0 && panel_idx >= 0 && idx != panel_idx && c->owner == clients[panel_idx].pid && c->w == 0 && !c->panel && !c->popup)
                    {
                        banner_idx = idx;
                        c->panel = c->banner = true;
                    }
                }
                else if (r.width == TOOLBAR_WINDOW)
                {
                    if (c->w == 0 && !c->panel && !c->popup && !c->card && !c->lock)
                        c->toolbar = true;
                }
                else if (r.width == TOOLBAR_PRESSED)
                {
                    if (c->toolbar && !locked && idx == top() && dragging < 0 && sizing < 0 && window_at(px, py) == idx && (grab == idx || !(buttons & 1)))
                        grab = -1, bar_pressed(idx);
                }
                else if (r.width == 4)
                {
                    if (c->w > 0 || c->panel || c->popup)
                        break;
                    c->card = true;
                    tell(c, WM_RESIZE, screen.width, 0, screen.height); // for its glass: the program may be older than this size
                    if (!c->lock && panel_idx < 0 && wall_path[0] == '\0')
                        load_wall("/usr/share/images/glow.jpg"); // account.h's FIRST_PICTURE
                }
                else if (c->w == 0 && !c->panel && !c->lock && !c->popup)
                {
                    c->popup = true;
                    c->keys = r.width == 1;
                    c->tip = r.width == 2;
                    c->anchor = next_anchor;
                    next_anchor = (struct anchor){ 0 };
                    if (c->tip)
                    {
                        tip_idx = idx;
                        break;
                    }
                    close_popups(c->anchor.set ? c->anchor.parent : -1);
                    if (npopups == (int)(sizeof(popups) / sizeof(popups[0])))
                        close_popups(-1);
                    popups[npopups++] = idx;
                }
                break;
            case WM_REQ_POPUP_AT:
                next_anchor = (struct anchor){ true, idx, (int)r.width, (int)r.height, (int)r.y0, (int)r.y1, r.text[0] };
                break;
            case WM_REQ_DRAG:
                if (grab == idx && (buttons & 1) && !locked) // only while its left button is down
                {
                    if (idx == full_popup())
                        dirty(0, screen.height);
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
                    load_wall(wall_path); // the desktop's again
                }
                break;
            case WM_REQ_SWITCH: // M55a
                if (idx == panel_idx && seat >= 0 && !paused)
                    write(seat, "S", 1);
                break;
            case WM_REQ_QUIT: // the windows are asked to close; the main loop ends wm when they have
                if (idx == panel_idx)
                {
                    exit_status = (int)r.width;
                    quit_deadline = now_ms() + 30000;
                    for (int i = 0; i < MAX_CLIENTS; i++)
                        if (closes_first(&clients[i]))
                            tell(&clients[i], WM_CLOSE, 1, 0, 0);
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
            case WM_REQ_DESKTOP:
                if (desk_idx < 0 && c->w == 0 && !c->panel && !c->popup && !c->lock)
                {
                    desk_idx = idx;
                    desk_pid = c->pid;
                    c->panel = c->desktop = true;
                    c->x = c->y = 0;
                    c->maximized = WHOLE; // no edges to resize it by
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
                        tell_menu(idx, c->nmenus);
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
                if (idx == panel_idx && r.width < MAX_CLIENTS && clients[r.width].pid != 0 && r.height < (uint32_t)clients[r.width].nmenus)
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
    return top_unlocked();
}

// the panel or the dock under the pointer, or -1
static int shell_at(int x, int y)
{
    if (locked)
        return -1;
    if (banner_idx >= 0 && clients[banner_idx].w > 0 && in_picture(&clients[banner_idx], x, y))
        return banner_idx;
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

// the topmost window whose frame (bar, borders or picture) holds the pointer, else the desktop, or -1
static int window_at(int x, int y)
{
    if (locked)
        return lock_idx >= 0 && in_picture(&clients[lock_idx], x, y) ? lock_idx : -1;
    for (int i = norder - 1; i >= 0; i--)
    {
        struct client *c = &clients[order[i]];
        if (x >= c->x - BORDER && x < c->x + (int)c->w + BORDER && y >= c->y - bar_of(c) - BORDER && y < c->y + (int)c->h + BORDER)
            return order[i];
    }
    return desk_shown() ? desk_idx : -1;
}

// the edges the pointer is at (sizing_mode's bits), 0 for none: 3 px to each side of the outline
static int edge_at(struct client *c, int x, int y)
{
    int left = x - (c->x - 1), right = c->x + (int)c->w - x, top = y - (c->y - bar_of(c) - 1), bottom = c->y + (int)c->h - y;
    if (c->maximized || c->card || (left >= 3 && right >= 3 && top >= 3 && bottom >= 3))
        return 0;
    int near_x = top < 3 || bottom < 3 ? CORNER : 3, near_y = left < 3 || right < 3 ? CORNER : 3;
    return (right < near_x ? 1 : left < near_x ? 4 : 0) | (bottom < near_y ? 2 : top < near_y ? 8 : 0);
}

static int edge_shape(int mode)
{
    return mode == 1 || mode == 4 ? SHAPE_WE : mode == 2 || mode == 8 ? SHAPE_NS : mode == 3 || mode == 12 ? SHAPE_NWSE
           : mode ? SHAPE_NESW : SHAPE_ARROW;
}

static int cursor_wanted(void)
{
    if (sizing >= 0)
        return edge_shape(sizing_mode);
    if (dragging >= 0)
        return SHAPE_ARROW;
    if (popup_at(px, py) >= 0)
        return clients[popup_at(px, py)].cursor;
    if (shell_at(px, py) >= 0)
        return clients[shell_at(px, py)].cursor;
    int t = window_at(px, py);
    if (t < 0)
        return SHAPE_ARROW;
    if (locked || (in_picture(&clients[t], px, py) && !edge_at(&clients[t], px, py)))
        return clients[t].cursor;
    return edge_shape(edge_at(&clients[t], px, py));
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
static void screen_changed(void);

static void set_resolution(const char *mode)
{
    int fd = headless ? -1 : open("/dev/fbmode", O_WRONLY); // the viewer's window sets a headless one's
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
    screen_changed();
}

static void screen_changed(void) // screen has a new size: everything finds its place on it
{
    px = px >= (int)screen.width ? (int)screen.width - 1 : px;
    py = py >= (int)screen.height ? (int)screen.height - 1 : py;
    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        struct client *c = &clients[i];
        if (c->pid == 0 || c->w == 0)
            continue;
        if (c->dock)
            place_dock(c);
        else if (c->banner)
            place_banner(c);
        else if (c->card)
            place(c), tell(c, WM_RESIZE, screen.width, 0, screen.height); // its glass
        else if (c->popup && c->anchor.side == 'f')
            tell(c, WM_RESIZE, screen.width, screen.height, screen.height);
        else if (c->desktop)
            tell(c, WM_RESIZE, screen.width, screen.height, 0);
        else if (c->panel)
            tell(c, WM_RESIZE, screen.width, c->h, screen.height);
        else if (c->maximized)
        {
            c->x = fill_x(c->maximized);
            tell(c, WM_RESIZE, fill_w(c->maximized), bottom_edge() - top_edge() - bar_of(c), 0);
        }
        else
        {
            if (c->x + (int)c->w > (int)screen.width)
                c->x = (int)screen.width - (int)c->w;
            if (c->x < 0)
                c->x = 0;
            if (c->y + (int)c->h > (int)screen.height)
                c->y = (int)screen.height - (int)c->h;
            if (c->y < top_edge() + bar_of(c))
                c->y = top_edge() + bar_of(c);
        }
    }
    if (wall_px) // it is as big as the screen
        load_wall(wall_path);
    dirty(0, screen.height);
    move_hw_cursor();
}

static void pointer_moved(int old_x, int old_y)
{
    int w = dragging < 0 && sizing < 0 && !locked ? window_at(px, py) : -1;
    int h = w >= 0 && px >= control_x(&clients[w], 0) - SC(THEME_CONTROL_HIT) / 2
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
        int dx = px - size_px, dy = py - size_py, tallest = sizing_mode & 8 ? c->pin_y - top_edge() - bar_of(c) : (int)screen.height - c->y;
        int nw = (int)size_w + (sizing_mode & 1 ? dx : sizing_mode & 4 ? -dx : 0);
        int nh = (int)size_h + (sizing_mode & 2 ? dy : sizing_mode & 8 ? -dy : 0);
        nw = nw < THEME_MIN_W ? THEME_MIN_W : nw > (int)screen.width ? (int)screen.width : nw;
        nh = nh < THEME_MIN_H ? THEME_MIN_H : nh > tallest ? tallest : nh;
        static int asked_w, asked_h;
        if (nw != asked_w || nh != asked_h) // the program redraws and presents; until then the window keeps its size
        {
            asked_w = nw;
            asked_h = nh;
            tell(c, WM_RESIZE, nw, nh, 0);
        }
    }
    update_cursor();
    if (dragging >= 0 && clients[dragging].maximized && abs(px - size_px) < 4 && abs(py - size_py) < 4)
        return; // not yet dragged off
    if (dragging >= 0)
    {
        struct client *c = &clients[dragging];
        if (c->maximized) // back to its size, with the pointer as far along the bar as it was
        {
            drag_dx = (int)((long)drag_dx * c->sw / (c->w ? c->w : 1));
            maximize(dragging, FREE);
        }
        dirty_window(c);
        int w = c->w == (uint32_t)screen.width ? (int)c->sw : (int)c->w;
        c->x = clamp(px - drag_dx, SC(40) - w, (int)screen.width - SC(40)); // some of the bar stays in reach
        c->y = clamp(py - drag_dy, top_edge() + bar_of(c), (int)screen.height - (c->toolbar ? BAR : 0));   // and never under the panel
        dirty_window(c);
        int to = px <= 1 ? LEFT : px >= (int)screen.width - 2 ? RIGHT : py <= top_edge() ? WHOLE : FREE;
        if (to != snap)
        {
            dirty(top_edge(), bottom_edge()); // the outline of where it would go
            snap = to;
        }
    }
}

// a dragged window was let go: at the left or right edge of the screen it fills that half, at the top all of it
static void drop_window(void)
{
    if (dragging >= 0 && snap != FREE)
    {
        struct client *c = &clients[dragging];
        dirty_window(c);
        dirty(top_edge(), bottom_edge());
        c->x = drag_x; // where it goes back to
        c->y = drag_y;
        maximize(dragging, snap);
    }
    snap = FREE;
    dragging = -1;
}

// the left button went down on window idx's bar: a second press in a row maximizes it, else the window is dragged while it is down
static void bar_pressed(int idx)
{
    struct client *c = &clients[idx];
    if (bar_click_idx == idx && now_ms() - bar_click_ms < double_click_ms)
    {
        bar_click_idx = -1;
        maximize(idx, c->maximized == WHOLE ? FREE : WHOLE);
        return;
    }
    bar_click_idx = idx;
    bar_click_ms = now_ms();
    if (!(buttons & 1)) // it is up again by the time a toolbar's program said so
        return;
    dragging = idx;
    drag_dx = px - c->x;
    drag_dy = py - c->y;
    drag_x = c->maximized ? c->sx : c->x;
    drag_y = c->maximized ? c->sy : c->y;
    size_px = px;
    size_py = py;
    c->pinned = 0;
}

// a button went down at the pointer: the panel or a window's picture gets the pointer until it is
// up; a left click also raises a window and, on its bar, drags it, closes, maximizes or minimizes
// it (a double click maximizes), or on its edge resizes it
static void click(bool left)
{
    presses++;
    if (popup_at(px, py) >= 0) // M32b
    {
        grab = popup_at(px, py);
        return;
    }
    if (full_popup() >= 0)
        apps_closed = presses;
    close_popups(-1); // a click elsewhere: the click goes on
    if (shell_at(px, py) >= 0)
    {
        grab = shell_at(px, py);
        return;
    }
    int idx = window_at(px, py);
    if (idx < 0)
        return;
    struct client *c = &clients[idx];
    int control = left && !locked ? control_at(c, px, py) : -1;
    if (control >= 0) // it acts when the button goes up over it (release_control), without raising a back window
    {
        pressed_idx = idx;
        pressed_control = control;
        return dirty_bar(c);
    }
    if (left && idx != top())
        raise_window(idx);
    int edge = left && !locked ? edge_at(c, px, py) : 0;
    if (in_picture(c, px, py) && !edge)
    {
        grab = idx;
        return;
    }
    if (!left || c->card)
        return;
    if (py < c->y && !edge) // the bar
        bar_pressed(idx);
    else if (edge)
    {
        sizing = idx;
        sizing_mode = edge;
        c->pinned = edge & 12;
        c->pin_x = c->x + (int)c->w;
        c->pin_y = c->y + (int)c->h;
        size_px = px;
        size_py = py;
        size_w = c->w;
        size_h = c->h;
    }
}

static void release_control(void)
{
    int idx = pressed_idx;
    if (idx < 0)
        return;
    pressed_idx = -1;
    struct client *c = &clients[idx];
    dirty_bar(c);
    if (window_at(px, py) != idx || control_at(c, px, py) != pressed_control)
        return; // the pointer left it: nothing
    if (pressed_control == 0)
        tell(c, WM_CLOSE, 0, 0, 0);
    else if (pressed_control == 1)
        minimize_window(idx);
    else
        maximize(idx, c->maximized == WHOLE ? FREE : WHOLE);
}

// the wheel turned: to the window under the pointer
static void scroll(int notches)
{
    int t = popup_at(px, py) >= 0 ? popup_at(px, py) : shell_at(px, py) >= 0 ? shell_at(px, py) : window_at(px, py);
    if (t >= 0 && py >= clients[t].y)
        tell(&clients[t], WM_SCROLL, notches, px - clients[t].x, py - clients[t].y);
}

// the pointer's new place and buttons, to whoever should have them
static void report_pointer(void)
{
    int t = -1;
    if (popup_at(px, py) >= 0) // also while the button is down that opened the menu: press, drag, release
        t = popup_at(px, py);
    else if (grab >= 0) // also for the release: it is cleared after this
        t = grab;
    else if (shell_at(px, py) >= 0)
        t = shell_at(px, py);
    else if (dragging < 0 && sizing < 0 && pressed_idx < 0 && top() >= 0 && window_at(px, py) == top() && in_picture(&clients[top()], px, py))
        t = top();
    if (pointer_in >= 0 && pointer_in != t && clients[pointer_in].pid != 0)
        tell(&clients[pointer_in], WM_POINTER, -1, -1, 0); // it left that window
    pointer_in = t;
    if (t >= 0)
        tell(&clients[t], WM_POINTER, px - clients[t].x, py - clients[t].y, buttons);
    bool over = drag_src >= 0 && dock_idx >= 0 && popup_at(px, py) < 0 && shell_at(px, py) == dock_idx;
    if (dock_idx >= 0 && (over || drag_on_dock)) // it shows where the app would go
        tell(&clients[dock_idx], WM_DROP, over ? px - clients[dock_idx].x : -1, over ? py - clients[dock_idx].y : -1, 1);
    drag_on_dock = over;
}

static void open_or_close(const char *command) // one of search's two popups; the other one closes when this one opens
{
    bool full = strcmp(command, ALL_APPS) == 0;
    if (npopups > 0 && strcmp(clients[popups[0]].app, "search") == 0 && (clients[popups[0]].anchor.side == 'f') == full)
        close_popups(-1);
    else
        spawn_line(command);
}

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int key_mods; // 1 shift, 2 caps lock, 4 AltGr
static bool ctrl, alt;

// who gets the keys: the open menu, if it wants them, else the top window
static int key_target(void)
{
    return !locked && npopups > 0 && clients[popups[npopups - 1]].keys ? popups[npopups - 1] : top();
}

// a key press or release to the top window, with its text (M39b: a press to the input method while it is on)
static void send_key(int code, bool pressed)
{
    int target = key_target();
    if (target < 0)
        return;
    struct client *c = &clients[target];
    static struct layout_keys keys; // M39a: a dead key or Compose waiting for the next key
    char both[24];
    int mods = key_level >= 0 ? key_level : key_mods;
    const char *text = pressed ? layout_text(layout, code, mods & 1, mods >> 1 & 1, mods >> 2 & 1) : "";
    if (pressed && key_text[0])
        text = key_text;
    else if (pressed)
        text = layout_feed(&keys, code, text, both);
    bool modifier = code == 42 || code == 54 || code == 29 || code == 97 || code == 56 || code == 100 || code == 58;
    if (modifier && !pressed && target != top() && top() >= 0) // it may have seen the press, before the menu opened
        tell(&clients[top()], WM_KEY, code, 0, 1);
    if (ime_on && ime_idx >= 0 && pressed && !locked && target == top() && !modifier && !ctrl && !alt && code != 15)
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
    if (repeat_target != key_target())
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
// M32b: the left button went up: a drag ends. The window or dock under the pointer gets WM_DROP (the one it started in too).
static void finish_drag(void)
{
    if (drag_src < 0)
        return;
    int t = -1, src = drag_src;
    dirty_pointer(px, py); // while it still counts the label
    if (popup_at(px, py) >= 0)
        t = popup_at(px, py);
    else if (shell_at(px, py) < 0)
        t = window_at(px, py);
    else if (shell_at(px, py) == dock_idx) // an app to pin
        t = dock_idx;
    drag_src = -1;
    if (t >= 0 && in_picture(&clients[t], px, py))
        send_event(&clients[t], WM_DROP, px - clients[t].x, py - clients[t].y, 0, NULL);
    if (src == full_popup()) // dropped on the dock it is back, for the next one
    {
        dirty(0, screen.height);
        if (t < 0 || t != dock_idx)
            close_popups(-1);
    }
    if (t >= 0 && t == desk_idx && src == dock_idx)
        tell(&clients[dock_idx], WM_DROP, 0, 0, 2);
}

// the desktop colour (wallpaper in the settings, RRGGBB; default the theme's DESKTOP) and picture (wallpaper-image:
// a file scaled to cover the screen, the middle kept)

static void load_wall(const char *path)
{
    free(wall_px);
    wall_px = NULL;
    if (path != wall_path)
        snprintf(wall_path, sizeof(wall_path), "%s", path);
    if (path[0] && (!desk_shown() || locked)) // the desktop's window draws its own
        wall_px = picture_cover(path, (int)screen.width, (int)screen.height);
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
    static const char *const known[][2] = { { "en", "C.UTF-8" }, { "cs", "cs_CZ.UTF-8" } };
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
    vel_zone_apply(); // for the programs started from here on
    char word[16], pic[PATH_MAX];
    vel_setting("theme", word, sizeof(word), "dark");
    const struct vel_theme *want = vel_look(vel_theme_named(word));
    long pct = vel_setting_int("scale", 100);
    pct = pct <= 2 ? pct * 100 : pct;
    int q = pct >= 200 ? 8 : pct >= 150 ? 6 : pct >= 125 ? 5 : 4; // as libvui reads it
    if (q != ui_scale)
    {
        ui_scale = q;
        for (size_t i = 0; i < sizeof(title_glyphs) / sizeof(title_glyphs[0]); i++) // the title glyphs at the new size
            forget_glyph((int)i);
        dirty(0, screen.height);
    }
    if (want != theme)
    {
        theme = want;
        dirty(0, screen.height);
    }
    if (shadows != (vel_setting_int("shadow", 1) != 0))
    {
        shadows = !shadows;
        dirty(0, screen.height);
    }
    animations = vel_setting_int("animations", 1) != 0;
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
    if (vel_setting("layout", word, sizeof(word), "") && layout_find(word) >= 0) // else /etc/keymap's
        layout = layout_find(word);
    vel_setting("wallpaper-image", pic, sizeof(pic), "");
    if (strcmp(pic, wall_path) != 0)
        load_wall(pic);
    long v = vel_setting_int("lock-idle", 0);
    idle_secs = v > 0 && v < 100000 ? (int)v : 0;
    v = vel_setting_int("double-click", 400);
    double_click_ms = v >= 150 && v <= 1500 ? (int)v : 400;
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
    char path[PATH_MAX + 32], line[MAX_COMMAND];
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
    if (headless && getuid() == 0) // the login screen: nobody has logged in, and whoever is there may be anybody
        return;
    char path[PATH_MAX + 48];
    const char *home = getenv("HOME");
    snprintf(path, sizeof(path), "%s/screenshot-%ld.png", home ? home : "/tmp", (long)time(NULL));
    bool saved = png_write(path, back, screen.width, screen.height) == 0;
    if (!saved && home)
    {
        snprintf(path, sizeof(path), "/tmp/screenshot-%ld.png", (long)time(NULL));
        saved = png_write(path, back, screen.width, screen.height) == 0;
    }
    char open[2 * sizeof(path)] = "view ";
    wm_quote(open + strlen(open), sizeof(open) - strlen(open), path);
    show_note(saved ? N_("Screenshot saved") : N_("Screenshot failed"), saved ? open : NULL);
}

// ---- a headless desktop's viewer (remote.h) ----

// The key and level (Shift, AltGr) that type a keysym's character in the layout, or its text as it is
static int keysym_key(uint32_t sym)
{
    int code = keysym_code(sym);
    char want[5];
    if (code != 0 || keysym_char(sym) == 0)
        return code;
    keysym_utf8(keysym_char(sym), want);
    static const int levels[] = { 0, 1, 4, 5 };
    for (int l = 0; l < 4; l++)
        for (code = 1; code < 58; code++)
            if (strcmp(layout_text(layout, code, levels[l] & 1, 0, levels[l] >> 2), want) == 0)
            {
                key_level = levels[l];
                return code;
            }
    snprintf(key_text, sizeof(key_text), "%s", want);
    return 0;
}

// the clipboard is the file libvui keeps (vui_clipboard_set), so the viewer's text goes there and what programs put
// there goes to the viewer
static uint32_t clip_known; // a hash of the text both sides have
static int clip_watch = -1;

static uint32_t clip_hash(const char *s, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++)
        h = (h ^ (unsigned char)s[i]) * 16777619u;
    return h;
}

static void clip_path(char *path, size_t size)
{
    snprintf(path, size, "/tmp/clipboard-%d", (int)getuid());
}

static void clip_from_viewer(const char *text, size_t n)
{
    char path[64];
    clip_path(path, sizeof(path));
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    clip_known = clip_hash(text, n);
    write(fd, text, n);
    close(fd);
}

static void clip_to_viewer(void) // something in /tmp was written
{
    static _Alignas(8) char packet[sizeof(struct remote_msg) + REMOTE_TEXT];
    char path[64], events[4096];
    while (read(clip_watch, events, sizeof(events)) > 0)
        ;
    clip_path(path, sizeof(path));
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    long n = fd >= 0 ? read(fd, packet + sizeof(struct remote_msg), REMOTE_TEXT) : -1;
    if (fd >= 0)
        close(fd);
    if (n <= 0 || clip_hash(packet + sizeof(struct remote_msg), n) == clip_known)
        return;
    *(struct remote_msg *)packet = (struct remote_msg){ .type = REMOTE_CLIP };
    if (write(input, packet, sizeof(struct remote_msg) + n) > 0)
        clip_known = clip_hash(packet + sizeof(struct remote_msg), n);
}

// the next input events, as read(/dev/input) gives them; 0 when there are none now, -1 when the viewer's side is gone
static long read_input(struct sys_input_event *evs, size_t size)
{
    static _Alignas(8) char packet[65536];
    key_level = -1;
    key_text[0] = '\0';
    if (!headless)
        return read(input, evs, size);
    long n;
    while ((n = read(input, packet, sizeof(packet))) >= (long)sizeof(struct remote_msg))
    {
        struct remote_msg *m = (struct remote_msg *)packet;
        size_t rest = n - sizeof(*m);
        switch (m->type)
        {
        case REMOTE_EVENTS:
            rest = rest < size ? rest : size;
            memcpy(evs, m + 1, rest);
            if (rest >= sizeof(*evs))
                return (long)rest;
            break;
        case REMOTE_KEYSYM:
            evs[0] = (struct sys_input_event){ .type = SYS_EV_KEY, .code = keysym_key(m->a), .value = m->b != 0 };
            if (evs[0].code != 0 || key_text[0])
                return sizeof(evs[0]);
            break;
        case REMOTE_SIZE:
            if (m->a != (int)screen.width || m->b != (int)screen.height)
            {
                screen.width = clamp(m->a, REMOTE_MIN_W, REMOTE_MAX_W);
                screen.height = clamp(m->b, REMOTE_MIN_H, REMOTE_MAX_H);
                screen.pitch = screen.width * 4;
                screen_changed();
            }
            remote_send((struct remote_msg){ REMOTE_SIZED, (int)screen.width, (int)screen.height, 0, 0 });
            break;
        case REMOTE_ATTACH:
        {
            static const int held[] = { 42, 54, 29, 97, 56, 100, 125 };
            for (size_t i = 0; i < sizeof(held) / sizeof(held[0]); i++)
                send_key(held[i], false);
            ctrl = alt = false;
            key_mods = buttons = 0;
            grab = dragging = sizing = pressed_idx = -1;
            clip_known = 0;
            remote_send((struct remote_msg){ REMOTE_SIZED, (int)screen.width, (int)screen.height, 0, 0 });
            dirty(0, screen.height);
            break;
        }
        case REMOTE_CLIP:
            clip_from_viewer((char *)(m + 1), rest < REMOTE_TEXT ? rest : REMOTE_TEXT);
            break;
        }
    }
    return n == 0 ? -1 : 0;
}

static bool open_screen(void) // the machine's own
{
    int info = open("/dev/fbinfo", O_RDONLY | O_CLOEXEC);
    bool ok = info >= 0 && read(info, &screen, sizeof(screen)) == sizeof(screen) && screen.bpp == 32;
    if (info >= 0)
        close(info);
    if (!ok)
    {
        fprintf(stderr, "wm: needs a 32-bit framebuffer\n");
        return false;
    }
    fb = open("/dev/fb0", O_WRONLY | O_CLOEXEC);
    input = open("/dev/input", O_RDONLY | O_CLOEXEC);
    if (fb < 0 || input < 0)
    {
        perror("wm: /dev/fb0 or /dev/input");
        return false;
    }
    return true;
}

static void show_cursor(void) // the host's, if it draws one (virtio-gpu)
{
    cursorfd = headless ? -1 : open("/dev/fbcursor", O_WRONLY | O_CLOEXEC);
    hw_cursor = cursorfd >= 0 && upload_cursor(shape);
    move_hw_cursor();
}

// 'P': another user gets the screen, so ours is closed (init then takes the devices away, which ends whatever else of
// this session has them open). 'R': it is ours again. Returns false when init is gone.
static bool on_seat(void)
{
    char what;
    if (read(seat, &what, 1) != 1)
        return false;
    if (what == 'P' && !paused)
    {
        paused = true;
        close(fb), close(input);
        if (cursorfd >= 0)
            close(cursorfd);
        fb = input = cursorfd = -1;
        ctrl = alt = false;
        key_mods = buttons = repeat_code = 0;
        grab = dragging = sizing = pressed_idx = -1;
        write(seat, "p", 1);
    }
    else if (what == 'R' && paused)
    {
        if (!open_screen())
            return false;
        paused = false;
        last_input_ms = now_ms();
        show_cursor();
        screen_changed();
    }
    return true;
}

static bool open_headless(const char *how)
{
    int w, h;
    if (sscanf(how, "%d,%d,%d,%d", &fb, &input, &w, &h) != 4)
        return false;
    unsetenv("WM_HEADLESS");
    headless = true;
    screen.width = clamp(w, REMOTE_MIN_W, REMOTE_MAX_W);
    screen.height = clamp(h, REMOTE_MIN_H, REMOTE_MAX_H);
    screen.pitch = screen.width * 4;
    screen.bpp = 32;
    fcntl(input, F_SETFL, O_NONBLOCK);
    clip_watch = getuid() != 0 ? inotify_init1(IN_NONBLOCK | IN_CLOEXEC) : -1;
    if (clip_watch >= 0)
        inotify_add_watch(clip_watch, "/tmp", IN_CLOSE_WRITE);
    return fcntl(fb, F_SETFD, FD_CLOEXEC) == 0 && fcntl(input, F_SETFD, FD_CLOEXEC) == 0;
}

static bool handle_input(void)
{
    static bool moved, clicked;
    struct sys_input_event evs[64];
    long n;
    if (paused)
        return true;
    while ((n = read_input(evs, sizeof(evs))) > 0)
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
                {
                    finish_drag();
                    drop_window();
                    sizing = -1;
                    release_control();
                }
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
                static bool super, super_used;
                if (e->code == 125 || e->code == 126 || (alt && e->code == 59))
                {   // Super (let go, with no other key in between) or Alt+F1: the vel menu, so the desktop works without a mouse (M37e)
                    bool key = e->code != 59, open = key ? e->value == 0 && super && !super_used : e->value == 1;
                    if (key && e->value != 2)
                        super = e->value == 1, super_used = false;
                    if (open && !locked && panel_idx >= 0)
                        tell(&clients[panel_idx], WM_VEL_MENU, 0, 0, 0);
                    if (key || (!locked && panel_idx >= 0))
                        continue;
                }
                super_used = true;
                if (super && !locked && (e->code == 105 || e->code == 106 || e->code == 103 || e->code == 108))
                {   // Super and an arrow: the window fills the left or right half, or all; down, it goes back, then away
                    int t = top();
                    if (e->value == 1 && t >= 0 && clients[t].maximized == FREE && e->code == 108)
                        minimize_window(t);
                    else if (e->value == 1 && t >= 0)
                        maximize(t, e->code == 105 ? LEFT : e->code == 106 ? RIGHT : e->code == 103 ? WHOLE : FREE);
                    continue;
                }
                if (alt && !(key_mods & 4) && e->code == 57 && panel_idx >= 0 && !locked) // Alt+Space: the search overlay, open or closed
                {
                    if (e->value == 1)
                        open_or_close("search --overlay");
                    continue;
                }
                if (super && !ctrl && !alt && e->code == 30 && panel_idx >= 0 && !locked) // Super+A: all apps, open or closed
                {
                    if (e->value == 1)
                        open_or_close(ALL_APPS);
                    continue;
                }
                if (ctrl && e->code == 57 && ime_idx >= 0 && !locked) // Ctrl+Space: the input method on or off (M39b)
                {
                    if (e->value == 1)
                        ime_set(!ime_on);
                    continue;
                }
                if (e->code == 1 && npopups > 0 && !locked) // Escape closes a popup (M32b), a submenu before its menu
                {
                    if (e->value == 1)
                        close_popups(npopups > 1 ? popups[npopups - 2] : -1);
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
                    if (e->value == 1 && top() == desk_idx && norder > 0) // from the desktop: back to the window it was
                        raise_window(order[norder - 1]);
                    else if (e->value == 1 && norder > 1)
                        raise_window(order[0]);
                    continue;
                }
                if (alt && e->code == 62 && !locked) // Alt+F4
                {
                    if (e->value == 1 && top() >= 0 && top() != desk_idx)
                        tell(&clients[top()], WM_CLOSE, 0, 0, 0);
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
                if (e->value && !headless && repeats(e->code) && key_target() >= 0) // a viewer repeats its keys itself
                {
                    repeat_code = e->code;
                    repeat_target = key_target();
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
                        start_anim(&clients[dock_idx], up ? DOCK_IN : DOCK_OUT);
                    }
                }
                moved = true;
            }
        }
    return !headless || n == 0;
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
    const char *how = getenv("WM_HEADLESS");
    if (how != NULL)
    {
        if (!open_headless(how))
        {
            fprintf(stderr, "wm: WM_HEADLESS is not FB,CTL,WIDTH,HEIGHT\n");
            return 1;
        }
        max_w = REMOTE_MAX_W;
        max_h = REMOTE_MAX_H;
    }
    else
    {
        if (!open_screen())
            return 1;
        max_w = screen.width;
        max_h = screen.height;
        if (getenv("WM_SEAT") && fcntl(atoi(getenv("WM_SEAT")), F_SETFD, FD_CLOEXEC) == 0)
            seat = atoi(getenv("WM_SEAT"));
        unsetenv("WM_SEAT");
        if (seat >= 0)
            setenv("WM_CAN_SWITCH", "1", 1); // the panel's menu has "Switch user"
    }
    char size[24];
    snprintf(size, sizeof(size), "%ux%u", (unsigned)screen.width, (unsigned)screen.height);
    setenv("WM_SCREEN", size, 1); // what the panel starts with; /dev/fbinfo is another screen's, or nobody's
    back = malloc((size_t)max_w * max_h * 4);
    if (back == NULL)
        return 1;
    signal(SIGPIPE, SIG_IGN); // a client that exited: its read() of 0 says so
    if (headless && getenv("XDG_RUNTIME_DIR")) // the same person may have the screen's desktop too: its panel has notify_path()'s usual one
    {
        char at[100];
        snprintf(at, sizeof(at), "%s/notify/%d", getenv("XDG_RUNTIME_DIR"), (int)getpid());
        setenv("NOTIFY_SOCKET", at, 1);
    }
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
    show_cursor();

    last_input_ms = now_ms();
    read_settings();
    for (int i = 0; i < count; i++) // libvui leaves a window's menus to the panel then
        if (strcmp(basename(programs[i][0]), "panel") == 0)
            setenv("WM_PANEL", "1", 1);
    pid_t pids[MAX_CLIENTS] = { 0 }; // the programs' processes
    for (int i = 0; i < count; i++)
        if (spawn(i, programs[i]) < 0)
            fprintf(stderr, "wm: cannot start %s\n", programs[i][0]);
        else
            pids[i] = clients[i].pid;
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
                alive += clients[i].pid != 0 && i != ime_idx && i != desk_idx; // the input method (M39b) and the desktop alone do not keep wm going
            }
        int status;
        for (pid_t gone; (gone = waitpid(-1, &status, WNOHANG)) > 0;)
            if (gone == reader)
                reader = 0;
            else if (gone == panel_pid || gone == desk_pid)
            {
                *(gone == panel_pid ? &repanel : &redesk) = WIFSIGNALED(status) && WTERMSIG(status) != SIGTERM && WTERMSIG(status) != SIGKILL && WTERMSIG(status) != SIGHUP && WTERMSIG(status) != SIGINT;
                panel_pid = gone == panel_pid ? 0 : panel_pid;
            }
        alive += panel_pid > 0 || repanel; // with no window open too, a panel that crashed comes back instead of ending the session
        static long long panel_started_ms;
        if (repanel && panel_idx < 0 && !quit_deadline && now_ms() - panel_started_ms >= 5000) // it crashed: another
        {
            repanel = false;
            panel_started_ms = now_ms();
            spawn_line(panel_app);
        }
        static long long desk_started_ms;
        if (redesk && desk_idx < 0 && !quit_deadline && now_ms() - desk_started_ms >= 5000) // the desktop crashed: another
        {
            redesk = false;
            desk_started_ms = now_ms();
            int prog = 0, slot = 0;
            while (prog < count && pids[prog] != desk_pid)
                prog++;
            while (slot < MAX_CLIENTS && clients[slot].pid != 0)
                slot++;
            if (prog < count && slot < MAX_CLIENTS && spawn(slot, programs[prog]) == 0) // as it was started, with its arguments
                pids[prog] = clients[slot].pid;
        }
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
                left += closes_first(&clients[i]);
            if (left == 0)
                break;
            if (now_ms() >= quit_deadline)
            {
                quit_deadline = 0;
                show_note(exit_status == 0 ? N_("Log out cancelled") : exit_status == WM_EXIT_REBOOT ? N_("Restart cancelled") : N_("Shut down cancelled"), NULL);
            }
        }
        static long long lock_started_ms;
        if (relock && now_ms() - lock_started_ms >= 1000) // a lock screen that was killed: another, at most one a second
        {
            relock = false;
            lock_started_ms = now_ms();
            start_lock();
        }
        int idle = locked || paused ? 0 : idle_seconds();
        if (idle > 0 && now_ms() - last_input_ms >= idle * 1000LL)
        {
            last_input_ms = now_ms();
            lock_started_ms = last_input_ms;
            start_lock();
        }
        int step = animate();
        redraw();

        // sleep until there is input or a request (or a client closed its end)
        struct pollfd fds[4 + MAX_CLIENTS] = { { .fd = input, .events = damage_lost ? POLLIN | POLLOUT : POLLIN } };
        int n = 1;
        if (listener >= 0)
            fds[n++] = (struct pollfd){ .fd = listener, .events = POLLIN };
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].pid != 0)
                fds[n++] = (struct pollfd){ .fd = clients[i].requests, .events = POLLIN };
        int clip_at = n;
        if (clip_watch >= 0)
            fds[n++] = (struct pollfd){ .fd = clip_watch, .events = POLLIN };
        int seat_at = n;
        if (seat >= 0)
            fds[n++] = (struct pollfd){ .fd = seat, .events = POLLIN };
        int wait = repeat_tick();
        long long idle_left = idle > 0 ? idle * 1000LL - (now_ms() - last_input_ms) : -1;
        if (idle_left >= 0 && (wait < 0 || idle_left < wait))
            wait = idle_left > 0 ? (int)idle_left : 1;
        if ((relock || repanel || redesk) && (wait < 0 || wait > 200))
            wait = 200;
        if (step >= 0 && (wait < 0 || wait > step))
            wait = step;
        poll(fds, n, wait); // EINTR (a child exited) just goes round again
        if (listener >= 0 && (fds[1].revents & POLLIN))
            accept_window();
        if (seat >= 0 && fds[seat_at].revents && !on_seat())
            break;
        if (damage_lost && (fds[0].revents & POLLOUT))
            remote_damage(0, 0, 0, 0);
        if (clip_watch >= 0 && (fds[clip_at].revents & POLLIN))
            clip_to_viewer();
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
