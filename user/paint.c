// A window to draw in, for wm: the left button paints, the right one clears, keys 1-5 pick a
// colour, Escape or the close box quits.
#include <stdio.h>
#include <unistd.h>
#include "wm.h"

#define W 320
#define H 240

static const uint32_t colours[] = { 0x000000, 0xD02020, 0x20A020, 0x2040D0, 0xE0A000 };

int main(void)
{
    size_t size;
    uint32_t *px = wm_pixels(&size);
    if (px == NULL || size < W * H * 4)
    {
        fprintf(stderr, "paint: run me from wm\n");
        return 1;
    }
    for (int i = 0; i < W * H; i++)
        px[i] = 0xFFFFFF;
    wm_present(W, H);

    uint32_t colour = colours[0];
    for (;;)
    {
        struct wm_event e;
        int changed = 0;
        while (wm_event(&e))
        {
            if (e.type == WM_CLOSE || (e.type == WM_KEY && e.a == 1 && e.b)) // 1: Escape
                return 0;
            if (e.type == WM_KEY && e.b && e.a >= 2 && e.a <= 6)             // 2-6: keys 1-5
                colour = colours[e.a - 2];
            if (e.type == WM_POINTER && (e.c & 2))
            {
                for (int i = 0; i < W * H; i++)
                    px[i] = 0xFFFFFF;
                changed = 1;
            }
            if (e.type == WM_POINTER && (e.c & 1))
            {
                for (int y = e.b - 2; y <= e.b + 2; y++)
                    for (int x = e.a - 2; x <= e.a + 2; x++)
                        if (x >= 0 && x < W && y >= 0 && y < H)
                            px[y * W + x] = colour;
                changed = 1;
            }
        }
        if (changed)
            wm_present(W, H);
        usleep(10000);
    }
}
