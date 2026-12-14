// Text editor (M28f): edit [FILE]. A multi-line text widget (UTF-8, arrows, Home/End, Enter, Backspace,
// Delete, Tab, wheel, a click places the cursor) with the file's name in a box and Open, Save and Save As buttons (the dialogs of M32b).
// shortcut: the whole text is one buffer, no selection or undo, and lines do not wrap.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <velos/vui.h>

#define ROW 18
#define PAD 4

struct area {
    vui_widget w;
    char *buf;
    size_t len, cap, cur;
    int top; // the first line shown
};

static vui_widget *name_box;
static struct area *area;
static bool unsaved; // M37b: closing (or a log out) asks first

static bool cont(char c) { return ((unsigned char)c & 0xC0) == 0x80; }

static size_t line_start(struct area *a, size_t i)
{
    while (i > 0 && a->buf[i - 1] != '\n')
        i--;
    return i;
}

static size_t line_end(struct area *a, size_t i)
{
    while (i < a->len && a->buf[i] != '\n')
        i++;
    return i;
}

static int line_of(struct area *a, size_t i)
{
    int n = 0;
    for (size_t k = 0; k < i; k++)
        n += a->buf[k] == '\n';
    return n;
}

static size_t start_of_line(struct area *a, int line)
{
    size_t i = 0;
    for (; line > 0 && i < a->len; i++)
        line -= a->buf[i] == '\n';
    return i;
}

// the pixel width of the first n bytes of the line at start
static int width_of(struct area *a, size_t start, size_t n)
{
    char tmp[512];
    n = n < sizeof(tmp) - 1 ? n : sizeof(tmp) - 1;
    memcpy(tmp, a->buf + start, n);
    tmp[n] = '\0';
    return vui_text_width(tmp);
}

// the byte of the line at start whose left edge is nearest x (pixels from the line's start)
static size_t at_x(struct area *a, size_t start, int x)
{
    size_t end = line_end(a, start), i = start;
    while (i < end)
    {
        size_t next = i + 1;
        while (next < end && cont(a->buf[next]))
            next++;
        if (width_of(a, start, next - start) > x)
            break;
        i = next;
    }
    return i;
}

static int x_of(struct area *a, size_t i)
{
    size_t s = line_start(a, i);
    return width_of(a, s, i - s);
}

static void insert(struct area *a, const char *s, size_t n)
{
    if (a->len + n + 1 > a->cap)
        a->buf = realloc(a->buf, a->cap = (a->len + n + 1) * 2);
    memmove(a->buf + a->cur + n, a->buf + a->cur, a->len - a->cur);
    memcpy(a->buf + a->cur, s, n);
    a->len += n;
    a->cur += n;
    unsaved = true;
}

static void erase(struct area *a, size_t from, size_t to)
{
    memmove(a->buf + from, a->buf + to, a->len - to);
    a->len -= to - from;
    a->cur = from;
    unsaved = true;
}

static int rows(struct area *a) { return (a->w.h - 2 * PAD) / ROW; }

static void show_cursor(struct area *a)
{
    int line = line_of(a, a->cur);
    if (line < a->top)
        a->top = line;
    if (line >= a->top + rows(a))
        a->top = line - rows(a) + 1;
    vui_invalidate(&a->w);
}

static void area_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    *pw = 60 * VUI_FONT_W;
    *ph = 24 * ROW;
}

static void area_draw(vui_widget *w)
{
    struct area *a = (struct area *)w;
    vui_fill(w->win, w->x, w->y, w->w, w->h, vui_theme.field);
    vui_frame(w->win, w->x, w->y, w->w, w->h, vui_has_focus(w) ? vui_theme.accent : vui_theme.border);
    size_t i = start_of_line(a, a->top);
    for (int r = 0; r < rows(a) + 1 && i <= a->len; r++)
    {
        size_t end = line_end(a, i);
        vui_text_n(w->win, w->x + PAD, w->y + PAD + r * ROW, a->buf + i, (int)(end - i), vui_theme.field_fg);
        if (a->cur >= i && a->cur <= end && vui_has_focus(w))
            vui_fill(w->win, w->x + PAD + width_of(a, i, a->cur - i), w->y + PAD + r * ROW, 1, ROW - 2, vui_theme.field_fg);
        i = end + 1;
    }
}

static int utf8(char *u, int ch)
{
    if (ch < 0x80)
        return u[0] = ch, 1;
    if (ch < 0x800)
        return u[0] = 0xC0 | ch >> 6, u[1] = 0x80 | (ch & 63), 2;
    if (ch < 0x10000)
        return u[0] = 0xE0 | ch >> 12, u[1] = 0x80 | (ch >> 6 & 63), u[2] = 0x80 | (ch & 63), 3;
    return u[0] = 0xF0 | ch >> 18, u[1] = 0x80 | (ch >> 12 & 63), u[2] = 0x80 | (ch >> 6 & 63), u[3] = 0x80 | (ch & 63), 4;
}

static int area_event(vui_widget *w, const struct vui_event *e)
{
    struct area *a = (struct area *)w;
    if (e->type == VUI_SCROLL)
    {
        a->top -= e->delta * 3;
        int last = line_of(a, a->len);
        a->top = a->top < 0 ? 0 : a->top > last ? last : a->top;
        vui_invalidate(w);
        return 1;
    }
    if (e->type == VUI_POINTER_DOWN && e->button == 0)
    {
        vui_focus(w);
        size_t s = start_of_line(a, a->top + (e->y - w->y - PAD) / ROW);
        a->cur = at_x(a, s, e->x - w->x - PAD);
        show_cursor(a);
        return 1;
    }
    if (e->type != VUI_KEY)
        return 0;
    switch (e->key)
    {
    case VUI_KEY_LEFT:
        while (a->cur > 0 && cont(a->buf[--a->cur]))
            ;
        break;
    case VUI_KEY_RIGHT:
        if (a->cur < a->len)
            while (++a->cur < a->len && cont(a->buf[a->cur]))
                ;
        break;
    case VUI_KEY_HOME:
        a->cur = line_start(a, a->cur);
        break;
    case VUI_KEY_END:
        a->cur = line_end(a, a->cur);
        break;
    case VUI_KEY_UP:
    case VUI_KEY_DOWN:
    {
        size_t s = line_start(a, a->cur), t;
        int x = x_of(a, a->cur);
        if (e->key == VUI_KEY_UP)
        {
            if (s == 0)
                return 1;
            t = line_start(a, s - 1);
        }
        else
        {
            t = line_end(a, a->cur) + 1;
            if (t > a->len)
                return 1;
        }
        a->cur = at_x(a, t, x);
        break;
    }
    case VUI_KEY_BACKSPACE:
        if (a->cur > 0)
        {
            size_t from = a->cur;
            while (from > 0 && cont(a->buf[--from]))
                ;
            erase(a, from, a->cur);
        }
        break;
    case VUI_KEY_DELETE:
        if (a->cur < a->len)
        {
            size_t to = a->cur + 1;
            while (to < a->len && cont(a->buf[to]))
                to++;
            erase(a, a->cur, to);
        }
        break;
    case VUI_KEY_ENTER:
        insert(a, "\n", 1);
        break;
    case VUI_KEY_TAB:
        insert(a, "    ", 4);
        break;
    default:
    {
        if (e->ch < 32 || (e->mods & (VUI_CTRL | VUI_ALT)))
            return 0;
        char u[4];
        insert(a, u, utf8(u, e->ch));
    }
    }
    show_cursor(a);
    return 1;
}

static void area_destroy(vui_widget *w) { free(((struct area *)w)->buf); }

static const struct vui_ops area_ops = { area_measure, NULL, area_draw, area_event, area_destroy };

static void load(const char *path, void *ctx)
{
    FILE *f = fopen(path, "r");
    if (f == NULL) // from the dialog (ctx set) a failure is reported; at start a new file is fine
    {
        if (ctx)
            vui_message_box("Open", "Cannot open that file.");
        return;
    }
    vui_textbox_set_text(name_box, path);
    area->len = fread(area->buf, 1, area->cap - 1, f); // shortcut: the first 64 KiB of a file
    fclose(f);
    area->cur = area->top = 0;
    unsaved = false;
    vui_invalidate(&area->w);
}

static void save(const char *path, void *ctx)
{
    (void)ctx;
    FILE *f = fopen(path, "w");
    if (f == NULL)
    {
        vui_message_box("Save", "Cannot write that file.");
        return;
    }
    vui_textbox_set_text(name_box, path);
    bool ok = fwrite(area->buf, 1, area->len, f) == area->len;
    if (fclose(f) == 0 && ok)
        unsaved = false;
    else
        vui_message_box("Save", "Writing that file failed.");
}

static void quit_now(void *win)
{
    vui_quit(win);
}

// the close box, or wm asking every window to close for a log out
static void on_close(vui_window *win, void *ctx)
{
    (void)ctx;
    if (!unsaved)
    {
        vui_quit(win);
        return;
    }
    char text[128];
    snprintf(text, sizeof(text), "Close without saving the changes to %s?", vui_textbox_text(name_box));
    vui_confirm("Unsaved changes", text, quit_now, win);
}

static void on_open(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    vui_file_dialog("Open", false, ".", NULL, load, (void *)1);
}

static void on_save(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    save(vui_textbox_text(name_box), NULL);
}

static void on_save_as(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    vui_file_dialog("Save As", true, ".", NULL, save, NULL);
}

static void on_file_menu(int item, void *ctx)
{
    (void)ctx;
    (item == 0 ? on_open : item == 1 ? on_save : on_save_as)(NULL, NULL);
}

// a file dragged here from the file manager opens (M32b)
static void on_drop(vui_window *win, int x, int y, void *ctx)
{
    (void)win, (void)x, (void)y, (void)ctx;
    char *path = vui_drop_payload();
    if (path[0])
        load(path, (void *)1);
    free(path);
}

int main(int argc, char **argv)
{
    vui_window *win = vui_window_new("Editor", 0, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    vui_widget *bar = vui_hbox(root);
    name_box = vui_textbox(bar, 30);
    vui_expand(name_box);
    vui_textbox_set_text(name_box, argc > 1 ? argv[1] : "note.txt");
    static const char *const file_items[] = { "Open", "Save", "Save As" };
    vui_menubar_add(bar, "File", file_items, 3, on_file_menu, NULL);
    area = calloc(1, sizeof(*area));
    area->cap = 65536;
    area->buf = malloc(area->cap);
    vui_widget_init(&area->w, root, &area_ops);
    area->w.flags |= VUI_FOCUSABLE | VUI_EXPAND | VUI_WANTS_TAB;
    area->w.cursor = 1;
    if (argc > 1)
        load(argv[1], NULL);
    vui_on_drop(win, on_drop, NULL);
    vui_on_close(win, on_close, NULL);
    vui_focus(&area->w);
    return vui_run(win);
}
