// The X11 window manager of linux.c (M50c). Xwayland runs without a root window of its own: each X11 window is a Wayland surface,
// and a window manager says which windows show, how big they are and which has the keys. It speaks the X11 protocol by itself, over
// the descriptor Xwayland gets with -wm. Every window it manages is at (0, 0) of X's screen, since only wm knows where it really
// is; menus (override-redirect windows) are placed by where they are from there.
#pragma once

struct xwin {
    struct xwin *next;
    uint32_t id, surface_id;            // X's, and its wl_surface's in Xwayland's connection (WL_SURFACE_ID)
    struct surface *s;
    struct view *v;
    bool or, mapped, closes, takes_focus, tip;
    int x, y, w, h;
    char title[64], class[24];
};

static struct conn xc = { .fd = -1 };   // us as X's client
static struct conn *xw;                 // Xwayland as ours
static struct xwin *xwins;
static uint32_t x_base, x_next, x_root, x_own, x_stamp;
static uint16_t x_seq;
static uint8_t x_composite;             // its opcode
static int x_fixes;                     // its first event
static bool x_setup, x_ready, x_owner;  // the connection's answer came; the atoms too; the clipboard is ours
static struct { uint16_t seq; uint8_t kind; uint32_t what; } x_waiting[512]; // requests whose answers are to come, oldest first
static int x_nwaiting;
enum { A_ATOM, A_FIXES, A_PROPERTY, A_CLIP };

enum { WM_S0, WM_PROTOCOLS, WM_DELETE_WINDOW, WM_TAKE_FOCUS, WM_STATE, WL_SURFACE_ID, NET_SUPPORTED, NET_SUPPORTING_WM_CHECK, NET_WM_NAME,
       NET_WM_STATE, NET_WM_STATE_FULLSCREEN, NET_WM_STATE_MAXIMIZED_VERT, NET_WM_STATE_MAXIMIZED_HORZ, NET_ACTIVE_WINDOW, NET_WM_WINDOW_TYPE,
       NET_WM_WINDOW_TYPE_TOOLTIP, NET_WM_WINDOW_TYPE_NOTIFICATION, NET_WM_WINDOW_TYPE_DND, UTF8_STRING, CLIPBOARD, TARGETS, TEXT_UTF8, VEL_CLIP,
       NATOMS };
static const char *const atom_names[] = { "WM_S0", "WM_PROTOCOLS", "WM_DELETE_WINDOW", "WM_TAKE_FOCUS", "WM_STATE", "WL_SURFACE_ID", "_NET_SUPPORTED",
    "_NET_SUPPORTING_WM_CHECK", "_NET_WM_NAME", "_NET_WM_STATE", "_NET_WM_STATE_FULLSCREEN", "_NET_WM_STATE_MAXIMIZED_VERT",
    "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_ACTIVE_WINDOW", "_NET_WM_WINDOW_TYPE", "_NET_WM_WINDOW_TYPE_TOOLTIP",
    "_NET_WM_WINDOW_TYPE_NOTIFICATION", "_NET_WM_WINDOW_TYPE_DND", "UTF8_STRING", "CLIPBOARD", "TARGETS", "text/plain;charset=utf-8", "VEL_CLIPBOARD" };
static uint32_t atoms[NATOMS];
#define XA_ATOM 4
#define XA_STRING 31
#define XA_WINDOW 33
#define XA_WM_CLASS 67
#define XA_WM_NAME 39

static bool x_running(void) { return xc.fd >= 0; }

// a request: its code, the byte after it, n numbers and bytes after them
static void x_send(uint8_t op, uint8_t b, int n, const uint32_t *words, const void *tail, size_t len)
{
    size_t total = 4 + (size_t)n * 4 + ((len + 3) & ~(size_t)3);
    uint8_t head[4] = { op, b, (uint8_t)(total / 4), (uint8_t)(total / 4 >> 8) };
    static const uint8_t zero[4];
    conn_send(&xc, head, 4);
    conn_send(&xc, words, (size_t)n * 4);
    if (len > 0)
        conn_send(&xc, tail, len);
    conn_send(&xc, zero, -len & 3);
    x_seq++;
}
#define X(op, b, ...) x_send(op, b, sizeof((uint32_t[]){ __VA_ARGS__ }) / 4, (uint32_t[]){ __VA_ARGS__ }, NULL, 0)

static void x_wait(uint8_t kind, uint32_t what)
{
    if (x_nwaiting == 512)
    {
        xc.dead = true; // it answers nothing
        return;
    }
    x_waiting[x_nwaiting].seq = x_seq;
    x_waiting[x_nwaiting].kind = kind;
    x_waiting[x_nwaiting++].what = what;
}

static void x_property(uint32_t win, uint32_t prop, uint32_t type, int format, const void *data, uint32_t n)
{
    x_send(18, 0, 5, (uint32_t[]){ win, prop, type, (uint32_t)format, n }, data, (size_t)n * format / 8);
}

static void x_ask(struct xwin *w, uint32_t prop)
{
    X(20, 0, w->id, prop, 0, 0, 64);
    x_wait(A_PROPERTY, w->id);
}

static struct xwin *x_find(uint32_t id)
{
    struct xwin *w = xwins;
    while (w != NULL && w->id != id)
        w = w->next;
    return w;
}

static void x_message(uint32_t win, uint32_t type, uint32_t d0, uint32_t d1)
{
    uint32_t e[8] = { 33 | 32 << 8, win, type, d0, d1 };
    x_send(25, 0, 2, (uint32_t[]){ win, 0 }, e, 32);
}

static void x_place(struct xwin *w) // where every window is; the program hears it even if nothing changed
{
    w->x = w->y = 0;
    X(12, 0, w->id, 0xF, 0, 0, w->w, w->h);
    uint32_t e[8] = { 22, w->id, w->id, 0, 0, (uint32_t)w->w | (uint32_t)w->h << 16, 0 };
    x_send(25, 0, 2, (uint32_t[]){ w->id, 1 << 17 }, e, 32); // StructureNotify
}

static void x_close(struct view *v)
{
    if (v->x->or) // a menu the user clicked away from: if that wasn't in another window of X, which it hears of, Escape closes it
        v->escape_at = now_ms() + 150;
    else if (v->x->closes)
        x_message(v->x->id, atoms[WM_PROTOCOLS], atoms[WM_DELETE_WINDOW], x_stamp);
    else
        X(113, 0, v->x->id); // KillClient
}

static void x_resize(struct view *v, int w, int h)
{
    if (v->x->or || (w == v->x->w && h == v->x->h))
        return;
    v->x->w = w;
    v->x->h = h;
    x_place(v->x);
}

static void x_focus(struct view *v)
{
    struct xwin *w = v->x;
    if (w->or)
        return;
    X(12, 0, w->id, 0x40, 0); // on top of the others
    X(42, 1, w->id, 0);
    if (w->takes_focus)
        x_message(w->id, atoms[WM_PROTOCOLS], atoms[WM_TAKE_FOCUS], x_stamp);
    x_property(x_root, atoms[NET_ACTIVE_WINDOW], XA_WINDOW, 32, &w->id, 1);
}

// a window that is mapped and whose surface has a picture shows
static void x_show(struct xwin *w)
{
    if (!w->mapped || w->s == NULL || w->s->px == NULL || w->v != NULL)
        return;
    struct view *v = view_new(w->s);
    if (v == NULL)
        return;
    w->v = v;
    v->x = w;
    snprintf(v->title, sizeof(v->title), "%s", w->title);
    snprintf(v->app, sizeof(v->app), "%s", w->class);
    if (w->or)
    {
        // it belongs to the menu under the pointer (a submenu), or to the window with the keys
        struct view *p = ptr_focus != NULL ? root_of(ptr_focus)->v : NULL;
        if (p == NULL || p->x == NULL || !p->open)
            p = active != NULL && active->x != NULL ? active : NULL;
        v->popup = true;
        v->menu = !w->tip;
        v->parent = p;
        if (p != NULL)
            v->at = (struct positioner){ .ax = w->x - p->x->x, .ay = w->y - p->x->y, .anchor = 5, .gravity = 8 };
    }
    view_dirty(v, 0, MAX_SIZE);
}

static void x_link(struct xwin *w)
{
    if (w->s != NULL || w->surface_id == 0 || xw == NULL || w->surface_id >= xw->nobjs || xw->objs[w->surface_id].type != SURFACE)
        return;
    w->s = xw->objs[w->surface_id].p;
    x_show(w);
}

static void x_view_ready(struct surface *s) // a commit: the surface may be one that a window waits for
{
    if (xw == NULL || s->c != xw)
        return;
    for (struct xwin *w = xwins; w != NULL; w = w->next)
        if (w->s == NULL)
            x_link(w);
        else if (w->s == s)
            x_show(w);
}

static void x_unshow(struct xwin *w)
{
    if (w->v != NULL)
        view_close(w->v);
    w->v = NULL;
}

static void x_hide(struct view *v) // its surface has no picture now
{
    x_unshow(v->x);
}

static void x_surface_gone(struct surface *s)
{
    for (struct xwin *w = xwins; w != NULL; w = w->next)
        if (w->s == s)
        {
            x_unshow(w);
            w->s = NULL;
            w->surface_id = 0;
        }
}

static void x_clipboard_changed(void)
{
    if (x_ready && !x_owner)
        X(22, 0, x_own, atoms[CLIPBOARD], 0);
    x_owner = x_ready;
}

static void x_state(struct xwin *w, uint32_t action, uint32_t atom)
{
    if (w->v == NULL || (atom != atoms[NET_WM_STATE_FULLSCREEN] && atom != atoms[NET_WM_STATE_MAXIMIZED_VERT]))
        return;
    w->v->maximized = action == 1 || (action == 2 && !w->v->maximized);
    x_property(w->id, atoms[NET_WM_STATE], XA_ATOM, 32, &atom, w->v->maximized);
    if (w->v->open)
        wm_window_send(&w->v->w, WM_REQ_MAXIMIZE, w->v->maximized, NULL);
}

static void x_wants_clipboard(const uint32_t *e) // a SelectionRequest: time, us, requestor, selection, target, property
{
    uint32_t to = e[3], target = e[5], prop = e[6] != 0 ? e[6] : e[5];
    if (target == atoms[TARGETS])
        x_property(to, prop, XA_ATOM, 32, (uint32_t[]){ atoms[TARGETS], atoms[UTF8_STRING], atoms[TEXT_UTF8], XA_STRING }, 4);
    else if (target == atoms[UTF8_STRING] || target == atoms[TEXT_UTF8] || target == XA_STRING)
    {
        size_t n;
        char *text = clip_read(&n);
        x_property(to, prop, target, 8, text, (uint32_t)n);
        free(text);
    }
    else
        prop = 0;
    uint32_t answer[8] = { 31, e[1], to, e[4], target, prop };
    x_send(25, 0, 2, (uint32_t[]){ to, 0 }, answer, 32);
}

static void x_event(const uint8_t *b)
{
    uint32_t e[8];
    memcpy(e, b, 32);
    #define H(at) ((int16_t)(b[at] | b[(at) + 1] << 8)) // a 16-bit field
    struct xwin *w;
    switch (b[0] & 0x7F)
    {
        case 16: // CreateNotify
            if (e[2] == x_own || x_find(e[2]) != NULL)
                break;
            w = xalloc(NULL, sizeof(*w));
            *w = (struct xwin){ .next = xwins, .id = e[2], .x = H(12), .y = H(14), .w = (uint16_t)H(16), .h = (uint16_t)H(18), .or = b[22] };
            xwins = w;
            X(2, 0, w->id, 1 << 11, 1 << 22); // its properties' changes
            x_ask(w, XA_WM_NAME);
            x_ask(w, atoms[NET_WM_NAME]);
            x_ask(w, XA_WM_CLASS);
            x_ask(w, atoms[WM_PROTOCOLS]);
            x_ask(w, atoms[NET_WM_WINDOW_TYPE]);
            break;
        case 17: // DestroyNotify
            for (struct xwin **p = &xwins; *p != NULL; p = &(*p)->next)
                if ((*p)->id == e[2])
                {
                    w = *p;
                    x_unshow(w);
                    *p = w->next;
                    free(w);
                    break;
                }
            break;
        case 18: // UnmapNotify
            if ((w = x_find(e[2])) != NULL)
            {
                w->mapped = false;
                x_unshow(w);
                w->s = NULL; // the next time it is another surface
                w->surface_id = 0;
                if (!w->or)
                    x_property(w->id, atoms[WM_STATE], atoms[WM_STATE], 32, (uint32_t[]){ 0, 0 }, 2);
            }
            break;
        case 19: // MapNotify
            if ((w = x_find(e[2])) != NULL)
            {
                w->mapped = true;
                w->or = b[12];
                x_link(w);
                x_show(w);
            }
            break;
        case 20: // MapRequest
            if ((w = x_find(e[2])) == NULL)
                break;
            w->w = imin(w->w, screen_w / S);
            w->h = imin(w->h, screen_h / S);
            x_place(w);
            x_property(w->id, atoms[WM_STATE], atoms[WM_STATE], 32, (uint32_t[]){ 1, 0 }, 2);
            X(8, 0, w->id);
            break;
        case 22: // ConfigureNotify
            if ((w = x_find(e[2])) != NULL)
                w->x = H(16), w->y = H(18), w->w = (uint16_t)H(20), w->h = (uint16_t)H(22);
            break;
        case 23: // ConfigureRequest
            if ((w = x_find(e[2])) == NULL)
                break;
            if (H(26) & 4)
                w->w = (uint16_t)H(20);
            if (H(26) & 8)
                w->h = (uint16_t)H(22);
            x_place(w);
            break;
        case 28: // PropertyNotify
            x_stamp = e[3];
            if ((w = x_find(e[1])) != NULL && b[16] == 0
                && (e[2] == XA_WM_NAME || e[2] == atoms[NET_WM_NAME] || e[2] == atoms[WM_PROTOCOLS] || e[2] == atoms[NET_WM_WINDOW_TYPE] || e[2] == XA_WM_CLASS))
                x_ask(w, e[2]);
            break;
        case 30: x_wants_clipboard(e); break;
        case 31: // SelectionNotify: the text we asked for
            if (e[5] != 0)
            {
                X(20, 1, x_own, atoms[VEL_CLIP], 0, 0, CLIP_MAX / 4);
                x_wait(A_CLIP, 0);
            }
            break;
        case 33: // ClientMessage
            if ((w = x_find(e[1])) == NULL)
                break;
            if (e[2] == atoms[WL_SURFACE_ID])
            {
                w->surface_id = e[3];
                w->s = NULL;
                x_link(w);
            }
            else if (e[2] == atoms[NET_WM_STATE])
            {
                x_state(w, e[3], e[4]);
                if (e[5] != 0 && e[4] != atoms[NET_WM_STATE_MAXIMIZED_VERT]) // horizontal and vertical come together: once is enough
                    x_state(w, e[3], e[5]);
            }
            break;
        default:
            if (x_fixes != 0 && (b[0] & 0x7F) == x_fixes && e[3] == atoms[CLIPBOARD] && e[2] != x_own)
            {
                x_owner = false;
                if (e[2] != 0)
                    X(24, 0, x_own, atoms[CLIPBOARD], atoms[UTF8_STRING], atoms[VEL_CLIP], 0);
            }
    }
}

// the atoms are known: we become the window manager, and Xwayland lets the programs in
static void x_begin(void)
{
    x_ready = true;
    x_own = x_base | ++x_next;
    X(1, 0, x_own, x_root, 0xFFFFFFFF, 1 | 1 << 16, 0 | 2 << 16, 0, 0); // CreateWindow: 1 x 1 off the screen, input only
    X(2, 0, x_root, 1 << 11, 1 << 19 | 1 << 20);                      // SubstructureNotify and SubstructureRedirect
    if (x_composite != 0)
        X(x_composite, 2, x_root, 1); // RedirectSubwindows, by us: only then has a window a surface of its own
    for (int i = 0; i < 2; i++)
        x_property(i ? x_own : x_root, atoms[NET_SUPPORTING_WM_CHECK], XA_WINDOW, 32, &x_own, 1);
    x_property(x_own, atoms[NET_WM_NAME], atoms[UTF8_STRING], 8, "VEL OS", 6);
    x_property(x_root, atoms[NET_SUPPORTED], XA_ATOM, 32, atoms + NET_SUPPORTED, UTF8_STRING - NET_SUPPORTED);
    if (x_fixes != 0)
    {
        X(x_fixes >> 8, 0, 5, 0);                                         // XFixesQueryVersion
        x_wait(A_FIXES, 1);
        X(x_fixes >> 8, 2, x_root, atoms[CLIPBOARD], 1);                  // who owns the clipboard
        x_fixes &= 0xFF;
    }
    clip_look();
    x_owner = false;
    if (clip_any)
        x_clipboard_changed();
    X(22, 0, x_own, atoms[WM_S0], 0);
}

static void x_answer(const uint8_t *b, size_t n)
{
    uint16_t seq = (uint16_t)(b[2] | b[3] << 8);
    while (x_nwaiting > 0 && x_waiting[0].seq != seq) // it ended in an error
        memmove(x_waiting, x_waiting + 1, sizeof(x_waiting[0]) * --x_nwaiting);
    if (x_nwaiting == 0)
        return;
    int kind = x_waiting[0].kind;
    uint32_t what = x_waiting[0].what, e[8];
    memmove(x_waiting, x_waiting + 1, sizeof(x_waiting[0]) * --x_nwaiting);
    memcpy(e, b, 32);
    if (kind == A_ATOM)
    {
        atoms[what] = e[2];
        if (what == NATOMS - 1)
            x_begin();
    }
    else if (kind == A_FIXES && what == 0 && b[8])
        x_fixes = b[10] | b[9] << 8; // the first event, and its opcode for x_begin
    else if (kind == A_FIXES && what == 2 && b[8])
        x_composite = b[9];
    else if (kind == A_PROPERTY || kind == A_CLIP)
    {
        const char *data = (const char *)b + 32;
        size_t len = e[4] * (size_t)(b[1] / 8);
        if (len > n - 32)
            len = n - 32;
        if (kind == A_CLIP)
        {
            // shortcut: text above 64 KiB (INCR) is not copied, as VEL OS's clipboard holds no more
            if (b[1] == 8 && len > 0)
            {
                x_owner = true; // the program keeps it: x_clipboard_changed would take it over
                selection = NULL;
                clip_store(data, len);
                if (kb_focus != NULL && kb_focus->c != xw)
                    offer_selection(kb_focus->c);
                x_owner = false;
            }
            return;
        }
        struct xwin *w = x_find(what);
        if (w == NULL || len == 0)
            return;
        if (b[1] == 8 && e[2] == XA_STRING && memchr(data, '\0', len) != NULL) // WM_CLASS: instance, class
        {
            const char *class = memchr(data, '\0', len);
            class++;
            snprintf(w->class, sizeof(w->class), "%.*s", (int)(len - (class - data)), class);
            if (w->v != NULL && w->v->open)
                wm_window_send(&w->v->w, WM_REQ_APP, 0, w->class);
        }
        else if (b[1] == 8)
        {
            snprintf(w->title, sizeof(w->title), "%.*s", (int)len, data);
            if (w->v != NULL && w->v->open && !w->or)
                wm_window_send(&w->v->w, WM_REQ_TITLE, 0, w->title);
        }
        else if (b[1] == 32)
            for (size_t i = 0; i < len / 4; i++)
            {
                uint32_t atom;
                memcpy(&atom, data + i * 4, 4);
                w->closes |= atom == atoms[WM_DELETE_WINDOW];
                w->takes_focus |= atom == atoms[WM_TAKE_FOCUS];
                w->tip |= atom == atoms[NET_WM_WINDOW_TYPE_TOOLTIP] || atom == atoms[NET_WM_WINDOW_TYPE_NOTIFICATION] || atom == atoms[NET_WM_WINDOW_TYPE_DND];
            }
    }
}

static void x_start(void)
{
    int wm[2], wl[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wm) < 0)
        return;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wl) < 0)
    {
        close(wm[0]), close(wm[1]);
        return;
    }
    pid_t pid = fork();
    if (pid == 0)
    {
        int fds[3] = { x_listener, wm[1], wl[1] };
        for (int i = 0; i < 3; i++)
            fds[i] = fcntl(fds[i], F_DUPFD, 100);
        for (int i = 0; i < 3; i++)
            dup2(fds[i], 3 + i), close(fds[i]);
        char display[8];
        snprintf(display, sizeof(display), ":%d", x_display);
        setenv("WAYLAND_SOCKET", "5", 1);
        setenv("PATH", "/usr/bin:/bin", 1);
        signal(SIGPIPE, SIG_DFL);
        execl(ROOT "/usr/bin/Xwayland", "Xwayland", display, "-rootless", "-shm", "-noreset", "-listenfd", "3", "-wm", "4", (char *)NULL);
        perror("linux: " ROOT "/usr/bin/Xwayland");
        _exit(127);
    }
    close(wm[1]);
    close(wl[1]);
    xc = (struct conn){ .fd = wm[0] };
    fcntl(wm[0], F_SETFL, O_NONBLOCK);
    x_setup = x_ready = false;
    x_seq = 0;
    x_nwaiting = x_fixes = x_composite = 0;
    x_next = 0;
    conn_send(&xc, (uint8_t[]){ 'l', 0, 11, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, 12);
    for (int i = 0; i < MAX_CONNS; i++)
        if (conns[i].fd < 0)
        {
            conn_new(wl[0]);
            xw = &conns[i];
            return;
        }
    close(wl[0]);
}

static void x_end(void) // Xwayland is gone: a new connection to its display starts another
{
    while (xwins != NULL)
    {
        struct xwin *w = xwins;
        x_unshow(w);
        xwins = w->next;
        free(w);
    }
    if (!x_ready) // it never ran: programs hear that there is no display, instead of waiting for the next that ends so
    {
        fprintf(stderr, "linux: Xwayland doesn't start\n");
        close(x_listener);
        x_listener = -1;
    }
    close(xc.fd);
    free(xc.out);
    xc = (struct conn){ .fd = -1 };
    if (xw != NULL && xw->fd >= 0)
        conn_close(xw);
    xw = NULL;
    x_ready = x_owner = false;
}

static void x_run(void)
{
    if (!x_running())
        return;
    if (!conn_fill(&xc) || xc.dead || xw == NULL || xw->fd < 0)
        return x_end();
    size_t done = 0;
    if (!x_setup && xc.nin >= 8)
    {
        size_t n = 8 + 4 * (size_t)(xc.in[6] | xc.in[7] << 8);
        if (xc.in[0] != 1 || n < 44 || n > sizeof(xc.in))
            return x_end();
        if (xc.nin < n)
            return;
        memcpy(&x_base, xc.in + 12, 4);
        size_t root = 40 + ((xc.in[24] | xc.in[25] << 8) + 3u) / 4 * 4 + 8 * (size_t)xc.in[29];
        if (root + 4 > n)
            return x_end();
        memcpy(&x_root, xc.in + root, 4);
        done = n;
        x_setup = true;
        x_send(98, 0, 1, (uint32_t[]){ 6 }, "XFIXES", 6);
        x_wait(A_FIXES, 0);
        x_send(98, 0, 1, (uint32_t[]){ 9 }, "Composite", 9);
        x_wait(A_FIXES, 2);
        for (int i = 0; i < NATOMS; i++)
        {
            x_send(16, 0, 1, (uint32_t[]){ (uint32_t)strlen(atom_names[i]) }, atom_names[i], strlen(atom_names[i]));
            x_wait(A_ATOM, i);
        }
    }
    while (x_setup && xc.nin - done >= 32)
    {
        const uint8_t *b = xc.in + done;
        uint32_t extra = 0;
        if (b[0] == 1)
            memcpy(&extra, b + 4, 4);
        size_t n = 32 + (size_t)extra * 4;
        if (n > sizeof(xc.in) - 4096)
        {
            xc.dead = true; // nothing we ask has an answer this long
            break;
        }
        if (xc.nin - done < n)
            break;
        if (b[0] == 1)
            x_answer(b, n);
        else if (b[0] != 0)
            x_event(b);
        else
            fprintf(stderr, "linux: X11 error %d in request %d.%d\n", b[1], b[10], b[8]);
        done += n;
    }
    memmove(xc.in, xc.in + done, xc.nin - done);
    xc.nin -= done;
    conn_flush(&xc);
}
