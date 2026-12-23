// Rounded corners (UI.md: a coverage mask per radius), for libvui and wm.
#pragma once
#include <stdint.h>
#include <stdlib.h>

// r x r coverages (0-255) of a corner of radius r (1 to 64), from its outer pixel: [row * r + column]
static inline const unsigned char *corner_mask(int r)
{
    static unsigned char *masks[65];
    if (masks[r])
        return masks[r];
    unsigned char *m = malloc((size_t)r * r);
    if (m == NULL)
        abort();
    for (int i = 0; i < r * r; i++)
    {
        int in = 0; // of 8 x 8 points in the pixel, in sixteenths of one from the circle's centre
        for (int k = 0; k < 64; k++)
        {
            int x = 16 * (r - i % r) - 2 * (k % 8) - 1, y = 16 * (r - i / r) - 2 * (k / 8) - 1;
            in += x * x + y * y <= 256 * r * r;
        }
        m[i] = (unsigned char)(in * 255 / 64);
    }
    return masks[r] = m;
}

// fg over bg, a of 255
static inline uint32_t mix(uint32_t bg, uint32_t fg, unsigned a)
{
    unsigned b = 255 - a;
    return (((fg >> 16 & 255) * a + (bg >> 16 & 255) * b + 127) / 255) << 16
         | (((fg >> 8 & 255) * a + (bg >> 8 & 255) * b + 127) / 255) << 8
         | ((fg & 255) * a + (bg & 255) * b + 127) / 255;
}
