#include "drivers/console.h"
#include "core/kprintf.h"
#include "fs/procfs.h"
#include "lib/flanterm/flanterm.h"
#include "lib/flanterm/flanterm_backends/fb.h"

static struct flanterm_context *ft;
static struct limine_framebuffer screen_copy; // limine's is in memory pmm_reclaim frees
static struct limine_framebuffer *screen;
static int pauses;  // fb0 opens: while any, the console doesn't draw
static bool stale;  // text came while paused: redraw everything once we may again
static bool logo;   // the boot's: the text stays in the grid until console_details or a program draws

// ---- the boot logo: VEL in three simple letters, without floating point (the kernel has none) ----

static bool in_logo(int x, int y, int h) // h: the letters' height; x and y from their top left
{
    int thick = h / 6, gap = h * 2 / 5;
    if (x < 0 || y < 0 || y >= h)
        return false;
    int arm = y * (h - thick) / (2 * h); // V: how far in its arms are
    if (x < h)
        return (x >= arm && x < arm + thick) || (h - 1 - x >= arm && h - 1 - x < arm + thick);
    x -= h + gap; // E: three bars
    if (x < h * 2 / 3)
        return x >= 0 && (y < thick || (y >= (h - thick) / 2 && y < (h + thick) / 2) || y >= h - thick);
    x -= h * 2 / 3 + gap; // L
    return x >= 0 && x < h * 2 / 3 && (x < thick || y >= h - thick);
}

static uint32_t logo_pixel(int part) // of 16 from the desktop's colour (theme.h: DESKTOP) to the text's
{
    static const uint8_t from[] = { 0x2B, 0x30, 0x38 }, to[] = { 0xE6, 0xE9, 0xEE };
    uint32_t c[3];
    for (int i = 0; i < 3; i++)
        c[i] = (uint32_t)(from[i] + (to[i] - from[i]) * part / 16);
    return c[0] << screen->red_mask_shift | c[1] << screen->green_mask_shift | c[2] << screen->blue_mask_shift;
}

static void draw_logo(void)
{
    int h = (int)screen->height / 10, w = h + 2 * (h * 2 / 3) + 2 * (h * 2 / 5);
    int left = ((int)screen->width - w) / 2, top = ((int)screen->height - h) / 2;
    for (int y = 0; y < (int)screen->height; y++)
    {
        uint32_t *row = (uint32_t *)((uint8_t *)screen->address + (uint64_t)y * screen->pitch);
        for (int x = 0; x < (int)screen->width; x++)
        {
            int part = 0;
            if (y >= top && y < top + h && x >= left && x < left + w)
                for (int k = 0; k < 16; k++) // smooth edges
                    part += in_logo((x - left) * 4 + k % 4, (y - top) * 4 + k / 4, h * 4);
            row[x] = logo_pixel(part);
        }
    }
    screen_changed(0, screen->height);
}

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
    // the text is what a test or the text login is started for
    if (ft != NULL && fb->bpp == 32 && !cmdline_has("text") && !cmdline_has("test") && !cmdline_has("testlate") && !cmdline_has("selfhost"))
    {
        logo = stale = true;
        draw_logo();
    }
}

bool console_details(void)
{
    if (!__atomic_exchange_n(&logo, false, __ATOMIC_SEQ_CST))
        return false;
    kprintf(""); // console_write redraws, under kprintf's lock
    return true;
}

void console_drawn(void)
{
    __atomic_store_n(&logo, false, __ATOMIC_SEQ_CST);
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
    console_drawn();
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

    if (__atomic_load_n(&pauses, __ATOMIC_SEQ_CST) > 0 || __atomic_load_n(&logo, __ATOMIC_SEQ_CST))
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
