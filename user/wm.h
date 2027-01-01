#pragma once
// The window server's protocol (user/wm.c) and its client side. A program that wm runs
// (wm program args + program args ...) starts with four more file descriptors:
//   3  its window's pixels: shared memory (SYS_SHM) as big as the screen
//   4  events from wm (struct wm_event)
//   5  requests to wm (struct wm_request)
//   6  acks from wm: a byte for each present, once wm has copied the picture (so it never tears)
// More windows for the same program: wm_open_window (below).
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
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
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
//   without a slash is looked up in /bin) with a window of its own, as the user wm runs as. A backslash keeps the
//   character after it as it is, so a word can have spaces (wm_quote).
// WM_REQ_SPAWN_PART: `text` comes before that of the next WM_REQ_SPAWN: a command longer than one request (wm_spawn sends them)
// WM_REQ_RAISE: (panel only) raises and focuses the window `width` (the id of a WM_WINDOW event).
// WM_REQ_QUIT: (panel only) ends wm with exit status `width`: 0 for a log out; init acts on
//   WM_EXIT_REBOOT and WM_EXIT_SHUTDOWN as they say.
// WM_REQ_CURSOR: (M28b) the pointer's shape while it is over this window: `width` is WM_CURSOR_ARROW
//   (the default) or WM_CURSOR_TEXT.
// WM_REQ_MAXIMIZE: this window fills the screen below the panel (`width` = 1), or goes back (0). wm
//   asks for the size with WM_RESIZE; the user can do it with the bar's middle box or a double click.
// WM_REQ_MINIMIZE: hides the window that asks; from the panel the window `width` (the id of a WM_WINDOW event). WM_REQ_RAISE shows it.
// WM_REQ_RESOLUTION: (M28e) the screen shows `text` ("1024x768"): not bigger than the boot mode, and
//   only with virtio-gpu. Windows keep their places where they fit; the panel and maximized windows
//   get WM_RESIZE. The mode goes back to the boot one when wm exits.
// WM_REQ_UNLOCK: (M32c) only from the lock screen, the program wm itself started (`lock`, on Ctrl+Alt+L or after
//   the idle time in ~/.config/lock-idle) when the password was right: wm shows the desktop and the other
//   windows again. While wm is locked only that program is drawn and gets the keys and the pointer, and if it
//   dies without this request wm starts it again.
// WM_REQ_POPUP: (M32b) before the first present: this window is a popup (a menu): no bar, shown at the pointer
//   (kept on the screen), above the other windows and the panel, and it gets the pointer while it is over it.
//   A click anywhere else, or Escape, sends it WM_CLOSE (the click goes on to what is under it). One at a time:
//   a new popup closes the old. `width` = 1: it gets the keys while it is open; 2: it is a tooltip, which is only shown
//   and closes nothing.
// WM_REQ_POPUP_AT: before the program opens a popup: the popup goes by the rectangle at (`width`, `height`) in this
//   window, `y0` wide and `y1` high, not at the pointer. text[0] says where: 'b' under it from its left edge (above it
//   when there is no room), 'B' the same from its right edge, 'r' or 'l' beside it (the other side when there is no
//   room), 'a' over its middle, 'c' in the middle of the screen, a fifth down, whatever the rectangle. If this window is a popup itself, it stays open: the new one is its submenu.
// WM_REQ_POPUP with `width` 4: before the first present: this window has no bar and is always in the middle of the screen: the
//   greeter's, which also gets the wallpaper of new users under it (the lock screen is like this without asking).
// WM_REQ_POPUP with `width` 3: (the panel's program only) this window has its notifications: no bar, under the panel's right
//   end, over the windows and the dock, never given the keys; a click elsewhere leaves it.
// WM_REQ_DRAG: (M32b) while the left button is down in this window: a drag starts, `text` (a short label) follows
//   the pointer. The payload is the program's to leave where the target can read it (libvui: a file in /tmp).
//   When the button goes up over a window, this one too, that window gets WM_DROP (a, b = position in it); over
//   nothing, nothing happens. The dock gets it too, and while a drag moves over it as well, with c = 1 (-1, -1: it left);
//   c = 2: its own drag ended on the desktop (told before the button's release).
// WM_REQ_NOTIFY: gone, does nothing: notifications go to the panel (notify.h).
// WM_REQ_LAYOUT: (M28a) the keyboard layout wm types with: `text` is its name ("us", "cz"); an
//   unknown name changes nothing.
// WM_REQ_KILL: (M37b, panel only) Force quit: the program of window `width` (a WM_WINDOW id) is killed (SIGKILL); its
//   windows go away. A window of a program wm didn't start (a second window opened over WM_SOCKET) is left alone.
// WM_REQ_LOCK: (M37b, panel only) locks the screen, as Ctrl+Alt+L does.
// WM_REQ_SWITCH: (M55a, panel only) another user's turn at the screen: init shows the login screen, and this session goes
//   on without it. Only where $WM_CAN_SWITCH is set (not over the network).
// WM_REQ_MENU: (M37b) one item of the window's menus, `text` "Menu\tItem" or "Menu\tItem\tCtrl S" with its shortcut (a "-"
//   before the item: a separator over it), `height` its number (0, 1, ... in order; `y0` = 1 starts the list again); wm
//   passes them to the panel while the window has the keys
// WM_REQ_MENU_PICK: (panel only) the user picked item `height` of window `width`'s menus: wm sends it a WM_MENU.
// WM_REQ_DOCK: (M37c) before the first present: this window is the dock: no bar, centred at the bottom, on top; maximized
//   windows end above it. `width` = 1: it hides until the pointer reaches the bottom 2 px (sent again to change it)
// WM_REQ_APP: (M37c) the window's program name (`text`), for the dock (wm knows it already for programs it started)
// WM_REQ_CLOSE: (M37c, panel and dock only) sends window `width` a WM_CLOSE, as its close control does
// WM_REQ_RELOAD: (M37d) the settings (<velos/settings.h>) changed: wm reads its own and sends every window WM_RELOAD
// Input methods (M39b): one program is the input method (WM_REQ_IME before its first present). While it is on (Ctrl+Space,
// or WM_REQ_IME_TOGGLE) wm sends it the presses that would go to the window with the keys (not modifiers, not with
// Ctrl or Alt held, not Tab), and it answers with what that window gets:
// WM_REQ_IME: `width` 1: this program is the input method (the first time) and its window, the candidates, shows under
//   the caret of the window with the keys; 0: it hides. It never gets the keys or the pointer.
// WM_REQ_IME_PREEDIT: (input method only) `text` is being composed: the window with the keys gets WM_PREEDIT ("" ends it)
// WM_REQ_IME_COMMIT: (input method only) `text` (up to 23 bytes) is typed: the window gets WM_KEY a = 0, c = 1, `text`
// WM_REQ_IME_KEY: (input method only) a key it does not use goes on: WM_KEY a = `width`, pressed, `text`
// WM_REQ_IME_TOGGLE: `width` 0 off, 1 on, 2 the other way (the panel's indicator); the panel and the input method get WM_IME
// WM_REQ_CARET: the window's text caret is at (`width`, `height`), `y0` pixels high: the candidates go under it
// WM_REQ_CONFINE: (M54c) from velrun, before it starts an app without the permission for the user's files: from here on this
//   window may only ask for what concerns itself, not start programs or change the desktop. There is no way back; the
//   program's further windows are found out by /proc/PID/status, Confined
// WM_REQ_DESKTOP: before the first present: this window is the desktop: as big as the screen, no bar, under every window, never
//   raised. It draws the wallpaper itself and gets clicks, the wheel and drops where no window is; the keys (WM_FOCUS) after a
//   click on it, or when no window is open. Only one program can be the desktop; wm draws the wallpaper while there is none.
// WM_REQ_QUIT asks every window to close first (WM_CLOSE) and ends wm when they are gone; if one is still open
//   after 30 s (its program asked about unsaved work and the user kept it), the log out is cancelled.
enum { WM_REQ_PRESENT = 1, WM_REQ_TITLE, WM_REQ_PANEL, WM_REQ_SPAWN, WM_REQ_RAISE, WM_REQ_QUIT, WM_REQ_LAYOUT, WM_REQ_CURSOR,
       WM_REQ_MAXIMIZE, WM_REQ_MINIMIZE, WM_REQ_RESOLUTION, WM_REQ_UNLOCK, WM_REQ_POPUP, WM_REQ_DRAG, WM_REQ_NOTIFY,
       WM_REQ_KILL, WM_REQ_LOCK, WM_REQ_MENU, WM_REQ_MENU_PICK, WM_REQ_DOCK, WM_REQ_APP, WM_REQ_CLOSE, WM_REQ_RELOAD,
       WM_REQ_IME, WM_REQ_IME_PREEDIT, WM_REQ_IME_COMMIT, WM_REQ_IME_KEY, WM_REQ_IME_TOGGLE, WM_REQ_CARET,
       WM_REQ_POPUP_AT, WM_REQ_SWITCH, WM_REQ_CONFINE, WM_REQ_SPAWN_PART, WM_REQ_DESKTOP };
enum { WM_CURSOR_ARROW = 0, WM_CURSOR_TEXT = 1 };
enum { WM_EXIT_REBOOT = 10, WM_EXIT_SHUTDOWN = 11 };
struct wm_request {
    uint32_t type;
    uint32_t width, height, y0, y1; // WM_REQ_PRESENT (width is also RAISE's id and QUIT's status)
    char text[64];                  // TITLE and SPAWN: NUL-terminated (longer ones are cut)
};

enum { WM_KEY = 1, WM_POINTER, WM_CLOSE, WM_FOCUS, WM_WINDOW, WM_SCROLL, WM_RESIZE, WM_DROP, WM_MENU, WM_FORCE_QUIT, WM_APP, WM_RELOAD, WM_VEL_MENU,
       WM_PREEDIT, WM_IME };
struct wm_event {
    uint32_t type;
    int32_t a, b, c; // WM_KEY: a = Linux key code, b = 1 pressed, 0 released; a held key repeats as presses.
                     //   c = 1: `text` is what the key types in the layout (UTF-8, empty if nothing);
                     //   c = 0: wm did not say (a client that makes its own events)
                     // WM_POINTER: a, b = position in the window, c = buttons (bit 0 left, 1 right, 2 middle);
                     //   (-1, -1) with no buttons: the pointer left the window
                     // WM_CLOSE: the close box was clicked (nothing else happens: the program should exit); a = 1: WM_REQ_QUIT, a log out, asks
                     // WM_FOCUS: a = 1 the window is on top and gets the keys, 0 it lost them
                     // WM_DROP: a drag ended over the window: a, b = position in it (c = 1 or 2, to the dock: see WM_REQ_DRAG)
                     // WM_SCROLL: the wheel turned over the window: a = notches (positive up), b, c = position in the window
                     // WM_RESIZE: wm wants the window to be a x b pixels (the user dragged an edge, or maximized
                     //   it): redraw at that size and present it (a program that ignores this keeps its size). To the panel c is
                     //   the screen's height
                     // WM_WINDOW (to the panel): window a opened or changed (b = 1; 2 if it is minimized) or is gone (b = 0);
                     //   c = 1 if it has the keys; text is its title
                     // WM_MENU (M37b): to a window (c = 1): item a of its menus was picked. To the panel (c = 0): item a of window b's
                     //   menus, text "Menu\tItem" (c = 2: more of the text of the item before); a = -1: window b's menus start again (b = -1: no window has the keys)
                     // WM_FORCE_QUIT (to the panel): Ctrl+Alt+Esc was pressed
                     // WM_RELOAD (M37d): the settings changed (WM_REQ_RELOAD): read the ones you use again
                     // WM_VEL_MENU (M37e, to the panel): the Super key or Alt+F1: open the vel menu
                     // WM_PREEDIT (M39b): the input method's text being composed, `text`, to show at the caret ("" ends it)
                     // WM_IME (M39b, to the panel and the input method): a = 1 the input method is on, 0 off
                     // WM_APP (to the panel, M37c): window a's program is `text`; sent before each WM_WINDOW that opens or changes it
    char text[24];
};

// ---- windows ----
// A window is four descriptors. The program's first one is fds 3-6 (wm_first); more come from wm
// over a socket (wm_open_window, M28c). Each function below has a short form for the first window.
struct wm_window { int pixels, events, requests, acks; };

__attribute__((weak)) struct wm_window wm_first_window = { WM_FD_PIXELS, WM_FD_EVENTS, WM_FD_REQUESTS, WM_FD_ACKS }; // one for the whole program

static inline struct wm_window wm_first(void)
{
    return wm_first_window;
}

// maps the window buffer and stores its size in bytes; NULL if wm did not give us this window
static inline uint32_t *wm_window_pixels(const struct wm_window *w, size_t *size)
{
    struct stat st, ev;
    if (fstat(w->pixels, &st) < 0 || st.st_size <= 0 || fstat(w->events, &ev) < 0 || !S_ISFIFO(ev.st_mode)) // some other file of the program's
        return NULL;
    // the window is this program's alone: what it starts (a shell in a terminal, and programs from there) would draw into it
    const int fds[4] = { w->pixels, w->events, w->requests, w->acks };
    for (int i = 0; i < 4; i++)
        fcntl(fds[i], F_SETFD, FD_CLOEXEC);
    void *p = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, w->pixels, 0);
    if (p == MAP_FAILED || fcntl(w->events, F_SETFL, O_NONBLOCK) < 0)
        return NULL;
    *size = st.st_size;
    return (uint32_t *)p; // a cast, for C++ (M41: Qt's plug-in)
}

// only rows [y0, y1) changed since the last present of this size (everything if y0 >= y1)
static inline int wm_window_present_rows(const struct wm_window *w, uint32_t width, uint32_t height, uint32_t y0, uint32_t y1)
{
    struct wm_request r = { .type = WM_REQ_PRESENT, .width = width, .height = height, .y0 = y0, .y1 = y1 };
    char ack;
    return write(w->requests, &r, sizeof(r)) == sizeof(r) && read(w->acks, &ack, 1) == 1 ? 0 : -1;
}

// a request that has no ack: a number and a text
static inline int wm_window_send(const struct wm_window *w, uint32_t type, uint32_t number, const char *text)
{
    struct wm_request r = { .type = type, .width = number };
    for (int i = 0; text && i < (int)sizeof(r.text) - 1 && text[i]; i++)
        r.text[i] = text[i];
    return write(w->requests, &r, sizeof(r)) == sizeof(r) ? 0 : -1;
}

// 1 and *e if an event was waiting, else 0
static inline int wm_window_event(const struct wm_window *w, struct wm_event *e)
{
    return read(w->events, e, sizeof(*e)) == sizeof(*e);
}

// Another window for this program (M28c). wm listens on the socket named by $WM_SOCKET (it sets it
// for the programs it starts) and answers a connection with the four descriptors, one message each,
// SCM_RIGHTS. -1 if there is no wm, or too many windows. Close the four when done: wm sees that
// and the window is gone.
static inline int wm_open_window(struct wm_window *w)
{
    const char *path = getenv("WM_SOCKET");
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    if (path == NULL || strlen(path) >= sizeof(a.sun_path))
        return -1;
    strcpy(a.sun_path, path);
    int s = socket(AF_UNIX, SOCK_STREAM, 0), fds[4], n = 0;
    if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof(a)) < 0)
    {
        if (s >= 0)
            close(s);
        return -1;
    }
    for (; n < 4; n++)
    {
        char byte;
        struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
        union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
        struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
        struct cmsghdr *h;
        if (recvmsg(s, &m, 0) != 1 || (h = CMSG_FIRSTHDR(&m)) == NULL || h->cmsg_type != SCM_RIGHTS)
            break;
        memcpy(&fds[n], CMSG_DATA(h), sizeof(int));
    }
    close(s);
    if (n < 4)
    {
        while (n-- > 0)
            close(fds[n]);
        return -1;
    }
    *w = (struct wm_window){ fds[0], fds[1], fds[2], fds[3] };
    return 0;
}

static inline void wm_close_window(struct wm_window *w)
{
    close(w->pixels);
    close(w->events);
    close(w->requests);
    close(w->acks);
    w->pixels = w->events = w->requests = w->acks = -1;
}

// ---- the first window ----
static inline uint32_t *wm_pixels(size_t *size)
{
    uint32_t *p = wm_window_pixels(&wm_first_window, size);
    if (p == NULL && wm_open_window(&wm_first_window) == 0) // not started by wm but by another program: asks for one
        p = wm_window_pixels(&wm_first_window, size);
    return p;
}

static inline int wm_present_rows(uint32_t width, uint32_t height, uint32_t y0, uint32_t y1)
{
    struct wm_window w = wm_first();
    return wm_window_present_rows(&w, width, height, y0, y1);
}

static inline int wm_present(uint32_t width, uint32_t height)
{
    return wm_present_rows(width, height, 0, 0);
}

static inline int wm_send(uint32_t type, uint32_t number, const char *text)
{
    struct wm_window w = wm_first();
    return wm_window_send(&w, type, number, text);
}

static inline int wm_set_title(const char *title) { return wm_send(WM_REQ_TITLE, 0, title); }
static inline int wm_panel(void)                  { return wm_send(WM_REQ_PANEL, 0, NULL); }
static inline int wm_spawn(const char *command)
{
    const size_t part = sizeof(((struct wm_request *)0)->text) - 1;
    for (; strlen(command) > part; command += part)
        if (wm_send(WM_REQ_SPAWN_PART, 0, command) < 0)
            return -1;
    return wm_send(WM_REQ_SPAWN, 0, command);
}
// `word` as one word of a wm_spawn command, whatever is in it; returns out (cut if it does not fit)
static inline char *wm_quote(char *out, size_t size, const char *word)
{
    size_t n = 0;
    for (; *word && n + 2 < size; word++)
    {
        if (*word == ' ' || *word == '\\')
            out[n++] = '\\';
        out[n++] = *word;
    }
    out[n] = '\0';
    return out;
}
static inline int wm_raise(uint32_t id)           { return wm_send(WM_REQ_RAISE, id, NULL); }
static inline int wm_quit(uint32_t status)        { return wm_send(WM_REQ_QUIT, status, NULL); }
static inline int wm_layout(const char *name)     { return wm_send(WM_REQ_LAYOUT, 0, name); }
static inline int wm_cursor(uint32_t shape)       { return wm_send(WM_REQ_CURSOR, shape, NULL); }
static inline int wm_maximize(int on)             { return wm_send(WM_REQ_MAXIMIZE, on != 0, NULL); }
static inline int wm_minimize(uint32_t id)        { return wm_send(WM_REQ_MINIMIZE, id, NULL); }
static inline int wm_resolution(const char *mode) { return wm_send(WM_REQ_RESOLUTION, 0, mode); }
static inline int wm_unlock(void)                 { return wm_send(WM_REQ_UNLOCK, 0, NULL); }
static inline int wm_popup(void)                  { return wm_send(WM_REQ_POPUP, 0, NULL); }
static inline int wm_drag(const char *label)      { return wm_send(WM_REQ_DRAG, 0, label); }
static inline int wm_kill(uint32_t id)            { return wm_send(WM_REQ_KILL, id, NULL); }
static inline int wm_switch_user(void)            { return wm_send(WM_REQ_SWITCH, 0, NULL); }
static inline int wm_lock(void)                   { return wm_send(WM_REQ_LOCK, 0, NULL); }
static inline int wm_close(uint32_t id)           { return wm_send(WM_REQ_CLOSE, id, NULL); }
static inline int wm_reload(void)                 { return wm_send(WM_REQ_RELOAD, 0, NULL); }
static inline int wm_menu_pick(uint32_t id, uint32_t item) { struct wm_request r = { .type = WM_REQ_MENU_PICK, .width = id, .height = item }; return write(WM_FD_REQUESTS, &r, sizeof(r)) == sizeof(r) ? 0 : -1; }

static inline int wm_event(struct wm_event *e)
{
    struct wm_window w = wm_first();
    return wm_window_event(&w, e);
}
