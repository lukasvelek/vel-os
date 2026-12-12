#pragma once
// The window server's protocol (user/wm.c) and its client side. A program that wm runs
// (wm program args + program args ...) starts with four more file descriptors:
//   3  its window's pixels: shared memory (SYS_SHM) as big as the screen
//   4  events from wm (struct wm_event)
//   5  requests to wm (struct wm_request)
//   6  acks from wm: a byte for each present, once wm has copied the picture (so it never tears)
// A window is width x height pixels at the start of the buffer, rows of width * 4 bytes, each
// pixel 0x00RRGGBB. Installed for ports as <velos/wm.h>; user/paint.c is a small example:
//
//   size_t size;
//   uint32_t *pixels = wm_pixels(&size);   // NULL: not started by wm
//   ... draw ...
//   wm_set_title("Paint");                  // optional; the default is the program's name
//   wm_present(width, height);              // the first one opens the window; when it
//                                           // returns, draw the next frame
//   struct wm_event e;
//   while (wm_event(&e)) ...                // never blocks
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define WM_FD_PIXELS   3
#define WM_FD_EVENTS   4
#define WM_FD_REQUESTS 5
#define WM_FD_ACKS     6

// A request to wm is one fixed-size struct, tagged by its type so that new kinds fit later.
// WM_REQ_PRESENT: "the buffer holds a width x height picture now: show it". A new size resizes
//   the window. With y0 < y1 only rows [y0, y1) changed since the last present of the same size,
//   and wm copies and redraws just those. wm copies the rows, then acks; the client must not draw
//   until the ack (wm_present waits for it).
// WM_REQ_TITLE: the window's title, shown in its bar. No ack. (The first 31 characters.)
// The others are for the desktop session (M27) and get no ack either:
// WM_REQ_PANEL: before the first present: this window is the panel. wm docks it at the top of the
//   screen, without a bar, always on top; it gets the pointer while the pointer is over it, and
//   WM_WINDOW events about the other programs' windows. Only one program can be the panel.
// WM_REQ_SPAWN: starts a program (`text`: its name and arguments, separated by spaces; a name
//   without a slash is looked up in /bin) with a window of its own, as the user wm runs as.
// WM_REQ_RAISE: (panel only) raises and focuses the window `width` (the id of a WM_WINDOW event).
// WM_REQ_QUIT: (panel only) ends wm with exit status `width`: 0 for a log out; init acts on
//   WM_EXIT_REBOOT and WM_EXIT_SHUTDOWN as they say.
// WM_REQ_CURSOR: (M28b) the pointer's shape while it is over this window: `width` is WM_CURSOR_ARROW
//   (the default) or WM_CURSOR_TEXT.
// WM_REQ_MAXIMIZE: this window fills the screen below the panel (`width` = 1), or goes back (0). wm
//   asks for the size with WM_RESIZE; the user can do it with the bar's middle box or a double click.
// WM_REQ_MINIMIZE: (panel only) hides the window `width` (the id of a WM_WINDOW event); WM_REQ_RAISE shows it.
// WM_REQ_LAYOUT: (M28a) the keyboard layout wm types with: `text` is its name ("us", "cz"); an
//   unknown name changes nothing.
enum { WM_REQ_PRESENT = 1, WM_REQ_TITLE, WM_REQ_PANEL, WM_REQ_SPAWN, WM_REQ_RAISE, WM_REQ_QUIT, WM_REQ_LAYOUT, WM_REQ_CURSOR,
       WM_REQ_MAXIMIZE, WM_REQ_MINIMIZE };
enum { WM_CURSOR_ARROW = 0, WM_CURSOR_TEXT = 1 };
enum { WM_EXIT_REBOOT = 10, WM_EXIT_SHUTDOWN = 11 };
struct wm_request {
    uint32_t type;
    uint32_t width, height, y0, y1; // WM_REQ_PRESENT (width is also RAISE's id and QUIT's status)
    char text[64];                  // TITLE and SPAWN: NUL-terminated (longer ones are cut)
};

enum { WM_KEY = 1, WM_POINTER, WM_CLOSE, WM_FOCUS, WM_WINDOW, WM_SCROLL, WM_RESIZE };
struct wm_event {
    uint32_t type;
    int32_t a, b, c; // WM_KEY: a = Linux key code, b = 1 pressed, 0 released; a held key repeats as presses.
                     //   c = 1: `text` is what the key types in the layout (UTF-8, empty if nothing);
                     //   c = 0: wm did not say (a client that makes its own events)
                     // WM_POINTER: a, b = position in the window, c = buttons (bit 0 left, 1 right, 2 middle);
                     //   (-1, -1) with no buttons: the pointer left the window
                     // WM_CLOSE: the close box was clicked (nothing else happens: the program should exit)
                     // WM_FOCUS: a = 1 the window is on top and gets the keys, 0 it lost them
                     // WM_SCROLL: the wheel turned over the window: a = notches (positive up), b, c = position in the window
                     // WM_RESIZE: wm wants the window to be a x b pixels (the user dragged an edge, or maximized
                     //   it): redraw at that size and present it (a program that ignores this keeps its size)
                     // WM_WINDOW (to the panel): window a opened or changed (b = 1; 2 if it is minimized) or is gone (b = 0);
                     //   c = 1 if it has the keys; text is its title
    char text[24];
};

// maps the window buffer and stores its size in bytes; NULL if wm did not start us
static inline uint32_t *wm_pixels(size_t *size)
{
    struct stat st;
    if (fstat(WM_FD_PIXELS, &st) < 0 || st.st_size <= 0)
        return NULL;
    void *p = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, WM_FD_PIXELS, 0);
    if (p == MAP_FAILED || fcntl(WM_FD_EVENTS, F_SETFL, O_NONBLOCK) < 0)
        return NULL;
    *size = st.st_size;
    return p;
}

// only rows [y0, y1) changed since the last present of this size (everything if y0 >= y1)
static inline int wm_present_rows(uint32_t width, uint32_t height, uint32_t y0, uint32_t y1)
{
    struct wm_request r = { .type = WM_REQ_PRESENT, .width = width, .height = height, .y0 = y0, .y1 = y1 };
    char ack;
    return write(WM_FD_REQUESTS, &r, sizeof(r)) == sizeof(r) && read(WM_FD_ACKS, &ack, 1) == 1 ? 0 : -1;
}

static inline int wm_present(uint32_t width, uint32_t height)
{
    return wm_present_rows(width, height, 0, 0);
}

// a request that has no ack: a number and a text
static inline int wm_send(uint32_t type, uint32_t number, const char *text)
{
    struct wm_request r = { .type = type, .width = number };
    for (int i = 0; text && i < (int)sizeof(r.text) - 1 && text[i]; i++)
        r.text[i] = text[i];
    return write(WM_FD_REQUESTS, &r, sizeof(r)) == sizeof(r) ? 0 : -1;
}

static inline int wm_set_title(const char *title) { return wm_send(WM_REQ_TITLE, 0, title); }
static inline int wm_panel(void)                  { return wm_send(WM_REQ_PANEL, 0, NULL); }
static inline int wm_spawn(const char *command)   { return wm_send(WM_REQ_SPAWN, 0, command); }
static inline int wm_raise(uint32_t id)           { return wm_send(WM_REQ_RAISE, id, NULL); }
static inline int wm_quit(uint32_t status)        { return wm_send(WM_REQ_QUIT, status, NULL); }
static inline int wm_layout(const char *name)     { return wm_send(WM_REQ_LAYOUT, 0, name); }
static inline int wm_cursor(uint32_t shape)       { return wm_send(WM_REQ_CURSOR, shape, NULL); }
static inline int wm_maximize(int on)             { return wm_send(WM_REQ_MAXIMIZE, on != 0, NULL); }
static inline int wm_minimize(uint32_t id)        { return wm_send(WM_REQ_MINIMIZE, id, NULL); }

// 1 and *e if an event was waiting, else 0
static inline int wm_event(struct wm_event *e)
{
    return read(WM_FD_EVENTS, e, sizeof(*e)) == sizeof(*e);
}
