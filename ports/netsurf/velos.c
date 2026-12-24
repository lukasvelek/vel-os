/* libnsfb's surface for VEL OS (M34a): the program's window in the window server (<velos/wm.h>). The surface is the
 * window's shared buffer itself; what was drawn is presented when the program next waits for input. wm draws the
 * pointer, so the library's own cursor is never plotted: it only keeps the position. */
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <velos/wm.h>

#include "libnsfb.h"
#include "libnsfb_event.h"
#include "libnsfb_plot.h"
#include "libnsfb_plot_util.h"

#include "nsfb.h"
#include "surface.h"
#include "plot.h"

static size_t buffer_size;
static int dirty0, dirty1;       /* the rows drawn since the last present */
static int presented_w, presented_h;
static int buttons;              /* as in the last WM_POINTER */
static bool held[256];           /* keys that are down, to release them when the window loses the keyboard */
static nsfb_event_t queue[64];   /* one event of wm can be several of libnsfb's */
static unsigned int qhead, qtail;

static void put(enum nsfb_event_type_e type, int a, int b)
{
    nsfb_event_t *e = &queue[qtail % 64];
    if (qtail - qhead == 64)
        return;
    memset(e, 0, sizeof(*e));
    e->type = type;
    if (type == NSFB_EVENT_MOVE_ABSOLUTE) {
        e->value.vector.x = a;
        e->value.vector.y = b;
    } else if (type == NSFB_EVENT_RESIZE) {
        e->value.resize.w = a;
        e->value.resize.h = b;
    } else if (type == NSFB_EVENT_CONTROL) {
        e->value.controlcode = a;
    } else {
        e->value.keycode = a;
    }
    qtail++;
}

/* Linux key codes that are the same in every layout, or that a Ctrl shortcut needs */
static int keycode(int code)
{
    static const char rows[] = "\0\0331234567890-=\b\tqwertyuiop[]\r\0asdfghjkl;'`\0\\zxcvbnm,./";
    switch (code) {
    case 29: return NSFB_KEY_LCTRL;
    case 97: return NSFB_KEY_RCTRL;
    case 42: return NSFB_KEY_LSHIFT;
    case 54: return NSFB_KEY_RSHIFT;
    case 56: return NSFB_KEY_LALT;
    case 100: return NSFB_KEY_RALT;
    case 57: return NSFB_KEY_SPACE;
    case 96: return NSFB_KEY_RETURN;
    case 102: return NSFB_KEY_HOME;
    case 103: return NSFB_KEY_UP;
    case 104: return NSFB_KEY_PAGEUP;
    case 105: return NSFB_KEY_LEFT;
    case 106: return NSFB_KEY_RIGHT;
    case 107: return NSFB_KEY_END;
    case 108: return NSFB_KEY_DOWN;
    case 109: return NSFB_KEY_PAGEDOWN;
    case 111: return NSFB_KEY_DELETE;
    case 63: return NSFB_KEY_F5;
    }
    return code > 0 && code < (int)sizeof(rows) - 1 ? (unsigned char)rows[code] : NSFB_KEY_UNKNOWN;
}

static void key(const struct wm_event *e)
{
    int code = keycode(e->a);
    bool ctrl = held[29] || held[97], alt = held[56]; /* not AltGr: it types */
    const unsigned char *t = (const unsigned char *)e->text;
    if (e->a > 0 && e->a < 256)
        held[e->a] = e->b;
    if (e->b && ctrl && ((t[0] >= 'a' && t[0] <= 'z') || (t[0] >= 'A' && t[0] <= 'Z')))
        code = t[0] | 0x20; /* the layout's letter, not the US one */
    if (!e->b || ctrl || alt || e->c != 1 || t[0] < 0x20 || t[0] == 0x7f) {
        if (code != NSFB_KEY_UNKNOWN)
            put(e->b ? NSFB_EVENT_KEY_DOWN : NSFB_EVENT_KEY_UP, code, 0);
        return;
    }
    /* what the key types in the layout, or the input method commits: NSFB_KEY_TEXT + each character (velos.patch) */
    for (int i = 0; i < (int)sizeof(e->text) && t[i];) {
        int n = t[i] < 0x80 ? 1 : t[i] < 0xe0 ? 2 : t[i] < 0xf0 ? 3 : 4;
        int c = n == 1 ? t[i] : t[i] & (0xff >> (n + 1));
        for (int k = 1; k < n && i + k < (int)sizeof(e->text) && t[i + k]; k++)
            c = c << 6 | (t[i + k] & 0x3f);
        put(NSFB_EVENT_KEY_DOWN, NSFB_KEY_TEXT + c, 0);
        i += n;
    }
}

static void translate(const struct wm_event *e)
{
    static const int mouse[] = { NSFB_KEY_MOUSE_1, NSFB_KEY_MOUSE_3, NSFB_KEY_MOUSE_2 };
    switch (e->type) {
    case WM_KEY:
        key(e);
        break;
    case WM_POINTER:
        if (e->a >= 0 && e->b >= 0)
            put(NSFB_EVENT_MOVE_ABSOLUTE, e->a, e->b);
        for (int i = 0; i < 3; i++)
            if ((e->c ^ buttons) & (1 << i))
                put((e->c >> i) & 1 ? NSFB_EVENT_KEY_DOWN : NSFB_EVENT_KEY_UP, mouse[i], 0);
        buttons = e->c;
        break;
    case WM_SCROLL:
        put(NSFB_EVENT_MOVE_ABSOLUTE, e->b, e->c);
        for (int n = abs(e->a) < 8 ? abs(e->a) : 8; n > 0; n--)
            put(NSFB_EVENT_KEY_DOWN, e->a > 0 ? NSFB_KEY_MOUSE_4 : NSFB_KEY_MOUSE_5, 0);
        break;
    case WM_FOCUS:
        for (int i = 0; !e->a && i < 256; i++)
            if (held[i]) {
                held[i] = false;
                if (keycode(i) != NSFB_KEY_UNKNOWN)
                    put(NSFB_EVENT_KEY_UP, keycode(i), 0);
            }
        break;
    case WM_RESIZE:
        if (e->a > 0 && e->b > 0)
            put(NSFB_EVENT_RESIZE, e->a, e->b);
        break;
    case WM_CLOSE:
        put(NSFB_EVENT_CONTROL, NSFB_CONTROL_QUIT, 0);
        break;
    }
}

static int velos_set_geometry(nsfb_t *nsfb, int width, int height, enum nsfb_format_e format)
{
    (void)format; /* wm has one: 0x00RRGGBB */
    if (buffer_size && (size_t)width * height * 4 > buffer_size)
        return -1;
    nsfb->width = width;
    nsfb->height = height;
    nsfb->format = NSFB_FMT_XRGB8888;
    select_plotters(nsfb);
    nsfb->linelen = width * 4;
    dirty0 = 0;
    dirty1 = height;
    return 0;
}

static int velos_initialise(nsfb_t *nsfb)
{
    nsfb->ptr = (uint8_t *)wm_pixels(&buffer_size);
    if (nsfb->ptr == NULL) {
        fprintf(stderr, "VEL OS: not started by the window server (wm)\n");
        return -1;
    }
    /* the asked size, or what the screen has room for */
    struct { uint32_t width, height, pitch, bpp; } fb;
    int fd = open("/dev/fbinfo", O_RDONLY);
    if (fd >= 0 && read(fd, &fb, sizeof(fb)) == sizeof(fb)) {
        if (nsfb->width > (int)fb.width)
            nsfb->width = fb.width;
        if (nsfb->height > (int)fb.height - 100)
            nsfb->height = fb.height - 100;
    }
    if (fd >= 0)
        close(fd);
    return velos_set_geometry(nsfb, nsfb->width, nsfb->height, nsfb->format);
}

static int velos_finalise(nsfb_t *nsfb)
{
    (void)nsfb;
    return 0;
}

static bool velos_input(nsfb_t *nsfb, nsfb_event_t *event, int timeout)
{
    struct pollfd p = { .fd = wm_first().events, .events = POLLIN }; /* wm.h: not always the ones it started with */
    struct wm_event e;

    if (qhead == qtail && dirty0 < dirty1) {
        bool all = presented_w != nsfb->width || presented_h != nsfb->height;
        if (wm_present_rows(nsfb->width, nsfb->height, all ? 0 : dirty0, all ? 0 : dirty1) < 0)
            put(NSFB_EVENT_CONTROL, NSFB_CONTROL_QUIT, 0); /* the window server is gone */
        presented_w = nsfb->width;
        presented_h = nsfb->height;
        dirty0 = nsfb->height;
        dirty1 = 0;
    }
    while (qhead == qtail) {
        int n = poll(&p, 1, timeout);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        if (wm_event(&e))
            translate(&e);
        else if (p.revents & (POLLHUP | POLLERR))
            put(NSFB_EVENT_CONTROL, NSFB_CONTROL_QUIT, 0);
        timeout = 0; /* an event of no interest: look once more, then let the program run its timers */
    }
    *event = queue[qhead++ % 64];
    return true;
}

static int velos_update(nsfb_t *nsfb, nsfb_bbox_t *box)
{
    int y0 = box->y0 > 0 ? box->y0 : 0, y1 = box->y1 < nsfb->height ? box->y1 : nsfb->height;
    if (y0 < y1) {
        dirty0 = y0 < dirty0 ? y0 : dirty0;
        dirty1 = y1 > dirty1 ? y1 : dirty1;
    }
    return 0;
}

static int velos_cursor(nsfb_t *nsfb, struct nsfb_cursor_s *cursor)
{
    (void)nsfb, (void)cursor;
    return true;
}

static const nsfb_surface_rtns_t velos_rtns = {
    .initialise = velos_initialise,
    .finalise = velos_finalise,
    .input = velos_input,
    .update = velos_update,
    .cursor = velos_cursor,
    .geometry = velos_set_geometry,
};

NSFB_SURFACE_DEF(velos, NSFB_SURFACE_ABLE, &velos_rtns)
