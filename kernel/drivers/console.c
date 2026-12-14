#include "drivers/console.h"
#include "core/kprintf.h"
#include "lib/flanterm/flanterm.h"
#include "lib/flanterm/flanterm_backends/fb.h"

static struct flanterm_context *ft;
static struct limine_framebuffer screen_copy; // limine's is in memory pmm_reclaim frees
static struct limine_framebuffer *screen;
static int pauses;  // fb0 opens: while any, the console doesn't draw
static bool stale;  // text came while paused: redraw everything once we may again

void console_init(struct limine_framebuffer *fb)
{
    screen_copy = *fb;
    screen = &screen_copy;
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
        false                   // console_write flushes, unless a program has the screen
    );
}

struct limine_framebuffer *console_framebuffer(void)
{
    return screen;
}

void console_pause(bool pause)
{
    if (__atomic_add_fetch(&pauses, pause ? 1 : -1, __ATOMIC_SEQ_CST) == 0)
    {
        stale = true;
        kprintf(""); // console_write redraws, under kprintf's lock
    }
}

// panic: whatever has the screen (wm, or any program with /dev/fb0 open) loses it, so that the message
// is drawn: the next console_write draws the whole grid again, over the program's picture
void console_panic(void)
{
    __atomic_store_n(&pauses, 0, __ATOMIC_SEQ_CST);
    stale = true;
}

// called by kprintf, holding its lock
void console_write(const char *buf, size_t len)
{
    if (ft == NULL)
        return;

    // flanterm keeps the text in its grid and draws it at flanterm_flush
    for (size_t i = 0; i < len; i++)
    {
        if (buf[i] == '\n')
            flanterm_write(ft, "\r\n", 2);
        else
            flanterm_write(ft, &buf[i], 1);
    }

    if (__atomic_load_n(&pauses, __ATOMIC_SEQ_CST) > 0)
    {
        stale = true;
        return;
    }
    if (stale)
    {
        stale = false;
        flanterm_full_refresh(ft); // the grid as it was before the pause; the flush adds what came since
    }
    flanterm_flush(ft);
    screen_changed(0, screen->height); // shortcut: flanterm doesn't say which rows it drew
}
