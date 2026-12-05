#pragma once
// The window server's protocol (user/wm.c) and its client side. A program that wm runs
// (wm program args + program args ...) starts with four more file descriptors:
//   3  its window's pixels: shared memory (SYS_SHM) as big as the screen
//   4  events from wm (struct wm_event)
//   5  requests to wm (struct wm_present)
//   6  acks from wm: a byte for each present, once wm has copied the picture (so it never tears)
// A window is width x height pixels at the start of the buffer, rows of width * 4 bytes, each
// pixel 0x00RRGGBB. Installed for ports as <velos/wm.h>; user/paint.c is a small example:
//
//   size_t size;
//   uint32_t *pixels = wm_pixels(&size);   // NULL: not started by wm
//   ... draw ...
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

// "the buffer holds a width x height picture now: show it". A new size resizes the window.
// wm copies it, then acks; the client must not draw until the ack (wm_present waits for it).
struct wm_present { uint32_t width, height; };

enum { WM_KEY = 1, WM_POINTER, WM_CLOSE };
struct wm_event {
    uint32_t type;
    int32_t a, b, c; // WM_KEY: a = Linux key code, b = 1 pressed, 0 released
                     // WM_POINTER: a, b = position in the window, c = buttons (bit 0 left, 1 right, 2 middle)
                     // WM_CLOSE: the close box was clicked (nothing else happens: the program should exit)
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

static inline int wm_present(uint32_t width, uint32_t height)
{
    struct wm_present r = { width, height };
    char ack;
    return write(WM_FD_REQUESTS, &r, sizeof(r)) == sizeof(r) && read(WM_FD_ACKS, &ack, 1) == 1 ? 0 : -1;
}

// 1 and *e if an event was waiting, else 0
static inline int wm_event(struct wm_event *e)
{
    return read(WM_FD_EVENTS, e, sizeof(*e)) == sizeof(*e);
}
