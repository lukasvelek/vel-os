// A window to draw in, for wm, built on libvui (user/vui): the left button draws on the canvas with the tool, size and
// colour chosen above it. Ctrl+Z takes the last change back and Ctrl+Y (or Ctrl+Shift+Z) makes it again, keys 1-5 pick a
// colour, Ctrl+V pastes an image from the clipboard (M32b), Escape or the close box quits. paint [FILE] opens a picture;
// it is saved as PNG and exported as JPEG. The wheel (with Shift: sideways), the bars and the arrows scroll a picture
// bigger than the window. paint --selftest: make test.
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <jpeglib.h>
#include <velos/theme.h>
#include <velos/vui.h>
#include <velos/wm.h>
#include "png.h"

#define NEW_W 800
#define NEW_H 600
#define MOST_PIXELS (24l << 20) // a 24 megapixel photo; each takes 9 bytes here, and undo

enum { PENCIL, BRUSH, MARKER, ERASER };
static const struct { int width[3], strength; } tools[] = { // the stroke's width for each size, and how much it covers of 255
    [PENCIL] = { { 1, 3, 5 }, 255 }, [BRUSH] = { { 5, 10, 20 }, 255 }, [MARKER] = { { 10, 18, 30 }, 100 }, [ERASER] = { { 10, 20, 40 }, 255 },
};
static const struct { uint32_t rgb; const char *name; } colours[] = { // the first five are the keys 1-5's
    { 0x000000, N_("Black") }, { 0xD02020, N_("Red") }, { 0x20A020, N_("Green") }, { 0x2040D0, N_("Blue") }, { 0xE0A000, N_("Amber") },
    { 0xF07020, N_("Orange") }, { 0xF8E040, N_("Yellow") }, { 0x90D040, N_("Lime") }, { 0x109090, N_("Teal") }, { 0x50B0F0, N_("Sky blue") },
    { 0x8030B0, N_("Purple") }, { 0xF080B0, N_("Pink") }, { 0x805030, N_("Brown") }, { 0x707070, N_("Dark grey") }, { 0xC0C0C0, N_("Light grey") },
    { 0xFFFFFF, N_("White") },
};
#define COLOURS (int)(sizeof(colours) / sizeof(colours[0]))

static int tool = BRUSH, size, chosen; // chosen: a colour's index, COLOURS for the mixed one
static uint32_t mixed = 0x4F6F91;
static vui_window *main_win;
static vui_widget *canvas, *palette, *undo_button, *redo_button, *sheet, *view; // sheet: the view and its bars; view: the part of the canvas that is seen
static char path[PATH_MAX]; // the picture's file, or ""
static bool keeps;          // saving to path loses nothing: it is a PNG without transparency
static bool unsaved, painting;

static void retitle(void)
{
    char title[300];
    const char *slash = strrchr(path, '/');
    snprintf(title, sizeof(title), "%s%s \u2014 %s", unsaved ? "\u2022 " : "", path[0] ? slash ? slash + 1 : path : _("Untitled"), _("Paint"));
    vui_window_set_title(main_win, title);
}

// ---- undo: what was under each change, at most this much of it (the last change always) ----
#define STEPS 20
#define UNDO_BYTES (128l << 20)
struct patch { int x, y, w, h; uint32_t *px; };
static struct patch undo[STEPS], redo[STEPS];
static int nundo, nredo;
static uint32_t *before; // the picture without the change that is being made
static uint8_t *covered; // how much of each pixel this stroke covers: where it crosses itself a marker gets no darker
static int area[4];      // what the change touches: x0, y0, x1, y1

static void forget(struct patch *list, int *n, int count) // the oldest ones
{
    for (int i = 0; i < count; i++)
        free(list[i].px);
    memmove(list, list + count, (size_t)(*n -= count) * sizeof(*list));
}

static void touch(int x0, int y0, int x1, int y1) // the change grows by this, x1 and y1 not in it
{
    int w, h;
    vui_canvas_pixels(canvas, &w, &h);
    x0 = x0 > 0 ? x0 : 0, y0 = y0 > 0 ? y0 : 0, x1 = x1 < w ? x1 : w, y1 = y1 < h ? y1 : h;
    if (x0 >= x1 || y0 >= y1)
        return;
    bool first = area[2] == 0;
    area[0] = first || x0 < area[0] ? x0 : area[0], area[1] = first || y0 < area[1] ? y0 : area[1];
    area[2] = x1 > area[2] ? x1 : area[2], area[3] = y1 > area[3] ? y1 : area[3];
    vui_canvas_invalidate(canvas, x0, y0, x1 - x0, y1 - y0);
}

static void show_steps(void)
{
    vui_enable(undo_button, nundo > 0);
    vui_enable(redo_button, nredo > 0);
}

static void changed(void) // the change is complete
{
    int w, h;
    const uint32_t *px = vui_canvas_pixels(canvas, &w, &h);
    struct patch p = { area[0], area[1], area[2] - area[0], area[3] - area[1], NULL };
    memset(area, 0, sizeof(area));
    if (p.w == 0)
        return;
    forget(redo, &nredo, nredo);
    p.px = malloc((size_t)p.w * p.h * 4);
    for (int y = 0; y < p.h; y++)
    {
        size_t at = (size_t)(p.y + y) * w + p.x;
        if (p.px)
            memcpy(p.px + (size_t)y * p.w, before + at, (size_t)p.w * 4);
        memcpy(before + at, px + at, (size_t)p.w * 4);
        memset(covered + at, 0, (size_t)p.w);
    }
    if (p.px == NULL) // the older ones do not fit the picture without this one
        forget(undo, &nundo, nundo);
    else
    {
        long bytes = (long)p.w * p.h * 4;
        int keep = nundo;
        while (keep > 0 && nundo - keep < STEPS - 1 && (bytes += (long)undo[keep - 1].w * undo[keep - 1].h * 4) <= UNDO_BYTES)
            keep--;
        forget(undo, &nundo, keep);
        undo[nundo++] = p;
    }
    show_steps();
    if (!unsaved)
        unsaved = true, retitle();
}

static void step(struct patch *from, int *nfrom, struct patch *to, int *nto) // the last patch and the picture change places
{
    if (painting || *nfrom == 0)
        return;
    int w, h;
    uint32_t *px = vui_canvas_pixels(canvas, &w, &h);
    struct patch p = to[(*nto)++] = from[--*nfrom];
    for (int y = 0; y < p.h; y++)
        for (int x = 0; x < p.w; x++)
        {
            size_t at = (size_t)(p.y + y) * w + p.x + x, i = (size_t)y * p.w + x;
            uint32_t was = px[at];
            px[at] = before[at] = p.px[i];
            p.px[i] = was;
        }
    vui_canvas_invalidate(canvas, p.x, p.y, p.w, p.h);
    show_steps();
    if (!unsaved)
        unsaved = true, retitle();
}

static void on_undo(vui_widget *w, void *ctx) { (void)w, (void)ctx, step(undo, &nundo, redo, &nredo); }
static void on_redo(vui_widget *w, void *ctx) { (void)w, (void)ctx, step(redo, &nredo, undo, &nundo); }

static void on_clear(vui_widget *button, void *ctx)
{
    (void)button, (void)ctx;
    int w, h;
    uint32_t *px = vui_canvas_pixels(canvas, &w, &h);
    if (painting)
        return;
    for (long i = 0; i < (long)w * h; i++)
        px[i] = 0xFFFFFF;
    touch(0, 0, w, h);
    changed();
}

static void paste(void) // the clipboard's image at the top left of what is seen
{
    int iw, ih, w, h, left = view->x - canvas->x, top = view->y - canvas->y;
    uint32_t *img = painting ? NULL : vui_clipboard_get_image(&iw, &ih);
    uint32_t *px = vui_canvas_pixels(canvas, &w, &h);
    if (img == NULL)
        return;
    for (int y = 0; y < ih && top + y < h; y++)
        for (int x = 0; x < iw && left + x < w; x++)
            px[(size_t)(top + y) * w + left + x] = img[(size_t)y * iw + x] & 0xFFFFFF;
    free(img);
    touch(left, top, left + iw, top + ih);
    changed();
}

// ---- drawing ----
static int last_x, last_y;

static uint32_t mix(uint32_t under, uint32_t over, int part) // part of 255
{
    uint32_t out = 0;
    for (int k = 0; k < 24; k += 8)
        out |= (uint32_t)(((int)(under >> k & 255) * (255 - part) + (int)(over >> k & 255) * part + 127) / 255) << k;
    return out;
}

static void draw_to(int x, int y) // a round-ended line from the last point, over the picture before the stroke
{
    int w, h;
    uint32_t *px = vui_canvas_pixels(canvas, &w, &h), colour = tool == ERASER ? 0xFFFFFF : chosen < COLOURS ? colours[chosen].rgb : mixed;
    float r = tools[tool].width[size] / 2.0f, dx = x - last_x, dy = y - last_y, length2 = dx * dx + dy * dy;
    int pad = (int)r + 1;
    int x0 = (x < last_x ? x : last_x) - pad, x1 = (x > last_x ? x : last_x) + pad, y0 = (y < last_y ? y : last_y) - pad, y1 = (y > last_y ? y : last_y) + pad;
    for (int py = y0 > 0 ? y0 : 0; py <= y1 && py < h; py++)
        for (int qx = x0 > 0 ? x0 : 0; qx <= x1 && qx < w; qx++)
        {
            float t = length2 > 0 ? ((qx - last_x) * dx + (py - last_y) * dy) / length2 : 0;
            t = t < 0 ? 0 : t > 1 ? 1 : t;
            float ex = qx - last_x - t * dx, ey = py - last_y - t * dy, c = r + 0.5f - sqrtf(ex * ex + ey * ey);
            int cover = tool == PENCIL ? (c >= 0.5f) * 255 : c <= 0 ? 0 : c >= 1 ? 255 : (int)(c * 255); // the pencil has hard edges
            size_t i = (size_t)py * w + qx;
            if (cover <= covered[i])
                continue;
            covered[i] = (uint8_t)cover;
            px[i] = mix(before[i], colour, cover * tools[tool].strength / 255);
        }
    touch(x0, y0, x1 + 1, y1 + 1);
    last_x = x, last_y = y;
}

static int sheet_event(vui_widget *w, const struct vui_event *e);
static void on_canvas(vui_widget *w, const struct vui_event *e, void *ctx)
{
    (void)w, (void)ctx;
    if (e->type == VUI_POINTER_DOWN && e->button == 0 && !painting)
    {
        painting = true;
        last_x = e->x, last_y = e->y;
        draw_to(e->x, e->y);
    }
    else if (e->type == VUI_POINTER_MOVE && painting)
        draw_to(e->x, e->y);
    else if (e->type == VUI_POINTER_UP && e->button == 0 && painting)
        painting = false, changed();
    else if (e->type == VUI_SCROLL) // a canvas uses every event but keys
        sheet_event(sheet, e);
}

// ---- a picture bigger than the window ----
#define BAR 10
static int off_x, off_y;   // the canvas's pixel at the view's top left
static int dragged, grip;  // the bar the pointer has (1: down, 2: sideways), and where on its thumb

static void view_layout(vui_widget *w)
{
    int cw, ch;
    vui_canvas_pixels(canvas, &cw, &ch);
    vui_place(canvas, w->x - off_x, w->y - off_y, cw, ch);
    canvas->x = w->x - off_x; // a picture is not mirrored in a right-to-left language
}

static void sheet_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    *pw = NEW_W + BAR, *ph = 440; // fits a screen of 768 rows
}

static void sheet_layout(vui_widget *w)
{
    int cw, ch;
    vui_canvas_pixels(canvas, &cw, &ch);
    int down = ch > w->h ? BAR : 0, across = cw > w->w - down ? BAR : 0;
    down = ch > w->h - across ? BAR : 0;
    int vw = w->w - down, vh = w->h - across;
    off_x = off_x > cw - vw ? cw - vw : off_x, off_y = off_y > ch - vh ? ch - vh : off_y;
    off_x = off_x < 0 ? 0 : off_x, off_y = off_y < 0 ? 0 : off_y;
    vui_place(view, w->x, w->y, vw, vh);
}

static void scroll_to(int x, int y)
{
    off_x = x, off_y = y;
    sheet_layout(sheet);
    vui_invalidate(sheet);
}

static bool thumb(int which, int *at, int *length) // of a bar, from the view's edge; false: there is no such bar
{
    int cw, ch;
    vui_canvas_pixels(canvas, &cw, &ch);
    int all = which == 1 ? ch : cw, seen = which == 1 ? view->h : view->w, off = which == 1 ? off_y : off_x;
    if (all <= seen)
        return false;
    *length = (int)((long)seen * seen / all) > 24 ? (int)((long)seen * seen / all) : 24;
    *at = (int)((long)(seen - *length) * off / (all - seen));
    return true;
}

static void sheet_draw(vui_widget *w)
{
    int at, length;
    vui_fill(w->win, w->x, w->y, w->w, w->h, vui_theme.bg);
    if (thumb(1, &at, &length))
        vui_fill_round(w->win, (vui_rtl() ? w->x : w->x + view->w) + 2, w->y + at, BAR - 4, length, 3, dragged == 1 ? vui_theme.accent : vui_theme.border);
    if (thumb(2, &at, &length))
        vui_fill_round(w->win, view->x + at, w->y + view->h + 2, length, BAR - 4, 3, dragged == 2 ? vui_theme.accent : vui_theme.border);
}

static int sheet_event(vui_widget *w, const struct vui_event *e)
{
    int at, length;
    if (e->type == VUI_SCROLL)
    {
        bool sideways = (e->mods & VUI_SHIFT) || !thumb(1, &at, &length);
        scroll_to(off_x - (sideways ? e->delta * 48 : 0), off_y - (sideways ? 0 : e->delta * 48));
        return 1;
    }
    if (e->type == VUI_POINTER_DOWN && e->button == 0)
    {
        int which = e->y >= w->y + view->h ? 2 : 1, on = which == 1 ? e->y - view->y : e->x - view->x;
        if (!thumb(which, &at, &length))
            return 0;
        dragged = which;
        grip = on >= at && on < at + length ? on - at : length / 2; // beside the thumb: it comes to the pointer
    }
    else if (e->type == VUI_POINTER_UP && dragged)
    {
        dragged = 0;
        vui_invalidate(w);
        return 1;
    }
    else if (e->type != VUI_POINTER_MOVE || !dragged || !thumb(dragged, &at, &length))
        return 0;
    int cw, ch;
    vui_canvas_pixels(canvas, &cw, &ch);
    int seen = dragged == 1 ? view->h : view->w, on = dragged == 1 ? e->y - view->y : e->x - view->x;
    int off = seen > length ? (int)((long)(on - grip) * ((dragged == 1 ? ch : cw) - seen) / (seen - length)) : 0;
    scroll_to(dragged == 1 ? off_x : off, dragged == 1 ? off : off_y);
    return 1;
}

static void view_measure(vui_widget *w, int *pw, int *ph) { (void)w, *pw = *ph = 0; }
static const struct vui_ops sheet_ops = { sheet_measure, sheet_layout, sheet_draw, sheet_event, NULL }, view_ops = { view_measure, view_layout, NULL, NULL, NULL };

// ---- files ----
static bool set_picture(const uint32_t *img, int w, int h) // img: 0xAARRGGBB, or NULL for white. false: no memory for it
{
    size_t n = (size_t)w * h;
    uint32_t *copy = malloc(n * 4), *room = malloc(n * 4); // room: the canvas's own, which does not fail softly
    uint8_t *cover = calloc(n, 1);
    free(room);
    if (copy == NULL || room == NULL || cover == NULL)
    {
        free(copy), free(cover);
        return false;
    }
    forget(undo, &nundo, nundo), forget(redo, &nredo, nredo);
    show_steps();
    free(before), free(covered);
    before = copy, covered = cover;
    if (canvas)
        vui_destroy(canvas);
    canvas = vui_canvas(view, w, h, on_canvas, NULL);
    vui_name(canvas, _("Picture"));
    uint32_t *px = vui_canvas_pixels(canvas, &w, &h);
    keeps = true;
    for (size_t i = 0; img && i < n; i++)
    {
        px[i] = mix(0xFFFFFF, img[i] & 0xFFFFFF, img[i] >> 24);
        keeps = keeps && img[i] >> 24 == 255;
    }
    memcpy(before, px, n * 4);
    off_x = off_y = 0;
    path[0] = '\0';
    unsaved = false;
    vui_focus(canvas);
    retitle();
    return true;
}

static bool ends_in(const char *name, const char *end)
{
    size_t n = strlen(name), k = strlen(end);
    return n > k && strcasecmp(name + n - k, end) == 0;
}

static bool open_file(const char *file)
{
    int w, h;
    char name[PATH_MAX];
    snprintf(name, sizeof(name), "%s", file);
    uint32_t *img = vui_thumbnail(name, 0, &w, &h); // decoded in a sandbox
    bool fits = img && (long)w * h <= MOST_PIXELS && set_picture(img, w, h);
    if (!fits)
        vui_message_box(_("Open"), img ? _("That picture is too big.") : _("Cannot open that file."));
    free(img);
    if (!fits)
        return false;
    strcpy(path, name);
    keeps = keeps && ends_in(path, ".png");
    retitle();
    return true;
}

static jmp_buf jpg_failed;
static void on_jpg_error(j_common_ptr c) { (void)c; longjmp(jpg_failed, 1); }

static int jpg_write(const char *file, const uint32_t *px, int width, int height)
{
    struct jpeg_compress_struct c;
    struct jpeg_error_mgr err;
    FILE *f = fopen(file, "wb");
    uint8_t *line = malloc((size_t)width * 3);
    if (f == NULL || line == NULL)
    {
        if (f)
            fclose(f);
        free(line);
        return -1;
    }
    c.err = jpeg_std_error(&err);
    err.error_exit = on_jpg_error;
    jpeg_create_compress(&c);
    if (setjmp(jpg_failed)) // a full disk, or a side over 65500 pixels
    {
        jpeg_destroy_compress(&c);
        fclose(f);
        free(line);
        return -1;
    }
    jpeg_stdio_dest(&c, f);
    c.image_width = (unsigned)width, c.image_height = (unsigned)height, c.input_components = 3, c.in_color_space = JCS_RGB;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, 90, TRUE);
    jpeg_start_compress(&c, TRUE);
    while (c.next_scanline < c.image_height)
    {
        const uint32_t *from = px + (size_t)c.next_scanline * width;
        for (int i = 0; i < width; i++)
            line[3 * i] = (uint8_t)(from[i] >> 16), line[3 * i + 1] = (uint8_t)(from[i] >> 8), line[3 * i + 2] = (uint8_t)from[i];
        JSAMPROW rows[1] = { line };
        jpeg_write_scanlines(&c, rows, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    free(line);
    return fclose(f) == 0 ? 0 : -1;
}

static bool write_picture(const char *file, bool jpg) // beside it and then in its place: a failure leaves the old file whole
{
    char real[PATH_MAX], temp[PATH_MAX + 8];
    struct stat st;
    int w, h;
    const uint32_t *px = vui_canvas_pixels(canvas, &w, &h);
    if (realpath(file, real) == NULL) // else what a link leads to
        snprintf(real, sizeof(real), "%s", file);
    bool old = stat(real, &st) == 0;
    if (old && (!S_ISREG(st.st_mode) || access(real, W_OK) < 0))
        return false;
    mode_t mask = umask(0);
    umask(mask);
    snprintf(temp, sizeof(temp), "%s.XXXXXX", real);
    int fd = mkstemp(temp);
    if (fd < 0)
        return false;
    bool ok = (jpg ? jpg_write : png_write)(temp, px, w, h) == 0 && fchmod(fd, old ? st.st_mode & 0777 : 0666 & ~mask) == 0 && fsync(fd) == 0;
    close(fd);
    ok = ok && rename(temp, real) == 0;
    if (!ok)
        unlink(temp);
    return ok;
}

enum { DO_NOTHING, DO_NEW, DO_OPEN, DO_CLOSE };
static int after; // what waits for the picture to be saved
static vui_window *ask_win;

static void opened(const char *file, void *ctx) { (void)ctx, open_file(file); }

static const char *folder(void) // the picture's
{
    static char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash == NULL)
        return ".";
    slash[slash == dir] = '\0';
    return dir;
}

static void go_on(int what)
{
    after = DO_NOTHING;
    if (what == DO_NEW && !set_picture(NULL, NEW_W, NEW_H))
        vui_message_box(_("New"), _("That picture is too big."));
    else if (what == DO_OPEN)
        vui_file_dialog(_("Open"), false, folder(), ".png .jpg .jpeg .bmp .gif", opened, NULL);
    else if (what == DO_CLOSE)
        vui_quit(main_win);
}

static bool write_to(const char *file, bool jpg)
{
    if (!write_picture(file, jpg))
    {
        after = DO_NOTHING;
        vui_message_box(jpg ? _("Export as JPG") : _("Save"), _("Cannot write that file."));
        return false;
    }
    if (jpg)
        return true; // a copy: the picture is still to be saved
    if (file != path)
        snprintf(path, sizeof(path), "%s", file);
    keeps = true, unsaved = false;
    retitle();
    go_on(after);
    return true;
}

static char chosen_file[PATH_MAX];
static bool chosen_jpg;
static void replace_it(void *ctx) { (void)ctx, write_to(chosen_file, chosen_jpg); }

static void name_chosen(const char *file, void *jpg)
{
    chosen_jpg = jpg != NULL;
    bool named = chosen_jpg ? ends_in(file, ".jpg") || ends_in(file, ".jpeg") : ends_in(file, ".png");
    snprintf(chosen_file, sizeof(chosen_file), "%s%s", file, named ? "" : chosen_jpg ? ".jpg" : ".png");
    if (!named && access(chosen_file, F_OK) == 0) // the dialog asked about the name without its end
        vui_confirm(_("Save As"), _("That file exists. Replace it?"), _("Replace"), replace_it, NULL);
    else
        write_to(chosen_file, chosen_jpg);
}

static void ask_name(bool jpg)
{
    char name[300];
    const char *slash = strrchr(path, '/'), *base = path[0] ? slash ? slash + 1 : path : _("Untitled"), *dot = path[0] ? strrchr(base, '.') : NULL;
    snprintf(name, sizeof(name), "%.*s%s", dot && dot > base ? (int)(dot - base) : (int)strlen(base), base, jpg ? ".jpg" : ".png");
    vui_window *dialog = vui_file_dialog(jpg ? _("Export as JPG") : _("Save As"), true, folder(), jpg ? ".jpg .jpeg" : ".png", name_chosen, jpg ? &chosen_jpg : NULL);
    if (dialog)
        vui_file_dialog_name(dialog, name);
}

static void save(void)
{
    if (path[0] && keeps)
        write_to(path, false);
    else
        ask_name(false);
}

static void on_ask(vui_widget *w, void *what) // Save, Don't save or Cancel
{
    (void)w;
    vui_quit(ask_win);
    ask_win = NULL;
    if (what == &unsaved)
        save();
    else if (what == &after)
        go_on(after);
    else
        after = DO_NOTHING;
}

static void on_ask_closed(vui_window *w, void *ctx) { (void)w, on_ask(NULL, ctx); }

static void leave(int what) // the picture, for another one or none: asks first if it is not saved
{
    after = what;
    if (!unsaved)
    {
        go_on(what);
        return;
    }
    char text[320];
    const char *slash = strrchr(path, '/');
    snprintf(text, sizeof(text), _("Save changes to %s?"), path[0] ? slash ? slash + 1 : path : _("Untitled"));
    ask_win = vui_window_new(_("Unsaved changes"), 0, 0);
    if (ask_win == NULL)
        return;
    vui_label(vui_root(ask_win), text);
    vui_widget *row = vui_hbox(vui_root(ask_win));
    vui_button(row, _("Don't save"), on_ask, &after);
    vui_button(row, _("Cancel"), on_ask, NULL);
    vui_widget *button = vui_button(row, _("Save"), on_ask, &unsaved);
    vui_button_set_default(button);
    vui_focus(button);
    vui_on_close(ask_win, on_ask_closed, NULL);
}

static void on_file(int item, void *ctx)
{
    (void)ctx;
    if (painting || ask_win)
        return;
    after = DO_NOTHING; // a Save As that was cancelled may have left something
    switch (item)
    {
    case 0: leave(DO_NEW); break;
    case 1: leave(DO_OPEN); break;
    case 2: save(); break;
    case 3: ask_name(false); break;
    case 4: ask_name(true); break;
    }
}

static void on_close(vui_window *w, void *ctx) // the close box, Escape, or wm closing every window for a log out
{
    (void)w, (void)ctx;
    if (ask_win)
        return;
    painting = false;
    leave(DO_CLOSE);
}

static void on_edit(int item, void *ctx)
{
    (void)ctx;
    switch (item)
    {
    case 0: on_undo(NULL, NULL); break;
    case 1: on_redo(NULL, NULL); break;
    case 2: paste(); break;
    case 3: on_clear(NULL, NULL); break;
    }
}

static void on_tool(vui_widget *w, void *ctx) { (void)ctx, tool = vui_choice_selected(w); }
static void on_size(vui_widget *w, void *ctx) { (void)ctx, size = vui_choice_selected(w); }

// ---- the colours: a row of squares, the last one a colour mixed from red, green and blue ----
#define CELL 24

static void on_mix(vui_widget *slider, void *shift)
{
    int k = (int)(long)shift;
    mixed = (mixed & ~(255u << k)) | (uint32_t)vui_slider_value(slider) << k;
    vui_invalidate(palette);
}

static void open_mixer(void)
{
    vui_window *pop = vui_popup_under(palette);
    if (pop == NULL)
        return;
    static const char *const names[] = { N_("Red"), N_("Green"), N_("Blue") };
    for (int i = 0; i < 3; i++)
    {
        vui_label(vui_root(pop), _(names[i]));
        vui_slider(vui_root(pop), 0, 255, mixed >> (16 - 8 * i) & 255, on_mix, (void *)(long)(16 - 8 * i));
    }
}

static void choose(int i)
{
    chosen = i;
    vui_say(i < COLOURS ? _(colours[i].name) : _("Mixed colour"), 1000);
    vui_invalidate(palette);
}

static void palette_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    *pw = (COLOURS + 1) * CELL;
    *ph = CELL;
}

static void palette_draw(vui_widget *w)
{
    for (int i = 0; i <= COLOURS; i++)
    {
        int x = w->x + i * CELL;
        if (i == chosen)
            vui_fill_round(w->win, x, w->y, CELL, CELL, 6, vui_has_focus(w) ? vui_theme.accent : vui_theme.fg);
        vui_fill_round(w->win, x + 2, w->y + 2, CELL - 4, CELL - 4, 5, vui_theme.border); // seen beside any colour
        vui_fill_round(w->win, x + 3, w->y + 3, CELL - 6, CELL - 6, 4, i < COLOURS ? colours[i].rgb : mixed);
    }
    uint32_t light = (mixed >> 16 & 255) * 3 + (mixed >> 8 & 255) * 6 + (mixed & 255); // of 2550
    vui_icon(w->win, "plus", w->x + COLOURS * CELL + 6, w->y + 6, 12, light > 1275 ? 0x000000 : 0xFFFFFF);
}

static int palette_event(vui_widget *w, const struct vui_event *e)
{
    if (e->type == VUI_POINTER_DOWN && e->button == 0 && e->x >= w->x && e->x < w->x + (COLOURS + 1) * CELL)
    {
        choose((e->x - w->x) / CELL);
        if (chosen == COLOURS)
            open_mixer();
        return 1;
    }
    if (e->type != VUI_KEY)
        return 0;
    if (e->key == VUI_KEY_LEFT && chosen > 0)
        choose(chosen - 1);
    else if (e->key == VUI_KEY_RIGHT && chosen < COLOURS)
        choose(chosen + 1);
    else if ((e->key == VUI_KEY_ENTER || e->key == VUI_KEY_SPACE) && chosen == COLOURS)
        open_mixer();
    else
        return 0;
    return 1;
}

static const struct vui_ops palette_ops = { palette_measure, NULL, palette_draw, palette_event, NULL };

// keys the widgets did not use
static void on_key(vui_window *win, const struct vui_event *e, void *ctx)
{
    (void)ctx;
    int ch = e->ch >= 'A' && e->ch <= 'Z' ? e->ch + 32 : e->ch;
    bool ctrl = e->mods & VUI_CTRL, shift = e->mods & VUI_SHIFT;
    if (e->key == VUI_KEY_ESC || (ctrl && (ch == 'w' || ch == 'q')))
        on_close(win, NULL);
    else if (ctrl && (ch == 'y' || (ch == 'z' && shift)))
        on_redo(NULL, NULL);
    else if (ctrl && ch == 'z')
        on_undo(NULL, NULL);
    else if (ctrl && ch == 'v')
        paste();
    else if (ctrl && ch == 'n')
        on_file(0, NULL);
    else if (ctrl && ch == 'o')
        on_file(1, NULL);
    else if (ctrl && ch == 's')
        on_file(shift ? 3 : 2, NULL);
    else if (e->key == VUI_KEY_LEFT || e->key == VUI_KEY_RIGHT)
        scroll_to(off_x + (e->key == VUI_KEY_LEFT ? -48 : 48), off_y);
    else if (e->key == VUI_KEY_UP || e->key == VUI_KEY_DOWN)
        scroll_to(off_x, off_y + (e->key == VUI_KEY_UP ? -48 : 48));
    else if (e->key >= 2 && e->key <= 6) // the keys 1-5
        choose(e->key - 2);
}

// ---- paint --selftest ----
static uint32_t at(int x, int y)
{
    int w, h;
    return vui_canvas_pixels(canvas, &w, &h)[y * w + x];
}

static void pointer(int x, int y, int buttons) // on the canvas, as wm sends it
{
    struct wm_event e = { .type = WM_POINTER, .a = canvas->x + x, .b = canvas->y + y, .c = buttons };
    vui_handle_event(main_win, &e);
}

static void stroke(int x0, int y0, int x1, int y1)
{
    pointer(x0, y0, 0), pointer(x0, y0, 1), pointer(x1, y1, 1), pointer(x1, y1, 0);
}

static void ctrl(int key, char ch)
{
    struct wm_event mod = { .type = WM_KEY, .a = 29, .b = 1, .c = 1 }, e = { .type = WM_KEY, .a = key, .b = 1, .c = 1, .text = { ch } };
    vui_handle_event(main_win, &mod), vui_handle_event(main_win, &e);
    mod.b = e.b = 0;
    vui_handle_event(main_win, &e), vui_handle_event(main_win, &mod);
}

#define CHECK(cond) do { if (!(cond)) printf("paint-selftest: line %d: %s\n", __LINE__, #cond), bad++; } while (0)
static int selftest(void)
{
    int bad = 0, gaps = 0;
    vui_update(main_win);
    tool = PENCIL, size = 0;
    stroke(10, 10, 200, 60); // one far move: no gaps
    for (int x = 10; x <= 200; x++)
    {
        int y = 10 + (x - 10) * 50 / 190;
        gaps += at(x, y) != 0 && at(x, y + 1) != 0;
    }
    CHECK(gaps == 0 && at(10, 12) == 0xFFFFFF);
    ctrl(44, 'z');
    CHECK(at(10, 10) == 0xFFFFFF && nundo == 0 && nredo == 1);
    ctrl(21, 'y');
    CHECK(at(10, 10) == 0 && nundo == 1 && nredo == 0);
    pointer(100, 100, 2), pointer(100, 100, 0); // the right button leaves the picture
    CHECK(at(10, 10) == 0 && nundo == 1);
    on_clear(NULL, NULL);
    CHECK(at(10, 10) == 0xFFFFFF);
    ctrl(44, 'z');
    CHECK(at(10, 10) == 0);
    stroke(300, 10, 300, 10); // something new: nothing to make again
    CHECK(nredo == 0);

    tool = MARKER, chosen = 1;
    pointer(50, 150, 0), pointer(50, 150, 1), pointer(150, 150, 1), pointer(50, 150, 1), pointer(50, 150, 0); // there and back
    uint32_t once = at(100, 150);
    CHECK(once == mix(0xFFFFFF, colours[1].rgb, 100));
    stroke(50, 150, 150, 150);
    CHECK(at(100, 150) == mix(once, colours[1].rgb, 100)); // a second stroke is over the first
    tool = ERASER, size = 2;
    stroke(50, 150, 150, 150);
    CHECK(at(100, 150) == 0xFFFFFF);
    tool = BRUSH;
    pointer(5, 5, 0), pointer(5, 5, 1), pointer(-30, -30, 1), pointer(510, 350, 1), pointer(510, 350, 0); // out of the canvas and across it
    CHECK(at(240, 160) == colours[1].rgb);

    struct wm_event e = { .type = WM_POINTER, .a = palette->x + 3 * CELL + 5, .b = palette->y + 5, .c = 1 };
    vui_handle_event(main_win, &e);
    e.c = 0;
    vui_handle_event(main_win, &e);
    CHECK(chosen == 3);
    for (int i = 0; i < STEPS + 5; i++)
        stroke(20 + i, 200, 20 + i, 200);
    CHECK(nundo == STEPS);
    pointer(400, 200, 1);
    ctrl(44, 'z'); // not in the middle of a stroke
    CHECK(nundo == STEPS && nredo == 0);
    pointer(400, 200, 0);
    for (int i = 0; i < STEPS + 5; i++)
        ctrl(44, 'z');
    CHECK(nundo == 0 && nredo == STEPS);
    CHECK(vui_cut_off(vui_root(main_win)) == 0 && vui_update(main_win) == 0);

    // scrolled: a stroke lands under the pointer, and the end is the end
    CHECK(view->h < NEW_H && off_y == 0);
    e = (struct wm_event){ .type = WM_SCROLL, .a = -2, .b = view->x + 50, .c = view->y + 50 };
    vui_handle_event(main_win, &e);
    CHECK(off_y == 96);
    tool = PENCIL, chosen = 0, size = 0;
    stroke(30, 300, 30, 300);
    CHECK(at(30, 300) == 0);
    scroll_to(0, 99999);
    CHECK(off_y == NEW_H - view->h);
    int thumb_at, thumb_length;
    thumb(1, &thumb_at, &thumb_length);
    struct vui_event drag = { .type = VUI_POINTER_DOWN, .x = view->x + view->w + 3, .y = view->y + thumb_at + 5 };
    sheet_event(sheet, &drag);
    drag.type = VUI_POINTER_MOVE, drag.y = 0;
    sheet_event(sheet, &drag);
    drag.type = VUI_POINTER_UP;
    sheet_event(sheet, &drag);
    CHECK(off_y == 0 && dragged == 0);

    // saved and opened again: the same pixels; a name without its end gets it, and nothing else stays in the folder
    char dir[] = "/tmp/paint-XXXXXX", file[80], other[80];
    CHECK(mkdtemp(dir) != NULL);
    tool = MARKER, chosen = 1, size = 1;
    stroke(60, 60, 300, 90);
    int w, h, tw, th;
    size_t bytes = (size_t)NEW_W * NEW_H * 4;
    uint32_t *drawn = malloc(bytes);
    memcpy(drawn, vui_canvas_pixels(canvas, &w, &h), bytes);
    CHECK(unsaved);
    snprintf(file, sizeof(file), "%s/one", dir);
    name_chosen(file, NULL);
    snprintf(file, sizeof(file), "%s/one.png", dir);
    CHECK(!unsaved && strcmp(path, file) == 0 && access(file, F_OK) == 0);
    chmod(file, 0600);
    on_clear(NULL, NULL);
    CHECK(unsaved);
    CHECK(open_file(file) && !unsaved && keeps && nundo == 0 && memcmp(vui_canvas_pixels(canvas, &w, &h), drawn, bytes) == 0);
    vui_update(main_win);
    stroke(10, 10, 10, 10);
    save();
    struct stat st;
    CHECK(!unsaved && stat(file, &st) == 0 && (st.st_mode & 0777) == 0600);
    // exported: about the same, still to be saved, and Save on what was opened from it asks for a PNG's name
    stroke(10, 10, 12, 10);
    snprintf(other, sizeof(other), "%s/two.jpg", dir);
    name_chosen(other, &chosen_jpg);
    CHECK(unsaved && strcmp(path, file) == 0);
    uint32_t *jpg = vui_thumbnail(other, 0, &tw, &th);
    CHECK(jpg && tw == NEW_W && th == NEW_H && (jpg[180 + 75 * tw] >> 16 & 255) > 220 && (jpg[180 + 75 * tw] >> 8 & 255) < 200 && (jpg[700 + 500 * tw] & 255) > 250);
    CHECK(open_file(other) && !keeps);
    // the unsaved question: Cancel keeps the picture, Don't save goes on, Save writes first
    CHECK(open_file(file) && vui_update(main_win) == 0);
    stroke(20, 20, 20, 20);
    on_file(0, NULL);
    CHECK(ask_win && unsaved);
    on_ask(NULL, NULL);
    CHECK(ask_win == NULL && unsaved && path[0] && after == DO_NOTHING);
    on_file(0, NULL), on_ask(NULL, &unsaved);
    CHECK(!unsaved && path[0] == '\0' && at(20, 20) == 0xFFFFFF);
    CHECK(open_file(file) && at(20, 20) != 0xFFFFFF && vui_update(main_win) == 0);
    stroke(40, 20, 40, 20);
    on_file(0, NULL), on_ask(NULL, &after);
    CHECK(!unsaved && path[0] == '\0');
    CHECK(!write_picture("/tmp/no such folder/a.png", false) && !write_picture(dir, false));
    // see-through parts are white here, so saving over the file would lose them
    uint32_t clear[4] = { 0, 0xFF102030, 0x80000000, 0xFFFFFFFF };
    CHECK(set_picture(clear, 2, 2) && !keeps && at(0, 0) == 0xFFFFFF && at(1, 0) == 0x102030 && (at(0, 1) & 255) == 127);
    CHECK(vui_update(main_win) == 0);
    unlink(file), unlink(other);
    CHECK(rmdir(dir) == 0); // nothing was left behind
    free(drawn), free(jpg);
    printf(bad ? "paint-selftest: %d bad\n" : "paint-selftest: ok\n", bad);
    return bad != 0;
}

int main(int argc, char **argv)
{
    vui_window *win = main_win = vui_window_new(_("Paint"), 0, 0);
    if (win == NULL)
    {
        fprintf(stderr, "paint: run me from wm\n");
        return 1;
    }
    static const char *const tool_names[] = { N_("Pencil"), N_("Brush"), N_("Marker"), N_("Eraser") }, *const sizes[] = { N_("Small"), N_("Medium"), N_("Large") };
    static const char *const file_items[] = { N_("New") "\tCtrl N", N_("Open…") "\tCtrl O", "-" N_("Save") "\tCtrl S", N_("Save As…") "\tCtrl Shift S", N_("Export as JPG…") };
    static const char *const edit_items[] = { N_("Undo") "\tCtrl Z", N_("Redo") "\tCtrl Y", "-" N_("Paste") "\tCtrl V", N_("Clear") };
    vui_widget *bar = vui_toolbar(win);
    vui_box_set(vui_root(win), 0, 0);
    vui_widget *menus = vui_menubar(vui_root(win)), *body = vui_vbox(vui_root(win));
    vui_menubar_add(menus, N_("File"), file_items, 5, on_file, NULL);
    vui_menubar_add(menus, N_("Edit"), edit_items, 4, on_edit, NULL);
    vui_expand(body);
    vui_name(vui_choice(bar, tool_names, 4, tool, on_tool, NULL), _("Tool"));
    vui_name(vui_choice(bar, sizes, 3, size, on_size, NULL), _("Size"));
    vui_toolbar_title(bar);
    undo_button = vui_tool(bar, _("Undo"), "undo", on_undo, NULL);
    redo_button = vui_tool(bar, _("Redo"), "redo", on_redo, NULL);
    vui_tool(bar, _("Clear"), "trash", on_clear, NULL);
    palette = calloc(1, sizeof(vui_widget));
    vui_widget_init(palette, vui_hbox(body), &palette_ops); // in a row of its own: the mixer opens under that
    palette->flags |= VUI_FOCUSABLE;
    vui_name(palette, _("Colour"));
    sheet = calloc(1, sizeof(vui_widget)), view = calloc(1, sizeof(vui_widget));
    vui_widget_init(sheet, body, &sheet_ops);
    vui_expand(sheet);
    vui_widget_init(view, sheet, &view_ops);
    view->flags |= VUI_CLIP;
    if (!set_picture(NULL, NEW_W, NEW_H))
        return 1;
    vui_on_key(win, on_key, NULL);
    vui_on_close(win, on_close, NULL);
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
        return selftest();
    if (argc > 1)
    {
        vui_update(win); // the window is there while a big picture is read
        open_file(argv[1]);
    }
    return vui_run(win) < 0;
}
