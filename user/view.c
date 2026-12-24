// Image viewer (M28f): view FILE shows a PNG, JPEG, BMP or GIF, scaled down to fit the window; Ctrl+C copies it,
// Ctrl+P prints it (M43: view --print PRINTER FILE does that without a window).
#include <stdio.h>
#include <stdlib.h>
#include <velos/vui.h>
#include "stb_image.h"
#include "ipp.h"
#include "pdf.h"

static uint32_t *shown; // the scaled pixels on the canvas
static int shown_w, shown_h;
static unsigned char *img; // the picture as read (RGBA bytes), what printing sends
static int img_w, img_h;
static const char *img_name;

// M43: the picture, whole, as a PDF page (pdf.h) to the printer at uri (ipp.h); the job's id, or -1
static int print_image(const char *uri)
{
    uint32_t *px = malloc((size_t)img_w * img_h * 4);
    if (px == NULL)
        return -1;
    for (long i = 0; i < (long)img_w * img_h; i++)
        px[i] = (uint32_t)img[4 * i] << 16 | (uint32_t)img[4 * i + 1] << 8 | img[4 * i + 2];
    size_t n = 0;
    char *pdf = pdf_image(px, img_w, img_h, &n);
    free(px);
    int job = pdf ? ipp_print(uri, img_name, pdf, n) : -1;
    free(pdf);
    return job;
}

static void printed(const char *uri, void *ctx)
{
    (void)ctx;
    char text[80];
    int job = print_image(uri);
    if (job < 0)
        snprintf(text, sizeof(text), _("The printer did not take it."));
    else
        snprintf(text, sizeof(text), _("Sent to the printer (job %d)."), job);
    vui_message_box(_("Print"), text);
}

static void on_close_key(vui_window *win, const struct vui_event *e, void *ctx)
{
    (void)ctx;
    if ((e->mods & VUI_CTRL) && e->ch == 'c' && shown) // copy the image (M32b)
        vui_clipboard_set_image(shown, shown_w, shown_h);
    else if ((e->mods & VUI_CTRL) && e->ch == 'p' && img)
        vui_print_dialog(_("Print"), printed, NULL);
    else if (e->key == VUI_KEY_ESC)
        vui_quit(win);
}

int main(int argc, char **argv)
{
    int w = 0, h = 0, n;
    int print = argc == 4 && strcmp(argv[1], "--print") == 0;
    const char *file = print ? argv[3] : argv[1];
    img = argc > 1 ? stbi_load(file, &w, &h, &n, 4) : NULL;
    img_w = w, img_h = h;
    img_name = file && strrchr(file, '/') ? strrchr(file, '/') + 1 : file;
    if (print)
    {
        int job = img ? print_image(argv[2]) : -1;
        if (job >= 0)
            printf("view: printed job %d\n", job);
        return job < 0;
    }
    vui_window *win = vui_window_new(argc > 1 ? argv[1] : "view", 0, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    if (img == NULL)
    {
        vui_label(root, argc > 1 ? _("Not an image this viewer can read.") : "view FILE");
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
