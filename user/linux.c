// linux (M50c): runs a Linux desktop program from /compat/linux:   linux xterm   linux gtk4-widget-factory
// The first one starts a server that stays until wm ends. It speaks Wayland to the programs (the socket wayland-0 in
// $XDG_RUNTIME_DIR), and each of their windows is one of wm's. X11 programs reach it through the distribution's own Xwayland,
// started at the first connection to its display; xwm.h is that X server's window manager. docs/DESIGN.md, "How M50c works".
// Everything a program says is checked: a wrong message ends its connection, never the server.
// shortcut: no pointer lock (3D games), no drag and drop between programs, a program's own pointer pictures are not shown (only
// wm's arrow and text shapes), scale 1 or 2 (125 % is 1, 150 % too), and text from the input method doesn't reach the programs
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <velos/settings.h>
#include <velos/theme.h>
#include <velos/wm.h>

#define ROOT "/compat/linux"
#define MAX_CONNS 32
#define MAX_VIEWS 32
#define MAX_KIDS 16
#define MAX_SIZE 8192 // pixels, a side of a buffer
#define CLIP_MAX 65536

// what an object of a client is
enum type { NONE, DISPLAY, REGISTRY, CALLBACK, COMPOSITOR, REGION, SHM, POOL, BUFFER, SURFACE, SUBCOMPOSITOR, SUBSURFACE, SEAT, POINTER,
            KEYBOARD, TOUCH, OUTPUT, DATA_MANAGER, DATA_SOURCE, DATA_DEVICE, DATA_OFFER, WM_BASE, POSITIONER, XDG_SURFACE, TOPLEVEL,
            POPUP, DECO_MANAGER, DECO, KDE_MANAGER, KDE_DECO, SHAPES, SHAPE_DEVICE };

// a connection: a Wayland client's, or ours to Xwayland as its window manager
struct conn {
    int fd;                         // -1: free
    bool dead;
    uint8_t in[65536], *out;
    size_t nin, nout, out_cap;
    int in_fds[64], out_fds[64], nin_fds, nout_fds;
    struct obj { uint8_t type; uint8_t version; void *p; } *objs; // by id
    uint32_t nobjs, next_offer;
};

struct pool { int refs, fd; uint8_t *map; size_t size; };
struct buffer { struct pool *pool; uint32_t id; int w, h, stride; size_t offset; bool alpha; };
struct positioner { int w, h, ax, ay, aw, ah, anchor, gravity, dx, dy; };
struct source { char mimes[24][64]; int n; struct conn *c; uint32_t id; };
struct region { int x0, y0, x1, y1; };

struct surface {
    struct conn *c;
    uint32_t id;
    struct buffer *pending;         // attached, until the commit
    bool attached, alpha;
    uint32_t *px;                   // our copy of its picture, bw x bh; NULL: not shown
    int bw, bh, scale, next_scale;
    int d0, d1;                     // rows changed since the last commit, in the surface's coordinates
    uint32_t *callbacks;            // wl_surface.frame: told at the next tick
    int ncallbacks, nsent;          // of them, committed
    struct region input;            // where it takes the pointer
    bool has_input;
    struct surface *parent, *kids[MAX_KIDS]; // subsurfaces, bottom to top; the first `under` are below this one
    int nkids, under, x, y;         // x, y: where in the parent
    int gx, gy, gw, gh;             // xdg_surface's window geometry: the window without its shadow; gw 0: all of it
    uint32_t xdg, role;             // object ids: xdg_surface, xdg_toplevel or xdg_popup
    bool configured;
    struct view *v;
};

// one of wm's windows, showing a surface and its subsurfaces
struct view {
    struct surface *s;              // NULL: free
    struct view *parent;            // a popup's
    struct xwin *x;                 // an X11 window's
    struct wm_window w;
    uint32_t *px;
    size_t size;
    bool popup, keys, menu, open, maximized, closing;
    struct positioner at;           // a popup's place
    char title[64], app[24];
    int pw, ph, d0, d1;             // what wm shows; the rows to show again
    int buttons;
    long long escape_at;            // an X11 menu that wm closed: Escape goes to it then, if it is still there
};

static struct conn conns[MAX_CONNS];
struct xwin;
static struct view views[MAX_VIEWS];
static int wl_listener = -1, x_listener = -1, x_display = -1;
static int S = 1, screen_w = 1280, screen_h = 800;
static uint32_t serial, background;

static void load_theme(void)
{
    char name[16];
    vel_setting("theme", name, sizeof(name), "dark");
    background = vel_theme_named(name)->window;
}
static struct surface *kb_focus, *ptr_focus;
static struct view *active;         // the window that has the keys
static uint8_t keys_down[32];
static uint32_t mods_down, mods_locked = 16; // xkb's bits; Num Lock is on
static int keymap_fd = -1, keymap_size;
static struct source *selection;    // a program's; NULL: what VEL OS's clipboard file holds
static struct stat clip_seen;
static bool clip_any;
// clipboard text on its way: to a program (out) or from one
static struct transfer { int fd; bool out; char *buf; size_t n, done; } transfers[16];

static void x_view_ready(struct surface *s);
static void x_surface_gone(struct surface *s);
static void x_close(struct view *v);
static void x_hide(struct view *v);
static void x_resize(struct view *v, int w, int h);
static void x_focus(struct view *v);
static void x_clipboard_changed(void);
static void view_close(struct view *v);

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void *xalloc(void *old, size_t n)
{
    void *p = realloc(old, n);
    if (p == NULL)
        exit(1);
    return p;
}

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }

// ---- connections ----

static void conn_flush(struct conn *c)
{
    while (!c->dead && c->nout > 0)
    {
        struct iovec iov = { c->out, c->nout };
        union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int) * 28)]; } u;
        struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1 };
        int nf = imin(c->nout_fds, 28);
        if (nf > 0)
        {
            memset(&u, 0, sizeof(u));
            m.msg_control = u.buf;
            m.msg_controllen = CMSG_SPACE(sizeof(int) * nf);
            u.h.cmsg_level = SOL_SOCKET;
            u.h.cmsg_type = SCM_RIGHTS;
            u.h.cmsg_len = CMSG_LEN(sizeof(int) * nf);
            memcpy(CMSG_DATA(&u.h), c->out_fds, sizeof(int) * nf);
        }
        ssize_t n = sendmsg(c->fd, &m, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
        {
            c->dead = c->dead || errno != EAGAIN;
            return;
        }
        for (int i = 0; i < nf; i++)
            close(c->out_fds[i]);
        memmove(c->out_fds, c->out_fds + nf, sizeof(int) * (c->nout_fds - nf));
        c->nout_fds -= nf;
        memmove(c->out, c->out + n, c->nout - n);
        c->nout -= n;
    }
}

static void conn_send(struct conn *c, const void *data, size_t n)
{
    if (c->nout + n > 4 << 20) // it doesn't read: gone
        c->dead = true;
    if (c->dead)
        return;
    if (c->nout + n > c->out_cap)
        c->out = xalloc(c->out, c->out_cap = (c->nout + n) * 2);
    memcpy(c->out + c->nout, data, n);
    c->nout += n;
}

// what is there to read; false: the other end closed it
static bool conn_fill(struct conn *c)
{
    if (c->nin == sizeof(c->in))
        return true;
    struct iovec iov = { c->in + c->nin, sizeof(c->in) - c->nin };
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int) * 28)]; } u;
    struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
    ssize_t n = recvmsg(c->fd, &m, MSG_DONTWAIT);
    if (n <= 0)
        return n < 0 && (errno == EAGAIN || errno == EINTR);
    c->nin += n;
    for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h != NULL; h = CMSG_NXTHDR(&m, h))
        if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS)
            for (size_t i = 0; i < (h->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++)
            {
                int fd;
                memcpy(&fd, CMSG_DATA(h) + i * sizeof(int), sizeof(int));
                fcntl(fd, F_SETFD, FD_CLOEXEC);
                if (c->nin_fds < 64)
                    c->in_fds[c->nin_fds++] = fd;
                else
                    close(fd);
            }
    return true;
}

// ---- the wire ----

// an event: types is "u" number, "s" string, "a" array of n numbers (int n, uint32_t *), "f" a descriptor (it is closed when sent)
static void event(struct conn *c, uint32_t id, int opcode, const char *types, ...)
{
    uint8_t buf[4096];
    size_t n = 8;
    va_list ap;
    va_start(ap, types);
    for (; *types; types++)
    {
        if (*types == 'u')
        {
            uint32_t u = va_arg(ap, uint32_t);
            memcpy(buf + n, &u, 4);
            n += 4;
        }
        else if (*types == 'f')
        {
            int fd = va_arg(ap, int);
            if (c->nout_fds < 64)
                c->out_fds[c->nout_fds++] = fd;
            else
                close(fd), c->dead = true;
        }
        else
        {
            uint32_t len;
            const void *data;
            if (*types == 'a')
                len = 4 * va_arg(ap, int), data = va_arg(ap, uint32_t *);
            else
                data = va_arg(ap, const char *), len = strlen(data) + 1;
            memcpy(buf + n, &len, 4);
            memset(buf + n + 4 + (len & ~3u), 0, 4);
            memcpy(buf + n + 4, data, len);
            n += 4 + ((len + 3) & ~3u);
        }
    }
    va_end(ap);
    uint32_t head[2] = { id, (uint32_t)n << 16 | (uint32_t)opcode };
    memcpy(buf, head, 8);
    conn_send(c, buf, n);
}

static void protocol_error(struct conn *c, uint32_t id, const char *what)
{
    if (c->dead)
        return;
    fprintf(stderr, "linux: a program's mistake (object %u): %s\n", id, what);
    event(c, 1, 0, "uus", id, 1, what);
    conn_flush(c);
    c->dead = true;
}

// a request's arguments, in order; what doesn't fit is an error and reads as 0
struct args { struct conn *c; uint32_t id; const uint8_t *p, *end; };

static uint32_t num(struct args *a)
{
    uint32_t u = 0;
    if (a->end - a->p < 4)
        protocol_error(a->c, a->id, "a short message");
    else
        memcpy(&u, a->p, 4), a->p += 4;
    return u;
}

static const char *str(struct args *a) // "" for none
{
    uint32_t len = num(a);
    const char *s = (const char *)a->p;
    if (len == 0)
        return "";
    if (len > (size_t)(a->end - a->p) || s[len - 1] != '\0')
    {
        protocol_error(a->c, a->id, "a bad string");
        return "";
    }
    a->p += (len + 3) & ~3u;
    if (a->p > a->end)
        a->p = a->end;
    return s;
}

static int take_fd(struct args *a) // -1 and an error if none came
{
    struct conn *c = a->c;
    if (c->nin_fds == 0)
    {
        protocol_error(c, a->id, "a descriptor is missing");
        return -1;
    }
    int fd = c->in_fds[0];
    memmove(c->in_fds, c->in_fds + 1, sizeof(int) * --c->nin_fds);
    return fd;
}

// the program's object id of a type, or NULL (an error unless it is 0 and may be none)
static void *object(struct args *a, enum type t, bool optional)
{
    uint32_t id = num(a);
    if (id < a->c->nobjs && a->c->objs[id].type == t)
        return a->c->objs[id].p;
    if (id != 0 || !optional)
        protocol_error(a->c, id, "not such an object");
    return NULL;
}

static uint32_t new_object(struct args *a, enum type t, int version, void *p)
{
    struct conn *c = a->c;
    uint32_t id = num(a);
    if (c->dead || id == 0 || id > 1 << 20 || (id < c->nobjs && c->objs[id].type != NONE))
    {
        protocol_error(c, id, "a bad new object");
        return 0;
    }
    if (id >= c->nobjs)
    {
        c->objs = xalloc(c->objs, (id + 64) * sizeof(*c->objs));
        memset(c->objs + c->nobjs, 0, (id + 64 - c->nobjs) * sizeof(*c->objs));
        c->nobjs = id + 64;
    }
    c->objs[id] = (struct obj){ (uint8_t)t, (uint8_t)version, p };
    return id;
}

static void drop_object(struct conn *c, uint32_t id)
{
    c->objs[id] = (struct obj){ 0 };
    event(c, 1, 1, "u", id);
}

// to each of the client's objects of a type
#define EACH(c, t, i) for (uint32_t i = 1; (c) != NULL && i < (c)->nobjs; i++) if ((c)->objs[i].type == (t))

// ---- clipboard ----

static void clip_path(char *path, size_t n)
{
    snprintf(path, n, "/tmp/clipboard-%d", (int)getuid()); // libvui's
}

static char *clip_read(size_t *n)
{
    char path[64], *text = xalloc(NULL, CLIP_MAX + 1);
    clip_path(path, sizeof(path));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t r = fd >= 0 ? read(fd, text, CLIP_MAX) : 0;
    if (fd >= 0)
        close(fd);
    *n = r > 0 ? r : 0;
    text[*n] = '\0';
    return text;
}

static bool is_text(const char *mime)
{
    return strcmp(mime, "text/plain;charset=utf-8") == 0 || strcmp(mime, "UTF8_STRING") == 0 || strcmp(mime, "text/plain") == 0;
}

static void offer_selection(struct conn *c)
{
    static const char *const text[] = { "text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING" };
    EACH(c, DATA_DEVICE, dev)
    {
        if (selection == NULL && !clip_any)
        {
            event(c, dev, 5, "u", 0);
            continue;
        }
        uint32_t id = 0xFF000000 + c->next_offer++; // a server's own object: it has no state but the current selection
        event(c, dev, 0, "u", id);
        for (int i = 0; i < (selection ? selection->n : 5); i++)
            event(c, id, 0, "s", selection ? selection->mimes[i] : text[i]);
        event(c, dev, 5, "u", id);
    }
}

static void transfer(int fd, bool out, char *buf, size_t n)
{
    for (int i = 0; i < 16; i++)
        if (transfers[i].fd < 0)
        {
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
            transfers[i] = (struct transfer){ fd, out, buf, n, 0 };
            return;
        }
    close(fd);
    free(buf);
}

static void clip_send(int fd) // VEL OS's clipboard to a program
{
    size_t n;
    char *text = clip_read(&n);
    transfer(fd, true, text, n);
}

// text a Linux program copied
static void clip_store(const char *text, size_t n)
{
    char path[64];
    clip_path(path, sizeof(path));
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    if (write(fd, text, imin(n, CLIP_MAX)) < 0)
        perror("linux: clipboard");
    clip_any = true;
    fstat(fd, &clip_seen);
    close(fd);
    x_clipboard_changed();
}

static void run_transfer(struct transfer *t)
{
    ssize_t n = 0;
    if (t->out && t->done < t->n)
        n = write(t->fd, t->buf + t->done, t->n - t->done);
    else if (!t->out)
        n = read(t->fd, t->buf + t->n, CLIP_MAX - t->n);
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (n > 0)
        *(t->out ? &t->done : &t->n) += n;
    if (n <= 0 || (t->out ? t->done == t->n : t->n == CLIP_MAX))
    {
        if (!t->out && t->n > 0)
            clip_store(t->buf, t->n);
        close(t->fd);
        free(t->buf);
        t->fd = -1;
    }
}

static void set_selection(struct source *s)
{
    if (selection != NULL && selection != s && !selection->c->dead)
        event(selection->c, selection->id, 2, ""); // cancelled
    selection = s;
    for (int i = 0; s != NULL && i < s->n; i++)
        if (is_text(s->mimes[i]))
        {
            int p[2];
            if (pipe2(p, O_CLOEXEC) < 0)
                break;
            event(s->c, s->id, 1, "sf", s->mimes[i], p[1]);
            transfer(p[0], false, xalloc(NULL, CLIP_MAX), 0);
            break;
        }
    if (kb_focus != NULL)
        offer_selection(kb_focus->c);
}

// a program of VEL OS may have copied something while no Linux window had the keys
static void clip_look(void)
{
    char path[64];
    struct stat st;
    clip_path(path, sizeof(path));
    if (stat(path, &st) < 0 || (clip_any && st.st_ino == clip_seen.st_ino && st.st_mtime == clip_seen.st_mtime && st.st_size == clip_seen.st_size))
        return;
    clip_seen = st;
    clip_any = true;
    set_selection(NULL);
    x_clipboard_changed();
}

// ---- input ----

static void send_mods(struct conn *c)
{
    EACH(c, KEYBOARD, k)
        event(c, k, 4, "uuuuu", ++serial, mods_down, 0, mods_locked, 0);
}

static void focus_keys(struct surface *s)
{
    if (s == kb_focus)
        return;
    if (kb_focus != NULL)
        EACH(kb_focus->c, KEYBOARD, k)
            event(kb_focus->c, k, 2, "uu", ++serial, kb_focus->id);
    kb_focus = s;
    memset(keys_down, 0, sizeof(keys_down));
    mods_down = 0;
    if (s == NULL)
        return;
    clip_look();
    offer_selection(s->c);
    EACH(s->c, KEYBOARD, k)
        event(s->c, k, 1, "uua", ++serial, s->id, 0, &serial);
    send_mods(s->c);
}

static void send_key(int code, bool down)
{
    struct surface *s = kb_focus;
    if (code <= 0 || code > 255 || s == NULL || (down && (keys_down[code / 8] >> code % 8 & 1))) // wm repeats a held key, programs do it themselves
        return;
    keys_down[code / 8] = down ? keys_down[code / 8] | 1 << code % 8 : keys_down[code / 8] & ~(1 << code % 8);
    EACH(s->c, KEYBOARD, k)
        event(s->c, k, 3, "uuuu", ++serial, (uint32_t)now_ms(), code, down);
    static const struct { uint8_t code, bit; } mods[] = { { 42, 1 }, { 54, 1 }, { 29, 4 }, { 97, 4 }, { 56, 8 }, { 100, 128 }, { 125, 64 }, { 126, 64 } };
    uint32_t old = mods_down, locked = mods_locked;
    mods_down = 0;
    for (size_t i = 0; i < sizeof(mods) / sizeof(mods[0]); i++)
        if (keys_down[mods[i].code / 8] >> mods[i].code % 8 & 1)
            mods_down |= mods[i].bit;
    if (down && code == 58)
        mods_locked ^= 2;
    if (down && code == 69)
        mods_locked ^= 16;
    if (old != mods_down || locked != mods_locked)
        send_mods(s->c);
}

static int logical_w(const struct surface *s) { return s->bw / s->scale; }
static int logical_h(const struct surface *s) { return s->bh / s->scale; }

// the topmost surface of the tree that takes the pointer at (*x, *y), which become its own coordinates
static struct surface *surface_at(struct surface *s, int *x, int *y)
{
    for (int i = s->nkids; i >= 0; i--)
        if (i == s->under)
        {
            if (s->px != NULL && *x >= 0 && *y >= 0 && *x < logical_w(s) && *y < logical_h(s)
                && (!s->has_input || (*x >= s->input.x0 && *y >= s->input.y0 && *x < s->input.x1 && *y < s->input.y1)))
                return s;
            if (i > 0)
                goto kid;
        }
        else if (i > 0)
        {
        kid:;
            struct surface *k = s->kids[i - 1];
            int kx = *x - k->x, ky = *y - k->y;
            struct surface *hit = surface_at(k, &kx, &ky);
            if (hit != NULL)
                return *x = kx, *y = ky, hit;
        }
    return NULL;
}

static void focus_pointer(struct surface *s, int x, int y)
{
    if (s == ptr_focus)
        return;
    if (ptr_focus != NULL)
        EACH(ptr_focus->c, POINTER, p)
        {
            event(ptr_focus->c, p, 1, "uu", ++serial, ptr_focus->id);
            if (ptr_focus->c->objs[p].version >= 5)
                event(ptr_focus->c, p, 5, "");
        }
    ptr_focus = s;
    if (s != NULL)
        EACH(s->c, POINTER, p)
        {
            event(s->c, p, 0, "uuuu", ++serial, s->id, x * 256, y * 256);
            if (s->c->objs[p].version >= 5)
                event(s->c, p, 5, "");
        }
}

static void surface_origin(const struct surface *s, int *x, int *y) // in its window's root surface
{
    for (*x = *y = 0; s->parent != NULL; s = s->parent)
        *x += s->x, *y += s->y;
}

static void pointer(struct view *v, int px, int py, int buttons)
{
    if (px == -1 && py == -1 && buttons == 0)
    {
        v->buttons = 0;
        return focus_pointer(NULL, 0, 0);
    }
    int x = px / S + v->s->gx, y = py / S + v->s->gy;
    struct surface *s = ptr_focus;
    if (v->buttons != 0 && s != NULL) // a held button keeps the surface it went down on
    {
        int ox, oy;
        surface_origin(s, &ox, &oy);
        x -= ox, y -= oy;
    }
    else
    {
        s = surface_at(v->s, &x, &y);
        focus_pointer(s, x, y);
    }
    if (s == NULL)
        return;
    uint32_t t = (uint32_t)now_ms();
    static const int codes[] = { 0x110, 0x111, 0x112 };
    EACH(s->c, POINTER, p)
    {
        event(s->c, p, 2, "uuu", t, x * 256, y * 256);
        for (int b = 0; b < 3; b++)
            if ((buttons ^ v->buttons) >> b & 1)
                event(s->c, p, 3, "uuuu", ++serial, t, codes[b], buttons >> b & 1);
        if (s->c->objs[p].version >= 5)
            event(s->c, p, 5, "");
    }
    v->buttons = buttons;
}

static void scroll(int notches)
{
    if (ptr_focus != NULL)
        EACH(ptr_focus->c, POINTER, p)
        {
            bool v5 = ptr_focus->c->objs[p].version >= 5;
            if (v5)
            {
                event(ptr_focus->c, p, 6, "u", 0);            // a wheel
                event(ptr_focus->c, p, 8, "uu", 0, -notches);
            }
            event(ptr_focus->c, p, 4, "uuu", (uint32_t)now_ms(), 0, -notches * 10 * 256);
            if (v5)
                event(ptr_focus->c, p, 5, "");
        }
}

static void make_keymap(void)
{
    static const char *const names[][2] = { { "pl", "pl" }, { "cz", "cz" }, { "sk", "sk" }, { "de", "de" }, { "fr", "fr" }, { "ru", "ru" } };
    char layout[16] = "", text[512], path[] = "/tmp/linux-keymap-XXXXXX";
    const char *xkb = "us";
    if (!vel_setting("layout", layout, sizeof(layout), ""))
    {
        FILE *f = fopen("/etc/keymap", "r");
        if (f != NULL && fscanf(f, "%15s", layout) != 1)
            layout[0] = '\0';
        if (f != NULL)
            fclose(f);
    }
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strcmp(layout, names[i][0]) == 0)
            xkb = names[i][1];
    // the programs' own xkb-data fills in the includes
    keymap_size = snprintf(text, sizeof(text), "xkb_keymap {\nxkb_keycodes { include \"evdev+aliases(qwerty)\" };\nxkb_types { include \"complete\" };\n"
        "xkb_compatibility { include \"complete\" };\nxkb_symbols { include \"pc+%s+inet(evdev)\" };\n};\n", xkb) + 1;
    if (keymap_fd >= 0)
        close(keymap_fd);
    keymap_fd = mkstemp(path);
    if (keymap_fd < 0 || unlink(path) < 0 || write(keymap_fd, text, keymap_size) != keymap_size)
        perror("linux: keymap");
    fcntl(keymap_fd, F_SETFD, FD_CLOEXEC);
}

static void send_keymap(struct conn *c, uint32_t id)
{
    int fd = fcntl(keymap_fd, F_DUPFD_CLOEXEC, 0);
    if (fd >= 0)
        event(c, id, 0, "ufu", 1, fd, keymap_size);
}

// ---- windows ----

static struct surface *root_of(struct surface *s)
{
    while (s->parent != NULL)
        s = s->parent;
    return s;
}

static void view_dirty(struct view *v, int y0, int y1)
{
    v->d0 = v->d0 < v->d1 ? imin(v->d0, y0) : y0;
    v->d1 = imax(v->d1, y1);
}

// the surface's rows [y0, y1) changed: its window shows them again
static void surface_dirty(struct surface *s, int y0, int y1)
{
    struct surface *r = root_of(s);
    int x, y;
    surface_origin(s, &x, &y);
    if (r->v != NULL)
        view_dirty(r->v, imax(y0 + y - r->gy, 0) * S, imax(y1 + y - r->gy, 0) * S);
}

static uint32_t over(uint32_t top, uint32_t under) // premultiplied alpha
{
    uint32_t a = 255 - (top >> 24);
    if (a == 0)
        return top;
    uint32_t rb = ((under & 0xFF00FF) * a + 0x800080) >> 8 & 0xFF00FF, g = ((under & 0xFF00) * a + 0x8000) >> 8 & 0xFF00;
    return top + rb + g;
}

// s with its picture's corner at (x, y) of the window (w pixels wide), rows [y0, y1)
static void paint(uint32_t *out, int w, int y0, int y1, struct surface *s, int x, int y)
{
    for (int i = 0; i <= s->nkids; i++)
    {
        if (i == s->under && s->px != NULL)
        {
            int x0 = imax(x, 0), x1 = imin(x + logical_w(s) * S, w), n = x1 - x0;
            for (int row = imax(y, y0); n > 0 && row < imin(y + logical_h(s) * S, y1); row++)
            {
                const uint32_t *src = s->px + (size_t)((row - y) * s->scale / S) * s->bw;
                uint32_t *dst = out + (size_t)row * w + x0;
                if (s->scale == S && !s->alpha)
                    memcpy(dst, src + (x0 - x), (size_t)n * 4);
                else
                    for (int i = 0; i < n; i++)
                    {
                        uint32_t p = src[(x0 - x + i) * s->scale / S];
                        dst[i] = s->alpha ? over(p, dst[i]) : p;
                    }
            }
        }
        if (i < s->nkids)
            paint(out, w, y0, y1, s->kids[i], x + s->kids[i]->x * S, y + s->kids[i]->y * S);
    }
}

static void place_popup(struct view *v)
{
    // xdg_positioner's edges: 1 top, 2 bottom, 3 left, 4 right, 5 top left, 6 bottom left, 7 top right, 8 bottom right
    const struct positioner *p = &v->at;
    struct wm_request r = { .type = WM_REQ_POPUP_AT, .text = "b" };
    int x = p->ax, y = p->ay, w = p->aw, h = p->ah, a = p->anchor, g = p->gravity;
    bool down = g == 2 || g == 6 || g == 8, right = g == 4 || g == 7 || g == 8;
    if (p->dx == 0 && down && right && a == 6)       // a menu under its button, or above it
        ;
    else if (down && right && a == 7)                 // a submenu
        r.text[0] = 'r', x += p->dx, y += p->dy;
    else                                              // just there
    {
        x += (a == 4 || a == 7 || a == 8 ? w : a == 3 || a == 5 || a == 6 ? 0 : w / 2) + p->dx - (right ? 0 : g == 3 || g == 5 || g == 6 ? p->w : p->w / 2);
        y += (a == 2 || a == 6 || a == 8 ? h : a == 1 || a == 5 || a == 7 ? 0 : h / 2) + p->dy - (down ? 0 : g == 1 || g == 5 || g == 7 ? p->h : p->h / 2);
        w = h = 0;
    }
    r.width = x * S, r.height = y * S, r.y0 = w * S, r.y1 = h * S;
    write(v->parent->w.requests, &r, sizeof(r));
}

static struct view *view_new(struct surface *s)
{
    for (int i = 0; i < MAX_VIEWS; i++)
        if (views[i].s == NULL)
        {
            views[i] = (struct view){ .s = s };
            return s->v = &views[i];
        }
    return NULL;
}

static void view_open(struct view *v)
{
    if (v->popup && (v->parent == NULL || !v->parent->open))
        v->popup = false; // its window is gone, or never was: an ordinary one
    if (v->popup)
        place_popup(v);
    if (wm_open_window(&v->w) < 0 || (v->px = wm_window_pixels(&v->w, &v->size)) == NULL)
    {
        fprintf(stderr, "linux: wm has no room for another window\n");
        v->closing = true;
        return;
    }
    int *fds = &v->w.pixels;
    for (int i = 0; i < 4; i++)
        fcntl(fds[i], F_SETFD, FD_CLOEXEC);
    if (v->popup)
        wm_window_send(&v->w, WM_REQ_POPUP, v->keys ? 1 : v->menu ? 0 : 2, NULL);
    else
    {
        wm_window_send(&v->w, WM_REQ_TITLE, 0, v->title[0] ? v->title : v->app[0] ? v->app : "Linux");
        wm_window_send(&v->w, WM_REQ_APP, 0, v->app[0] ? v->app : "linux");
        if (v->maximized)
            wm_window_send(&v->w, WM_REQ_MAXIMIZE, 1, NULL);
    }
    v->open = true;
    v->pw = v->ph = 0;
}

static void view_show(struct view *v)
{
    struct surface *s = v->s;
    if (s->px == NULL || v->closing)
        return;
    if (!v->open)
        view_open(v);
    if (!v->open)
        return;
    int w = (s->gw ? s->gw : logical_w(s)) * S, h = (s->gw ? s->gh : logical_h(s)) * S;
    if (w <= 0 || h <= 0 || (size_t)w * 4 > v->size)
        return;
    h = imin(h, (int)(v->size / 4 / w)); // a window is at most as big as the screen
    if (w != v->pw || h != v->ph)
        v->d0 = 0, v->d1 = h;
    int y0 = v->d0, y1 = imin(v->d1, h);
    v->d0 = v->d1 = 0;
    if (y0 >= y1)
        return;
    if (s->alpha || s->gw * S > logical_w(s) * S || s->gh > logical_h(s))
        for (size_t i = (size_t)y0 * w; i < (size_t)y1 * w; i++)
            v->px[i] = background;
    paint(v->px, w, y0, y1, s, -s->gx * S, -s->gy * S);
    v->pw = w;
    v->ph = h;
    if (wm_window_present_rows(&v->w, w, h, y0, y1) < 0)
        exit(0); // wm ended
}

static void view_close(struct view *v)
{
    for (int i = 0; i < MAX_VIEWS; i++)
        if (views[i].s != NULL && views[i].parent == v)
            views[i].parent = NULL;
    if (v->open)
        wm_close_window(&v->w);
    if (v->px != NULL)
        munmap(v->px, v->size);
    if (active == v)
        active = NULL;
    v->s->v = NULL;
    *v = (struct view){ 0 };
}

static void configure(struct surface *s, int w, int h)
{
    struct view *v = s->v;
    if (v->popup)
        event(s->c, s->role, 0, "uuuu", v->at.ax + v->at.dx, v->at.ay + v->at.ah + v->at.dy, v->at.w, v->at.h);
    else
    {
        // tiled on every side: the program draws no shadow or round corners, which are wm's
        uint32_t states[6] = { 4, 5, 6, 7, 8, 1 };
        bool old = s->c->objs[s->role].version < 2;
        event(s->c, s->role, 0, "uua", w, h, (old ? 1 : 5) + (v->maximized && !old), states);
    }
    event(s->c, s->xdg, 0, "u", ++serial);
}

static void window_event(struct view *v, const struct wm_event *e)
{
    struct surface *s = v->s;
    switch (e->type)
    {
        case WM_KEY:
            if (v->popup || active == v)
                focus_keys(s); // an open menu's keys come through its own window
            send_key(e->a, e->b);
            break;
        case WM_FOCUS:
            if (e->a)
            {
                active = v;
                focus_keys(s);
                if (v->x != NULL)
                    x_focus(v);
            }
            else if (active == v)
            {
                active = NULL;
                focus_keys(NULL);
            }
            break;
        case WM_POINTER: pointer(v, e->a, e->b, e->c); break;
        case WM_SCROLL: scroll(e->a); break;
        case WM_CLOSE:
            if (v->x != NULL)
                x_close(v);
            else
                event(s->c, s->role, 1, "");
            break;
        case WM_RESIZE:
            if (v->x != NULL)
                x_resize(v, e->a / S, e->b / S);
            else if (!v->popup)
                configure(s, e->a / S, e->b / S);
            break;
        case WM_RELOAD: // shortcut: the scale stays that of the login: windows already open are laid out by it
            load_theme();
            make_keymap();
            for (int i = 0; i < MAX_CONNS; i++)
                if (conns[i].fd >= 0)
                    EACH(&conns[i], KEYBOARD, k)
                        send_keymap(&conns[i], k);
            break;
    }
}

// ---- requests ----

// whether the file still holds the pool: a program that shrank it would end us with SIGBUS
static bool pool_whole(const struct pool *p)
{
    struct stat st;
    return fstat(p->fd, &st) == 0 && (size_t)st.st_size >= p->size;
}

static void pool_put(struct pool *p)
{
    if (--p->refs > 0)
        return;
    munmap(p->map, p->size);
    close(p->fd);
    free(p);
}

static bool pool_map(struct pool *p, size_t size)
{
    struct stat st;
    if (size == 0 || size > 1 << 30 || fstat(p->fd, &st) < 0 || (size_t)st.st_size < size)
        return false;
    uint8_t *map = mmap(NULL, size, PROT_READ, MAP_SHARED, p->fd, 0);
    if (map == MAP_FAILED)
        return false;
    if (p->map != NULL)
        munmap(p->map, p->size);
    p->map = map;
    p->size = size;
    return true;
}

static void buffer_free(struct conn *c, struct buffer *b)
{
    EACH(c, SURFACE, i)
    {
        struct surface *s = c->objs[i].p;
        if (s->pending == b)
            s->pending = NULL;
    }
    pool_put(b->pool);
    free(b);
}

static void unparent(struct surface *s)
{
    struct surface *p = s->parent;
    if (p == NULL)
        return;
    surface_dirty(s, 0, logical_h(s));
    for (int i = 0; i < p->nkids; i++)
        if (p->kids[i] == s)
        {
            memmove(p->kids + i, p->kids + i + 1, sizeof(p->kids[0]) * (--p->nkids - i));
            p->under -= i < p->under;
            break;
        }
    s->parent = NULL;
}

static void surface_free(struct surface *s)
{
    unparent(s);
    for (int i = 0; i < s->nkids; i++)
        s->kids[i]->parent = NULL;
    if (kb_focus == s)
        kb_focus = NULL;
    if (ptr_focus == s)
        ptr_focus = NULL;
    x_surface_gone(s);
    if (s->v != NULL)
        view_close(s->v);
    free(s->callbacks);
    free(s->px);
    free(s);
}

static void surface_commit(struct surface *s)
{
    struct conn *c = s->c;
    s->nsent = s->ncallbacks;
    s->scale = s->attached || s->px == NULL ? s->next_scale : s->scale;
    if (s->attached && s->pending == NULL) // nothing attached: the surface goes from the screen
    {
        surface_dirty(s, 0, logical_h(s));
        free(s->px);
        s->px = NULL;
        s->bw = s->bh = 0;
        s->configured = false;
        if (s->v != NULL && s->v->x != NULL)
            x_hide(s->v);
        else if (s->v != NULL && s->v->open)
        {
            struct view keep = *s->v; // the window may come back
            view_close(s->v);
            struct view *v = view_new(s);
            if (v != NULL)
                *v = (struct view){ .s = s, .parent = keep.parent, .popup = keep.popup, .at = keep.at };
            if (v != NULL)
                memcpy(v->title, keep.title, sizeof(v->title)), memcpy(v->app, keep.app, sizeof(v->app));
        }
    }
    else if (s->attached)
    {
        struct buffer *b = s->pending;
        int y0 = 0, y1 = b->h;
        if (b->w != s->bw || b->h != s->bh || s->px == NULL)
        {
            surface_dirty(s, 0, logical_h(s)); // what it covered
            s->px = xalloc(s->px, (size_t)b->w * b->h * 4);
            s->bw = b->w;
            s->bh = b->h;
        }
        else
        {
            y0 = imin(imax(s->d0, 0), b->h) * s->scale;
            y1 = imin(imin(imax(s->d1, 0), b->h) * s->scale, b->h);
        }
        s->alpha = b->alpha;
        for (int y = pool_whole(b->pool) ? y0 : y1; y < y1; y++)
            memcpy(s->px + (size_t)y * b->w, b->pool->map + b->offset + (size_t)y * b->stride, (size_t)b->w * 4);
        event(c, b->id, 0, ""); // we have a copy
        surface_dirty(s, y0 / s->scale, (y1 + s->scale - 1) / s->scale);
    }
    s->d0 = s->d1 = 0;
    s->attached = false;
    s->pending = NULL;
    if (s->role != 0 && !s->configured && s->v != NULL) // its first commit asks what size to be
    {
        s->configured = true;
        configure(s, 0, 0);
    }
    x_view_ready(s);
}

static void surface_request(struct args *a, struct surface *s, int op)
{
    struct conn *c = a->c;
    switch (op)
    {
        case 0:
            if (s->role != 0)
                return protocol_error(c, a->id, "its window goes first");
            surface_free(s);
            drop_object(c, a->id);
            break;
        case 1:
            s->pending = object(a, BUFFER, true);
            s->attached = true;
            break;
        case 2: case 9:
        {
            num(a);
            int y = (int)num(a);
            num(a);
            int h = (int)num(a), scale = op == 9 ? s->next_scale : 1;
            y = imax(imin(y, MAX_SIZE), 0);
            h = imax(imin(h, 2 * MAX_SIZE), 0);
            s->d0 = s->d0 < s->d1 ? imin(s->d0, y / scale) : y / scale;
            s->d1 = imax(s->d1, (y + h + scale - 1) / scale);
            break;
        }
        case 3:
        {
            uint32_t id = new_object(a, CALLBACK, 1, NULL);
            if (s->ncallbacks >= 256)
                return protocol_error(c, id, "too many callbacks");
            s->callbacks = xalloc(s->callbacks, (s->ncallbacks + 1) * sizeof(uint32_t));
            s->callbacks[s->ncallbacks++] = id;
            break;
        }
        case 5:
        {
            uint32_t id = num(a);
            s->has_input = id != 0 && id < c->nobjs && c->objs[id].type == REGION;
            if (s->has_input)
                s->input = *(struct region *)c->objs[id].p;
            break;
        }
        case 6: surface_commit(s); break;
        case 8:
            s->next_scale = (int)num(a);
            if (s->next_scale < 1 || s->next_scale > 8)
                protocol_error(c, a->id, "a bad scale");
            break;
    }
}

static struct surface *new_window(struct args *a, uint32_t id, struct surface *s)
{
    if (s->role != 0 || s->parent != NULL || (s->v == NULL && view_new(s) == NULL))
    {
        protocol_error(a->c, id, "it has a role already, or there are too many windows");
        return NULL;
    }
    s->role = id;
    s->configured = false;
    return s;
}

static void end_window(struct surface *s)
{
    if (s == NULL)
        return;
    s->role = 0;
    if (s->v != NULL)
        view_close(s->v);
}

static void toplevel_request(struct args *a, struct surface *s, int op)
{
    struct view *v = s->v;
    if (op == 0)
    {
        end_window(s);
        drop_object(a->c, a->id);
    }
    else if (op == 2 || op == 3)
    {
        const char *t = str(a), *dot = strrchr(t, '.');
        if (op == 2)
            snprintf(v->title, sizeof(v->title), "%s", t);
        else
            snprintf(v->app, sizeof(v->app), "%s", dot && dot[1] ? dot + 1 : t); // org.gnome.Calculator
        if (v->open)
            wm_window_send(&v->w, op == 2 ? WM_REQ_TITLE : WM_REQ_APP, 0, op == 2 ? v->title : v->app);
    }
    else if (op >= 9 && op <= 12) // shortcut: full screen is maximized, under the panel
    {
        v->maximized = op == 9 || op == 11;
        if (v->open)
            wm_window_send(&v->w, WM_REQ_MAXIMIZE, v->maximized, NULL);
        else if (s->configured)
            configure(s, 0, 0);
    }
}

static const struct global { const char *name; uint8_t version, type; } globals[] = {
    { "wl_compositor", 5, COMPOSITOR }, { "wl_subcompositor", 1, SUBCOMPOSITOR }, { "wl_shm", 1, SHM }, { "wl_seat", 5, SEAT },
    { "wl_output", 3, OUTPUT }, { "wl_data_device_manager", 3, DATA_MANAGER }, { "xdg_wm_base", 3, WM_BASE },
    { "zxdg_decoration_manager_v1", 1, DECO_MANAGER }, { "org_kde_kwin_server_decoration_manager", 1, KDE_MANAGER },
    { "wp_cursor_shape_manager_v1", 1, SHAPES }, { 0 },
};

static void bind_global(struct args *a);

static void request(struct conn *c, uint32_t id, int op, const uint8_t *p, size_t n)
{
    struct args args = { c, id, p, p + n }, *a = &args;
    if (id >= 0xFF000000) // an offer
    {
        if (op == 1)
        {
            char mime[64];
            snprintf(mime, sizeof(mime), "%s", str(a));
            int fd = take_fd(a);
            if (fd >= 0 && selection != NULL && !selection->c->dead)
                event(selection->c, selection->id, 1, "sf", mime, fd);
            else if (fd >= 0)
                clip_send(fd);
        }
        return;
    }
    if (id >= c->nobjs || c->objs[id].type == NONE)
        return protocol_error(c, id, "no such object");
    struct obj o = c->objs[id];
    int ver = o.version;
    switch (o.type)
    {
        case DISPLAY:
            if (op == 0)
            {
                uint32_t cb = new_object(a, CALLBACK, 1, NULL);
                event(c, cb, 0, "u", ++serial);
                drop_object(c, cb);
            }
            else if (op == 1)
            {
                uint32_t r = new_object(a, REGISTRY, 1, NULL);
                for (int i = 0; globals[i].name; i++)
                    event(c, r, 0, "usu", i + 1, globals[i].name, globals[i].version);
            }
            break;
        case REGISTRY: bind_global(a); break;
        case COMPOSITOR:
            if (op == 0)
            {
                struct surface *s = xalloc(NULL, sizeof(*s));
                *s = (struct surface){ .c = c, .scale = 1, .next_scale = 1 };
                s->id = new_object(a, SURFACE, ver, s);
                if (s->id == 0)
                    free(s);
                else
                    EACH(c, OUTPUT, i)
                        event(c, s->id, 0, "u", i);
            }
            else if (op == 1)
            {
                struct region *r = xalloc(NULL, sizeof(*r));
                *r = (struct region){ 0 };
                if (new_object(a, REGION, ver, r) == 0)
                    free(r);
            }
            break;
        case REGION:
            if (op == 0)
            {
                free(o.p);
                drop_object(c, id);
            }
            else if (op == 1) // shortcut: the box around everything added; holes are not kept
            {
                struct region *r = o.p;
                int x = (int)num(a), y = (int)num(a), w = (int)num(a), h = (int)num(a);
                x = imax(imin(x, MAX_SIZE), -MAX_SIZE), y = imax(imin(y, MAX_SIZE), -MAX_SIZE);
                w = imax(imin(w, 1 << 24), 0), h = imax(imin(h, 1 << 24), 0);
                bool none = r->x0 >= r->x1 || r->y0 >= r->y1;
                *r = none ? (struct region){ x, y, x + w, y + h }
                          : (struct region){ imin(r->x0, x), imin(r->y0, y), imax(r->x1, x + w), imax(r->y1, y + h) };
            }
            break;
        case SHM:
            if (op == 0)
            {
                struct pool *pool = xalloc(NULL, sizeof(*pool));
                uint32_t pid = new_object(a, POOL, ver, pool);
                *pool = (struct pool){ .refs = 1, .fd = take_fd(a) };
                if (pid == 0 || pool->fd < 0 || !pool_map(pool, num(a)))
                {
                    if (pid != 0)
                        c->objs[pid] = (struct obj){ 0 };
                    if (pool->fd >= 0)
                        close(pool->fd);
                    free(pool);
                    protocol_error(c, id, "that memory can't be mapped");
                }
            }
            break;
        case POOL:
            if (op == 0)
            {
                struct pool *pool = o.p;
                struct buffer *b = xalloc(NULL, sizeof(*b));
                *b = (struct buffer){ .pool = pool };
                b->id = new_object(a, BUFFER, 1, b);
                int offset = (int)num(a);
                b->w = (int)num(a), b->h = (int)num(a), b->stride = (int)num(a);
                uint32_t format = num(a);
                b->offset = offset < 0 ? 0 : offset;
                b->alpha = format == 0;
                if (b->id == 0 || offset < 0 || b->w <= 0 || b->h <= 0 || b->w > MAX_SIZE || b->h > MAX_SIZE || b->stride < b->w * 4 || format > 1
                    || b->offset % 4 != 0 || b->offset + (size_t)b->stride * b->h > pool->size)
                {
                    if (b->id != 0)
                        c->objs[b->id] = (struct obj){ 0 };
                    free(b);
                    return protocol_error(c, id, "a buffer outside its memory, or a format we don't have");
                }
                pool->refs++;
            }
            else if (op == 1)
            {
                pool_put(o.p);
                drop_object(c, id);
            }
            else if (op == 2)
            {
                size_t size = num(a);
                if (size < ((struct pool *)o.p)->size || !pool_map(o.p, size))
                    protocol_error(c, id, "that memory can't be mapped");
            }
            break;
        case BUFFER:
            buffer_free(c, o.p);
            drop_object(c, id);
            break;
        case SURFACE: surface_request(a, o.p, op); break;
        case SUBCOMPOSITOR:
            if (op == 1)
            {
                uint32_t sub = new_object(a, SUBSURFACE, 1, NULL);
                struct surface *s = object(a, SURFACE, false), *p = object(a, SURFACE, false);
                if (c->dead)
                    return;
                if (s->parent != NULL || s->role != 0 || s->nkids != 0 || s == root_of(p) || p->nkids == MAX_KIDS)
                    return protocol_error(c, sub, "it can't be a subsurface there");
                c->objs[sub].p = s;
                s->parent = p;
                s->x = s->y = 0;
                p->kids[p->nkids++] = s;
            }
            break;
        case SUBSURFACE: // shortcut: a subsurface's changes show at once, not with its parent's next commit
        {
            struct surface *s = o.p, *p = s != NULL ? s->parent : NULL;
            if (op == 0)
            {
                if (s != NULL)
                    unparent(s);
                drop_object(c, id);
            }
            else if (op == 1 && p != NULL)
            {
                int x = (int)num(a), y = (int)num(a);
                surface_dirty(s, 0, logical_h(s));
                s->x = imax(imin(x, MAX_SIZE), -MAX_SIZE), s->y = imax(imin(y, MAX_SIZE), -MAX_SIZE);
                surface_dirty(s, 0, logical_h(s));
            }
            else if ((op == 2 || op == 3) && p != NULL)
            {
                struct surface *mark = object(a, SURFACE, false);
                unparent(s);
                int at = 0;
                while (at < p->nkids && p->kids[at] != mark)
                    at++;
                bool on_parent = at == p->nkids;
                int i = on_parent ? p->under : at + (op == 2);
                memmove(p->kids + i + 1, p->kids + i, sizeof(p->kids[0]) * (p->nkids - i));
                p->kids[i] = s;
                p->nkids++;
                p->under += on_parent ? op == 3 : at < p->under;
                s->parent = p;
                surface_dirty(s, 0, logical_h(s));
            }
            break;
        }
        case SEAT:
            if (op == 0)
            {
                new_object(a, POINTER, ver, NULL);
                if (!c->dead && ptr_focus != NULL && ptr_focus->c == c)
                    ptr_focus = NULL; // the next movement tells the new one where it is
            }
            else if (op == 1)
            {
                uint32_t k = new_object(a, KEYBOARD, ver, NULL);
                if (c->dead)
                    return;
                send_keymap(c, k);
                if (ver >= 4)
                    event(c, k, 5, "uu", 30, 400);
                if (kb_focus != NULL && kb_focus->c == c)
                {
                    event(c, k, 1, "uua", ++serial, kb_focus->id, 0, &serial);
                    event(c, k, 4, "uuuuu", ++serial, mods_down, 0, mods_locked, 0);
                }
            }
            else if (op == 2)
                new_object(a, TOUCH, ver, NULL);
            else
                drop_object(c, id);
            break;
        case POINTER:
            if (op == 1)
                drop_object(c, id);
            break;
        case SHAPES:
            if (op == 0)
                drop_object(c, id);
            else if (op == 1)
                new_object(a, SHAPE_DEVICE, 1, NULL);
            break;
        case SHAPE_DEVICE:
            if (op == 0)
                drop_object(c, id);
            else if (op == 1)
            {
                num(a);
                uint32_t shape = num(a);
                struct view *v = ptr_focus != NULL && ptr_focus->c == c ? root_of(ptr_focus)->v : NULL;
                if (v != NULL && v->open)
                    wm_window_send(&v->w, WM_REQ_CURSOR, shape == 9 ? WM_CURSOR_TEXT : WM_CURSOR_ARROW, NULL);
            }
            break;
        case KEYBOARD: case TOUCH: case OUTPUT: case KDE_DECO:
            if (o.type == KDE_DECO && op == 1)
                event(c, id, 0, "u", 2); // it is ours to draw, whatever it asks
            else
                drop_object(c, id);
            break;
        case DATA_MANAGER:
            if (op == 0)
            {
                struct source *s = xalloc(NULL, sizeof(*s));
                *s = (struct source){ .c = c };
                s->id = new_object(a, DATA_SOURCE, ver, s);
                if (s->id == 0)
                    free(s);
            }
            else if (op == 1)
            {
                new_object(a, DATA_DEVICE, ver, NULL);
                if (kb_focus != NULL && kb_focus->c == c)
                    offer_selection(c);
            }
            break;
        case DATA_SOURCE:
        {
            struct source *s = o.p;
            if (op == 0 && s->n < 24)
                snprintf(s->mimes[s->n++], sizeof(s->mimes[0]), "%s", str(a));
            else if (op == 1)
            {
                if (selection == s)
                    selection = NULL;
                free(s);
                drop_object(c, id);
            }
            break;
        }
        case DATA_DEVICE:
            if (op == 0)
            {
                struct source *s = object(a, DATA_SOURCE, true);
                if (s != NULL)
                    event(c, s->id, 2, ""); // no drag and drop
            }
            else if (op == 1)
            {
                struct source *s = object(a, DATA_SOURCE, true);
                if (!c->dead && kb_focus != NULL && kb_focus->c == c && s != selection) // only the program the user is at
                    set_selection(s);
            }
            else
                drop_object(c, id);
            break;
        case WM_BASE:
            if (op == 0)
                drop_object(c, id);
            else if (op == 1)
            {
                struct positioner *pos = xalloc(NULL, sizeof(*pos));
                *pos = (struct positioner){ 0 };
                if (new_object(a, POSITIONER, ver, pos) == 0)
                    free(pos);
            }
            else if (op == 2)
            {
                uint32_t x = new_object(a, XDG_SURFACE, ver, NULL);
                struct surface *s = object(a, SURFACE, false);
                if (c->dead)
                    return;
                c->objs[x].p = s;
                s->xdg = x;
            }
            break;
        case POSITIONER:
        {
            struct positioner *pos = o.p;
            if (op == 0)
            {
                free(pos);
                drop_object(c, id);
                break;
            }
            int v[4] = { 0 };
            for (int i = 0; i < 4 && a->p < a->end; i++)
                v[i] = imax(imin((int)num(a), 1 << 16), -(1 << 16));
            if (op == 1)
                pos->w = v[0], pos->h = v[1];
            else if (op == 2)
                pos->ax = v[0], pos->ay = v[1], pos->aw = v[2], pos->ah = v[3];
            else if (op == 3)
                pos->anchor = v[0];
            else if (op == 4)
                pos->gravity = v[0];
            else if (op == 6)
                pos->dx = v[0], pos->dy = v[1];
            break;
        }
        case XDG_SURFACE:
        {
            struct surface *s = o.p;
            if (s == NULL) // its surface went first
            {
                if (op == 0)
                    drop_object(c, id);
                break;
            }
            if (op == 0)
            {
                if (s->role != 0)
                    return protocol_error(c, id, "its window goes first");
                s->xdg = 0;
                s->gx = s->gy = s->gw = s->gh = 0;
                drop_object(c, id);
            }
            else if (op == 1)
            {
                uint32_t top = new_object(a, TOPLEVEL, ver, s);
                if (!c->dead)
                    new_window(a, top, s);
            }
            else if (op == 2)
            {
                uint32_t pop = new_object(a, POPUP, ver, s);
                struct surface *parent = object(a, XDG_SURFACE, true);
                struct positioner *pos = object(a, POSITIONER, false);
                if (c->dead || !new_window(a, pop, s))
                    return;
                s->v->popup = true;
                s->v->parent = parent != NULL && parent != s ? parent->v : NULL;
                s->v->at = *pos;
            }
            else if (op == 3)
            {
                int x = (int)num(a), y = (int)num(a), w = (int)num(a), h = (int)num(a);
                if (w <= 0 || h <= 0 || w > MAX_SIZE || h > MAX_SIZE || abs(x) > MAX_SIZE || abs(y) > MAX_SIZE)
                    return protocol_error(c, id, "a bad window geometry");
                s->gx = x, s->gy = y, s->gw = w, s->gh = h;
                if (s->v != NULL)
                    view_dirty(s->v, 0, MAX_SIZE * S);
            }
            break;
        }
        case TOPLEVEL:
            if (o.p != NULL)
                toplevel_request(a, o.p, op);
            break;
        case POPUP:
        {
            struct surface *s = o.p;
            if (op == 0)
            {
                end_window(s);
                drop_object(c, id);
            }
            else if (op == 1 && s != NULL && s->v != NULL)
                s->v->keys = true;
            else if (op == 2 && s != NULL && s->v != NULL)
            {
                struct positioner *pos = object(a, POSITIONER, false);
                if (pos == NULL)
                    return;
                s->v->at = *pos;
                event(c, id, 2, "u", num(a)); // shortcut: an open popup changes its size, not its place
                configure(s, 0, 0);
            }
            break;
        }
        case DECO_MANAGER:
            if (op == 0)
                drop_object(c, id);
            else
            {
                uint32_t d = new_object(a, DECO, 1, NULL);
                if (!c->dead)
                    event(c, d, 0, "u", 2); // ours
            }
            break;
        case DECO:
            if (op == 0)
                drop_object(c, id);
            else
                event(c, id, 0, "u", 2);
            break;
        case KDE_MANAGER:
        {
            uint32_t d = new_object(a, KDE_DECO, 1, NULL);
            if (!c->dead)
                event(c, d, 0, "u", 2);
            break;
        }
    }
}

static void bind_global(struct args *a)
{
    struct conn *c = a->c;
    uint32_t n = num(a);
    const char *name = str(a);
    uint32_t version = num(a);
    if (c->dead || n == 0 || n >= sizeof(globals) / sizeof(globals[0]) || strcmp(name, globals[n - 1].name) != 0 || version == 0
        || version > globals[n - 1].version)
        return protocol_error(c, a->id, "no such global");
    uint32_t id = new_object(a, globals[n - 1].type, (int)version, NULL);
    if (c->dead)
        return;
    switch (globals[n - 1].type)
    {
        case SHM:
            event(c, id, 0, "u", 0); // ARGB8888
            event(c, id, 0, "u", 1); // XRGB8888
            break;
        case SEAT:
            event(c, id, 0, "u", 3); // a pointer and a keyboard
            if (version >= 2)
                event(c, id, 1, "s", "seat0");
            break;
        case OUTPUT:
            event(c, id, 0, "uuuuussu", 0, 0, 0, 0, 0, "VEL OS", "wm", 0);
            event(c, id, 1, "uuuu", 3, screen_w, screen_h, 60000);
            if (version >= 2)
            {
                event(c, id, 3, "u", S);
                event(c, id, 2, "");
            }
            break;
        case KDE_MANAGER:
            event(c, id, 0, "u", 2);
            break;
    }
}

static void conn_requests(struct conn *c)
{
    size_t done = 0;
    while (!c->dead && c->nin - done >= 8)
    {
        uint32_t head[2];
        memcpy(head, c->in + done, 8);
        size_t n = head[1] >> 16;
        if (n < 8 || n % 4 != 0)
            return protocol_error(c, head[0], "a bad message");
        if (c->nin - done < n)
            break;
        request(c, head[0], head[1] & 0xFFFF, c->in + done + 8, n - 8);
        done += n;
    }
    memmove(c->in, c->in + done, c->nin - done);
    c->nin -= done;
}

static void conn_close(struct conn *c)
{
    if (selection != NULL && selection->c == c) // its text is in the file, if it was text
        selection = NULL;
    static const uint8_t first[] = { SURFACE, BUFFER, POOL, REGION, POSITIONER, DATA_SOURCE }; // surfaces hold buffers, buffers pools
    for (size_t t = 0; t < sizeof(first); t++)
        for (uint32_t i = 1; i < c->nobjs; i++)
            if (c->objs[i].type == first[t] && c->objs[i].p != NULL)
            {
                void *p = c->objs[i].p;
                c->objs[i].type = NONE;
                if (first[t] == SURFACE)
                    surface_free(p);
                else if (first[t] == BUFFER)
                    buffer_free(c, p);
                else if (first[t] == POOL)
                    pool_put(p);
                else
                    free(p);
            }
    for (int i = 0; i < c->nin_fds; i++)
        close(c->in_fds[i]);
    for (int i = 0; i < c->nout_fds; i++)
        close(c->out_fds[i]);
    close(c->fd);
    free(c->objs);
    free(c->out);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

static void conn_new(int fd)
{
    for (int i = 0; fd >= 0 && i < MAX_CONNS; i++)
        if (conns[i].fd < 0)
        {
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            conns[i].fd = fd;
            conns[i].nobjs = 64;
            conns[i].objs = xalloc(NULL, 64 * sizeof(struct obj));
            memset(conns[i].objs, 0, 64 * sizeof(struct obj));
            conns[i].objs[1] = (struct obj){ DISPLAY, 1, NULL };
            return;
        }
    if (fd >= 0)
        close(fd);
}

#include "xwm.h"

// ---- the server ----

static int listen_at(const char *path)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || chmod(path, 0600) < 0 || listen(s, 16) < 0)
    {
        if (s >= 0)
            close(s);
        return -1;
    }
    return s;
}

static bool connects(const char *path)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    bool ok = s >= 0 && connect(s, (struct sockaddr *)&a, sizeof(a)) == 0;
    if (s >= 0)
        close(s);
    return ok;
}


static void tick(void) // the programs' next frames, 60 times a second at most
{
    uint32_t t = (uint32_t)now_ms();
    for (int i = 0; i < MAX_CONNS; i++)
        if (conns[i].fd >= 0)
            EACH(&conns[i], SURFACE, id)
            {
                struct surface *s = conns[i].objs[id].p;
                for (int k = 0; k < s->nsent; k++)
                {
                    event(s->c, s->callbacks[k], 0, "u", t);
                    drop_object(s->c, s->callbacks[k]);
                }
                memmove(s->callbacks, s->callbacks + s->nsent, (s->ncallbacks - s->nsent) * sizeof(uint32_t));
                s->ncallbacks -= s->nsent;
                s->nsent = 0;
            }
    for (int i = 0; i < MAX_VIEWS; i++)
        if (views[i].s != NULL && views[i].escape_at != 0 && now_ms() >= views[i].escape_at)
        {
            views[i].escape_at = 0;
            send_key(1, true);
            send_key(1, false);
        }
}

static bool tick_needed(void)
{
    for (int i = 0; i < MAX_CONNS; i++)
        if (conns[i].fd >= 0)
            EACH(&conns[i], SURFACE, id)
                if (((struct surface *)conns[i].objs[id].p)->nsent > 0)
                    return true;
    for (int i = 0; i < MAX_VIEWS; i++)
        if (views[i].s != NULL && views[i].escape_at != 0)
            return true;
    return false;
}

static void serve(void)
{
    long long last_tick = 0;
    for (;;)
    {
        for (int i = 0; i < MAX_VIEWS; i++)
            if (views[i].s != NULL)
                view_show(&views[i]);
        for (int i = 0; i < MAX_CONNS; i++)
        {
            if (conns[i].fd >= 0)
                conn_flush(&conns[i]);
            if (conns[i].fd >= 0 && conns[i].dead)
                conn_close(&conns[i]);
        }
        x_run();

        struct pollfd p[3 + MAX_CONNS + MAX_VIEWS + 16];
        int n = 0, first_view = 3 + MAX_CONNS, first_transfer = first_view + MAX_VIEWS;
        p[n++] = (struct pollfd){ .fd = wl_listener, .events = POLLIN };
        p[n++] = (struct pollfd){ .fd = x_running() ? -1 : x_listener, .events = POLLIN };
        p[n++] = (struct pollfd){ .fd = xc.fd, .events = POLLIN | (xc.nout ? POLLOUT : 0) };
        for (int i = 0; i < MAX_CONNS; i++)
            p[n++] = (struct pollfd){ .fd = conns[i].fd, .events = POLLIN | (conns[i].nout ? POLLOUT : 0) };
        for (int i = 0; i < MAX_VIEWS; i++)
            p[n++] = (struct pollfd){ .fd = views[i].s != NULL && views[i].open ? views[i].w.events : -1, .events = POLLIN };
        for (int i = 0; i < 16; i++)
            p[n++] = (struct pollfd){ .fd = transfers[i].fd, .events = transfers[i].out ? POLLOUT : POLLIN };
        long long wait = tick_needed() ? last_tick + 16 - now_ms() : 1000;
        poll(p, n, wait < 0 ? 0 : (int)wait);
        while (waitpid(-1, NULL, WNOHANG) > 0) // Xwayland; its connection says so too
            ;
        if (p[0].revents)
            conn_new(accept(wl_listener, NULL, NULL));
        if (p[1].revents)
            x_start();
        for (int i = 0; i < MAX_CONNS; i++)
            if (p[3 + i].revents & (POLLIN | POLLHUP | POLLERR) && conns[i].fd >= 0)
            {
                if (!conn_fill(&conns[i]))
                    conns[i].dead = true;
                else
                    conn_requests(&conns[i]);
            }
        for (int i = 0; i < MAX_VIEWS; i++)
            if (p[first_view + i].revents)
            {
                struct wm_event e;
                ssize_t r = -1;
                while (views[i].s != NULL && views[i].open && (r = read(views[i].w.events, &e, sizeof(e))) == sizeof(e))
                    window_event(&views[i], &e);
                if (r == 0)
                    exit(0); // wm ended
            }
        for (int i = 0; i < 16; i++)
            if (p[first_transfer + i].revents && transfers[i].fd >= 0)
                run_transfer(&transfers[i]);
        if (now_ms() - last_tick >= 16)
        {
            last_tick = now_ms();
            tick();
        }
    }
}

// the session's D-Bus daemon, the tree's own; GTK programs want one
static void start_bus(const char *run)
{
    char path[128], address[160], byte;
    int ready[2];
    if (access(ROOT "/usr/bin/dbus-daemon", X_OK) < 0 || pipe(ready) < 0)
        return;
    snprintf(path, sizeof(path), "%s/bus", run);
    unlink(path);
    snprintf(address, sizeof(address), "--address=unix:path=%s", path);
    if (fork() == 0)
    {
        dup2(ready[1], 3);
        for (int fd = 4; fd < 64; fd++)
            close(fd);
        execl(ROOT "/usr/bin/dbus-daemon", "dbus-daemon", "--session", "--nofork", "--nopidfile", address, "--print-address=3", (char *)NULL);
        _exit(127);
    }
    close(ready[1]);
    read(ready[0], &byte, 1); // it takes connections, or it failed
    close(ready[0]);
}

// PulseAudio for the programs' sound (pulsed.c); it ends with this process
static void start_sound(const char *run)
{
    char path[128];
    snprintf(path, sizeof(path), "%s/pulse/native", run);
    if (fork() == 0)
    {
        for (int fd = 3; fd < 64; fd++)
            close(fd);
        execl("/bin/pulsed", "pulsed", (char *)NULL);
        _exit(127);
    }
    for (int i = 0; i < 100 && !connects(path); i++)
        usleep(10000);
}

// in a child of its own; returns once the server takes connections
static bool start_server(const char *run)
{
    int ready[2];
    char byte, path[128];
    if (pipe2(ready, O_CLOEXEC) < 0)
        return false;
    pid_t pid = fork();
    if (pid != 0)
    {
        close(ready[1]);
        bool ok = pid > 0 && read(ready[0], &byte, 1) == 1;
        close(ready[0]);
        return ok;
    }
    setsid();
    snprintf(path, sizeof(path), "%s/linux.log", run);
    int null = open("/dev/null", O_RDONLY), log = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    dup2(null, 0);
    dup2(log >= 0 ? log : null, 1);
    dup2(log >= 0 ? log : null, 2);
    for (int fd = 3; fd < 64; fd++) // wm's, if it started us: the window it made for us isn't used
        if (fd != ready[1])
            close(fd);
    setvbuf(stderr, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    struct { uint32_t w, h, pitch, bpp; } info;
    int fb = open("/dev/fbinfo", O_RDONLY);
    if (fb >= 0 && read(fb, &info, sizeof(info)) == sizeof(info))
        screen_w = (int)info.w, screen_h = (int)info.h;
    close(fb);
    for (int i = 0; i < MAX_CONNS; i++)
        conns[i].fd = -1;
    for (int i = 0; i < 16; i++)
        transfers[i].fd = -1;
    S = vel_setting_int("scale", 100) >= 200 ? 2 : 1;
    load_theme();
    make_keymap();
    snprintf(path, sizeof(path), "%s/wayland-0", run);
    unlink(path); // nobody answered on it
    if ((wl_listener = listen_at(path)) < 0)
        _exit(1);
    mkdir("/tmp/.X11-unix", 01777);
    for (int d = 0; d < 10 && x_listener < 0; d++)
    {
        snprintf(path, sizeof(path), "/tmp/.X11-unix/X%d", d);
        if (!connects(path) && errno != EACCES)
            unlink(path);
        x_listener = listen_at(path);
        x_display = d;
    }
    char display[8];
    snprintf(display, sizeof(display), ":%d", x_listener < 0 ? 99 : x_display);
    setenv("DISPLAY", display, 1);
    snprintf(path, sizeof(path), "%s/x-display", run);
    FILE *f = fopen(path, "w");
    if (f != NULL)
    {
        fprintf(f, "%s\n", display);
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s/linux-bin", run); // programs that Linux ones would find in the tree, but which are ours
    mkdir(path, 0700);
    snprintf(path, sizeof(path), "%s/linux-bin/bwrap", run);
    symlink("/bin/bwrap", path);
    start_sound(run);
    start_bus(run);
    write(ready[1], "", 1);
    close(ready[1]);
    serve();
    return false;
}

// where the program is in /compat/linux, as Linux programs see it
static bool find_program(const char *name, char *path, size_t n)
{
    static const char *const dirs[] = { "/usr/local/bin", "/usr/bin", "/bin", "/usr/games", "/usr/sbin" };
    char full[600];
    for (size_t i = 0; i < (strchr(name, '/') ? 1 : sizeof(dirs) / sizeof(dirs[0])); i++)
    {
        snprintf(path, n, "%s%s%s", strchr(name, '/') ? "" : dirs[i], strchr(name, '/') ? "" : "/", name);
        snprintf(full, sizeof(full), "%s%s", ROOT, path);
        if (access(full, X_OK) == 0)
            return true;
    }
    return false;
}

int main(int argc, char **argv)
{
    char program[512], path[600], run[96], display[16] = ":0";
    if (argc < 2)
    {
        fprintf(stderr, "usage: linux program [arguments]: runs a Linux desktop program from " ROOT "\n");
        return 2;
    }
    if (!find_program(argv[1], program, sizeof(program)))
    {
        fprintf(stderr, "linux: there is no %s in " ROOT "\n", argv[1]);
        return 127;
    }
    const char *dir = getenv("XDG_RUNTIME_DIR");
    snprintf(run, sizeof(run), "%s", dir ? dir : "/tmp");
    snprintf(path, sizeof(path), "%s/wayland-0", run);
    setenv("XDG_RUNTIME_DIR", run, 1);
    setenv("WAYLAND_DISPLAY", "wayland-0", 1);
    setenv("XDG_SESSION_TYPE", "wayland", 1);
    setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
    // no 3D hardware (M23): GTK 4 draws in 2D instead of compiling Mesa's shaders for the CPU; a user's own choice stays
    setenv("GSK_RENDERER", "cairo", 0);
    setenv("GDK_DISABLE", "gl,vulkan", 0);
    // shortcut: no AT-SPI bus, so the screen reader (M64) can't read Linux programs; bridge it when someone needs that
    setenv("GTK_A11Y", "none", 0);
    setenv("NO_AT_BRIDGE", "1", 0);
    setenv("_JAVA_AWT_WM_NONREPARENTING", "1", 0); // our X11 windows have no frame window: Java else waits for one to learn where it is
    if (getenv("LANG") == NULL)
        setenv("LANG", "C.UTF-8", 1);
    char value[256];
    snprintf(value, sizeof(value), "%s/linux-bin:/usr/local/bin:/usr/bin:/bin:/usr/games:/usr/sbin", run);
    setenv("PATH", value, 1);
    snprintf(value, sizeof(value), "unix:path=%s/bus", run);
    setenv("DBUS_SESSION_BUS_ADDRESS", value, 1);
    snprintf(value, sizeof(value), "unix:%s/pulse/native", run);
    setenv("PULSE_SERVER", value, 1);
    if (getenv("WM_SOCKET") == NULL)
        fprintf(stderr, "linux: there is no desktop: the program can't open windows\n");
    else if (!connects(path) && !start_server(run))
    {
        fprintf(stderr, "linux: the display server didn't start (%s/linux.log)\n", run);
        return 1;
    }
    snprintf(path, sizeof(path), "%s/x-display", run);
    FILE *f = fopen(path, "r");
    if (f != NULL && fscanf(f, "%15s", display) != 1)
        snprintf(display, sizeof(display), ":0");
    if (f != NULL)
        fclose(f);
    setenv("DISPLAY", display, 1);

    // a script's interpreter is a Linux program too
    char line[256] = "";
    snprintf(path, sizeof(path), "%s%s", ROOT, program);
    int fd = open(path, O_RDONLY);
    if (fd >= 0)
    {
        read(fd, line, sizeof(line) - 1);
        close(fd);
    }
    char *args[argc + 4], **next = args, interpreter[320];
    if (strncmp(line, "#!", 2) == 0)
    {
        line[strcspn(line, "\n")] = '\0';
        char *name = strtok(line + 2, " \t"), *arg = strtok(NULL, "");
        snprintf(interpreter, sizeof(interpreter), "%s%s", ROOT, name ? name : "/bin/sh");
        snprintf(path, sizeof(path), "%s", interpreter);
        *next++ = interpreter;
        if (arg != NULL)
            *next++ = arg;
        *next++ = program;
    }
    else
        *next++ = argv[1];
    for (int i = 2; i < argc; i++)
        *next++ = argv[i];
    *next = NULL;
    for (int i = WM_FD_PIXELS; i <= WM_FD_ACKS; i++) // the window wm made for us
        fcntl(i, F_SETFD, FD_CLOEXEC);
    execv(path, args);
    fprintf(stderr, "linux: %s: %s\n", program, strerror(errno));
    return 126;
}
