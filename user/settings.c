// Settings (M28f): the screen's resolution (virtio-gpu; wm asks the kernel) and the keyboard layout.
// shortcut: no volume yet: /dev/dsp has no mixer until the sound server (M32a).
#include <stdio.h>
#include <stdlib.h>
#include <velos/vui.h>
#include <velos/wm.h>

static void on_mode(vui_widget *w, void *mode)
{
    (void)w;
    wm_resolution(mode);
}

static void on_layout(vui_widget *w, void *name)
{
    (void)w;
    wm_layout(name);
}

int main(void)
{
    static const char *const modes[] = { "800x600", "1024x768", "1280x720", "1280x800", "1920x1080" };
    static const char *const layouts[] = { "us", "cz" };
    unsigned bw = 0, bh = 0, w = 0, h = 0;
    FILE *f = fopen("/dev/fbmode", "r");
    if (f)
        fscanf(f, "%ux%u %ux%u", &w, &h, &bw, &bh), fclose(f);
    vui_window *win = vui_window_new("Settings", 0, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    char text[64];
    snprintf(text, sizeof(text), "Screen: %ux%u (the boot mode is the largest)", w, h);
    vui_label(root, text);
    vui_widget *row = vui_hbox(root);
    for (int i = 0; i < 5; i++)
    {
        unsigned mw, mh;
        if (sscanf(modes[i], "%ux%u", &mw, &mh) == 2 && mw <= bw && mh <= bh)
            vui_button(row, modes[i], on_mode, (void *)modes[i]);
    }
    vui_label(root, "Keyboard layout:");
    row = vui_hbox(root);
    for (int i = 0; i < 2; i++)
        vui_button(row, layouts[i], on_layout, (void *)layouts[i]);
    return vui_run(win);
}
