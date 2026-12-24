// A window to draw in, for wm, built on libvui (user/vui): the left button paints on the canvas,
// the right one or the Clear button clears it, keys 1-5 pick a colour, Ctrl+V pastes an image from the
// clipboard (M32b), Escape or the close box quits.
#include <stdio.h>
#include <stdlib.h>
#include <velos/vui.h>

#define W 320
#define H 240

static const uint32_t colours[] = { 0x000000, 0xD02020, 0x20A020, 0x2040D0, 0xE0A000 };
static uint32_t colour = 0x000000;
static bool painting;
static vui_widget *canvas_widget;

static void clear(vui_widget *canvas)
{
    int w, h;
    uint32_t *px = vui_canvas_pixels(canvas, &w, &h);
    for (int i = 0; i < w * h; i++)
        px[i] = 0xFFFFFF;
    vui_canvas_invalidate(canvas, 0, 0, w, h);
}

static void on_canvas(vui_widget *canvas, const struct vui_event *e, void *ctx)
{
    (void)ctx;
    if (e->type == VUI_POINTER_DOWN && e->button == 1)
        clear(canvas);
    else if (e->type == VUI_POINTER_DOWN && e->button == 0)
        painting = true;
    else if (e->type == VUI_POINTER_UP && e->button == 0)
        painting = false;
    if (!painting || (e->type != VUI_POINTER_DOWN && e->type != VUI_POINTER_MOVE))
        return;
    int w, h;
    uint32_t *px = vui_canvas_pixels(canvas, &w, &h);
    for (int y = e->y - 2; y <= e->y + 2; y++)
        for (int x = e->x - 2; x <= e->x + 2; x++)
            if (x >= 0 && x < w && y >= 0 && y < h)
                px[y * w + x] = colour;
    vui_canvas_invalidate(canvas, e->x - 2, e->y - 2, 5, 5);
}

static void on_clear(vui_widget *button, void *canvas)
{
    (void)button;
    clear(canvas);
}

// keys the widgets did not use
static void on_key(vui_window *win, const struct vui_event *e, void *ctx)
{
    (void)ctx;
    if (e->key == VUI_KEY_ESC)
        vui_quit(win);
    else if ((e->mods & VUI_CTRL) && e->ch == 'v') // paste the clipboard's image at the top left
    {
        int iw, ih, w, h;
        uint32_t *img = vui_clipboard_get_image(&iw, &ih);
        uint32_t *px = vui_canvas_pixels(canvas_widget, &w, &h);
        for (int y = 0; img && y < ih && y < h; y++)
            for (int x = 0; x < iw && x < w; x++)
                px[y * w + x] = img[y * iw + x];
        free(img);
        vui_canvas_invalidate(canvas_widget, 0, 0, w, h);
    }
    else if (e->key >= 2 && e->key <= 6) // the keys 1-5
        colour = colours[e->key - 2];
}

int main(void)
{
    vui_window *win = vui_window_new(_("Paint"), 0, 0);
    if (win == NULL)
    {
        fprintf(stderr, "paint: run me from wm\n");
        return 1;
    }
    vui_widget *canvas = canvas_widget = vui_canvas(vui_root(win), W, H, on_canvas, NULL);
    vui_button(vui_root(win), _("Clear"), on_clear, canvas);
    vui_on_key(win, on_key, NULL);
    return vui_run(win) < 0;
}
