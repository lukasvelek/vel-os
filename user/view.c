// Image viewer (M28f): view FILE shows a PNG, JPEG, BMP or GIF, scaled down to fit the window; Ctrl+C copies it.
#include <stdio.h>
#include <stdlib.h>
#include <velos/vui.h>
#include "stb_image.h"

static uint32_t *shown; // the scaled pixels on the canvas
static int shown_w, shown_h;

static void on_close_key(vui_window *win, const struct vui_event *e, void *ctx)
{
    (void)ctx;
    if ((e->mods & VUI_CTRL) && e->ch == 'c' && shown) // copy the image (M32b)
        vui_clipboard_set_image(shown, shown_w, shown_h);
    else if (e->key == VUI_KEY_ESC)
        vui_quit(win);
}

int main(int argc, char **argv)
{
    int w, h, n;
    unsigned char *img = argc > 1 ? stbi_load(argv[1], &w, &h, &n, 4) : NULL;
    vui_window *win = vui_window_new(argc > 1 ? argv[1] : "view", 0, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    if (img == NULL)
    {
        vui_label(root, argc > 1 ? "Not an image this viewer can read." : "Usage: view FILE");
        vui_on_key(win, on_close_key, NULL);
        return vui_run(win);
    }
    // shortcut: nearest-neighbour scaling to at most 640x480, no zoom or pan
    int cw = w, ch = h;
    while (cw > 640 || ch > 480)
        cw = cw * 7 / 8 + 1, ch = ch * 7 / 8 + 1;
    vui_widget *canvas = vui_canvas(root, cw, ch, NULL, NULL);
    int pw, ph;
    uint32_t *px = vui_canvas_pixels(canvas, &pw, &ph);
    for (int y = 0; y < ph; y++)
        for (int x = 0; x < pw; x++)
        {
            const unsigned char *p = img + 4 * ((size_t)(y * h / ph) * w + x * w / pw);
            px[y * pw + x] = p[0] << 16 | p[1] << 8 | p[2]; // (alpha is ignored)
        }
    stbi_image_free(img);
    shown = px, shown_w = pw, shown_h = ph;
    vui_on_key(win, on_close_key, NULL);
    return vui_run(win);
}
