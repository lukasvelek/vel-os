// A window to draw in, for wm, built on libvui (user/vui): the left button draws on the canvas with the tool, size and
// colour chosen above it. Ctrl+Z takes the last change back and Ctrl+Y (or Ctrl+Shift+Z) makes it again, keys 1-5 pick a
// colour, Ctrl+V pastes an image from the clipboard (M32b), Escape or the close box quits. paint --selftest: make test.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <velos/theme.h>
#include <velos/vui.h>
#include <velos/wm.h>

#define W 480
#define H 320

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
static vui_widget *canvas, *palette;

// ---- undo ----
// shortcut: whole pictures, 0.6 MB each; the changed part alone, or a limit in bytes, when the canvas can be bigger
#define STEPS 20
static uint32_t *undo[STEPS], *redo[STEPS];
static int nundo, nredo;

static uint32_t *copy_of_canvas(void)
{
    int w, h;
    const uint32_t *px = vui_canvas_pixels(canvas, &w, &h);
    uint32_t *copy = malloc((size_t)w * h * 4);
    return copy ? memcpy(copy, px, (size_t)w * h * 4) : NULL;
}

static bool painting;
static bool begin_change(void) // keeps the picture as it is; false: there is no memory for it, or a stroke is being drawn
{
    uint32_t *copy = painting ? NULL : copy_of_canvas();
    if (copy == NULL)
        return false;
    while (nredo > 0)
        free(redo[--nredo]);
    if (nundo == STEPS)
    {
        free(undo[0]);
        memmove(undo, undo + 1, --nundo * sizeof(undo[0]));
    }
    undo[nundo++] = copy;
    return true;
}

static void step(uint32_t **from, int *nfrom, uint32_t **to, int *nto) // the last picture of from, and this one goes to to
{
    uint32_t *copy = painting || *nfrom == 0 ? NULL : copy_of_canvas();
    if (copy == NULL)
        return;
    int w, h;
    uint32_t *px = vui_canvas_pixels(canvas, &w, &h);
    to[(*nto)++] = copy;
    memcpy(px, from[--*nfrom], (size_t)w * h * 4);
    free(from[*nfrom]);
    vui_canvas_invalidate(canvas, 0, 0, w, h);
}

static void on_undo(vui_widget *w, void *ctx) { (void)w, (void)ctx, step(undo, &nundo, redo, &nredo); }
static void on_redo(vui_widget *w, void *ctx) { (void)w, (void)ctx, step(redo, &nredo, undo, &nundo); }

static void on_clear(vui_widget *button, void *ctx)
{
    (void)button, (void)ctx;
    int w, h;
    uint32_t *px = vui_canvas_pixels(canvas, &w, &h);
    if (!begin_change())
        return;
    for (int i = 0; i < w * h; i++)
        px[i] = 0xFFFFFF;
    vui_canvas_invalidate(canvas, 0, 0, w, h);
}

// ---- drawing ----
static uint8_t covered[W * H]; // how much of each pixel this stroke covers: where it crosses itself a marker gets no darker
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
    const uint32_t *before = undo[nundo - 1];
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
            int i = py * w + qx;
            if (cover <= covered[i])
                continue;
            covered[i] = (uint8_t)cover;
            px[i] = mix(before[i], colour, cover * tools[tool].strength / 255);
        }
    vui_canvas_invalidate(canvas, x0, y0, x1 - x0 + 1, y1 - y0 + 1);
    last_x = x, last_y = y;
}

static void on_canvas(vui_widget *w, const struct vui_event *e, void *ctx)
{
    (void)w, (void)ctx;
    if (e->type == VUI_POINTER_DOWN && e->button == 0 && begin_change())
    {
        painting = true;
        memset(covered, 0, sizeof(covered));
        last_x = e->x, last_y = e->y;
        draw_to(e->x, e->y);
    }
    else if (e->type == VUI_POINTER_MOVE && painting)
        draw_to(e->x, e->y);
    else if (e->type == VUI_POINTER_UP && e->button == 0)
        painting = false;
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
    if (e->key == VUI_KEY_ESC)
        vui_quit(win);
    else if ((e->mods & VUI_CTRL) && (ch == 'y' || (ch == 'z' && (e->mods & VUI_SHIFT))))
        on_redo(NULL, NULL);
    else if ((e->mods & VUI_CTRL) && ch == 'z')
        on_undo(NULL, NULL);
    else if ((e->mods & VUI_CTRL) && ch == 'v') // paste the clipboard's image at the top left
    {
        int iw, ih, w, h;
        uint32_t *img = vui_clipboard_get_image(&iw, &ih);
        uint32_t *px = vui_canvas_pixels(canvas, &w, &h);
        if (img && begin_change())
            for (int y = 0; y < ih && y < h; y++)
                for (int x = 0; x < iw && x < w; x++)
                    px[y * w + x] = img[y * iw + x];
        free(img);
        vui_canvas_invalidate(canvas, 0, 0, w, h);
    }
    else if (e->key >= 2 && e->key <= 6) // the keys 1-5
        choose(e->key - 2);
}

// ---- paint --selftest ----
static uint32_t at(int x, int y)
{
    int w, h;
    return vui_canvas_pixels(canvas, &w, &h)[y * W + x];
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
    pointer(5, 5, 0), pointer(5, 5, 1), pointer(-30, -30, 1), pointer(W + 30, H + 30, 1), pointer(W + 30, H + 30, 0); // out of the canvas and across it
    CHECK(at(W / 2, H / 2) == colours[1].rgb);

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
    vui_widget *bar = vui_hbox(vui_root(win));
    vui_name(vui_choice(bar, tool_names, 4, tool, on_tool, NULL), _("Tool"));
    vui_name(vui_choice(bar, sizes, 3, size, on_size, NULL), _("Size"));
    vui_button(bar, _("Undo"), on_undo, NULL);
    vui_button(bar, _("Redo"), on_redo, NULL);
    vui_button(bar, _("Clear"), on_clear, NULL);
    palette = calloc(1, sizeof(vui_widget));
    vui_widget_init(palette, vui_hbox(vui_root(win)), &palette_ops); // in a row of its own: the mixer opens under that
    palette->flags |= VUI_FOCUSABLE;
    vui_name(palette, _("Colour"));
    canvas = vui_canvas(vui_root(win), W, H, on_canvas, NULL);
    vui_focus(canvas);
    vui_on_key(win, on_key, NULL);
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
        return selftest();
    return vui_run(win) < 0;
}
