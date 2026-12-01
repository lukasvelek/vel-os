#include "drivers/console.h"
#include "lib/flanterm/flanterm.h"
#include "lib/flanterm/flanterm_backends/fb.h"

static struct flanterm_context *ft;

void console_init(struct limine_framebuffer *fb)
{
    ft = flanterm_fb_init(
        NULL, NULL,             // no heap yet
        fb->address, fb->width, fb->height, fb->pitch,
        fb->red_mask_size, fb->red_mask_shift,
        fb->green_mask_size, fb->green_mask_shift,
        fb->blue_mask_size, fb->blue_mask_shift,
        NULL,                   // canvas
        NULL, NULL,             // ANSI colours
        NULL, NULL,             // default bg/fg
        NULL, NULL,             // default bright bg/fg
        NULL, 0, 0, 1,          // built-in font
        0, 0,                   // auto font scale
        0,                      // margin
        FLANTERM_FB_ROTATE_0,
        true                    // autoflush
    );
}

void console_write(const char *buf, size_t len)
{
    if (ft == NULL)
        return;

    for (size_t i = 0; i < len; i++)
    {
        if (buf[i] == '\n')
            flanterm_write(ft, "\r\n", 2);
        else
            flanterm_write(ft, &buf[i], 1);
    }
}