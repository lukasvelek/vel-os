// Draws the desktop pictures in root/usr/share/images, so that they are VEL OS's own work under its own licence.
// backgrounds NAME WIDTH HEIGHT > NAME.ppm; what is in the image are JPEGs of 1920x1200, quality 92:
//   cc -O2 -o backgrounds tools/backgrounds.c -lm && ./backgrounds ridges 1920 1200 > ridges.ppm
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct rgb { double r, g, b; };

static struct rgb hex(unsigned c) { return (struct rgb){ c >> 16 & 255, c >> 8 & 255, c & 255 }; }
static double clamp(double v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
static double smooth(double a, double b, double v) { v = clamp((v - a) / (b - a)); return v * v * (3 - 2 * v); }
static struct rgb mix(struct rgb a, struct rgb b, double t) { return (struct rgb){ a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t }; }

static double hash(int n, int seed) // 0..1, the same on every machine
{
    unsigned h = (unsigned)n * 374761393u + (unsigned)seed * 668265263u;
    h = (h ^ h >> 13) * 1274126177u;
    return (h ^ h >> 16) / 4294967295.0;
}

static double noise(double x, int seed)
{
    int i = (int)floor(x);
    double f = x - i;
    return hash(i, seed) + (hash(i + 1, seed) - hash(i, seed)) * f * f * (3 - 2 * f);
}

static double line(double x, int seed, int octaves) // a mountain's outline, about -1..1
{
    double sum = 0, size = 1;
    for (int i = 0; i < octaves; i++, size *= 0.48, x = x * 2.03 + 7.1)
        sum += (noise(x, seed + i) - 0.5) * 2 * size;
    return sum / 1.6;
}

// x and y: 0..1 over the picture's height, x from its middle
static struct rgb glow(double x, double y) // the default: an evening's light, without a shape in it
{
    double t = clamp((x * 0.342 + (y - 0.5) * 0.940) / 1.487 + 0.5);
    struct rgb c = t < 0.6 ? mix(hex(0x1C2C66), hex(0x5A3A94), t / 0.6) : mix(hex(0x5A3A94), hex(0xA3447F), (t - 0.6) / 0.4);
    double blue = hypot((x - 0.64) / 1.125, y / 0.875), warm = hypot((x + 0.512) / 1.125, (y - 1.05) / 0.775);
    c = mix(c, hex(0x3D8FE0), 1 - clamp(blue / 0.7));
    return mix(c, mix(hex(0xF08A5B), hex(0xD65A7C), clamp(warm / 0.32)), 1 - clamp((warm - 0.32) / 0.4));
}

static struct rgb ridges(double x, double y) // hills one behind another at dusk
{
    struct rgb c = y < 0.34 ? mix(hex(0x1D2431), hex(0x42546F), smooth(0, 0.34, y)) : mix(hex(0x42546F), hex(0xD0A184), smooth(0.34, 0.62, y));
    double d = hypot(x - 0.3, (y - 0.56) * 1.2);
    c = mix(c, hex(0xF0CBA0), 0.55 * exp(-d * d * 14));
    static const struct { double at, high, wide; int octaves; unsigned top, foot; } hills[] = {
        { 0.56, 0.075, 2.2, 5, 0x8A8794, 0xB79A90 }, { 0.63, 0.085, 1.9, 5, 0x66708A, 0x8D8A98 }, { 0.71, 0.08, 1.7, 4, 0x475670, 0x6A748C },
        { 0.80, 0.075, 1.4, 4, 0x303C51, 0x4A5A74 }, { 0.90, 0.07, 1.1, 3, 0x1E2633, 0x2C3749 } };
    for (int i = 0; i < 5; i++)
    {
        double top = hills[i].at - hills[i].high * line(x * hills[i].wide + 11 * i + 40, 90 + 17 * i, hills[i].octaves);
        if (y > top)
            c = mix(hex(hills[i].top), hex(hills[i].foot), smooth(0, 0.2, y - top));
    }
    return c;
}

static struct rgb waves(double x, double y) // folds of cloth, green and blue
{
    struct rgb c = mix(hex(0x15202A), hex(0x1C2F38), y);
    static const unsigned colours[] = { 0x1F3E48, 0x27545A, 0x35706B, 0x5C9280, 0x2C5B66, 0x1B3A48 };
    for (int i = 0; i < 6; i++)
    {
        double top = 0.16 + i * 0.145 + 0.10 * sin(x * (1.7 + 0.13 * i) + i * 0.75) + 0.045 * sin(x * 3.9 - i * 1.3) - 0.10 * x;
        if (y > top)
            c = mix(hex(colours[i]), hex(0x14222C), 0.92 * smooth(0, 0.34, y - top));
    }
    return c;
}

static struct rgb dunes(double x, double y) // the light one
{
    struct rgb c = mix(hex(0xB9CBD9), hex(0xF3E6D6), smooth(0, 0.5, y));
    double d = hypot(x + 0.38, y - 0.24);
    c = mix(c, hex(0xFFF6E6), 0.9 * (1 - smooth(0.068, 0.071, d)) + 0.35 * exp(-d * d * 22) * smooth(0.068, 0.071, d));
    static const struct { double at, high, wide, phase; unsigned light, shade; } hills[] = {
        { 0.50, 0.035, 2.3, 0.4, 0xE9D3BB, 0xDDC0A4 }, { 0.58, 0.055, 1.9, 2.1, 0xE3C5A5, 0xCFA988 }, { 0.70, 0.07, 1.5, 4.0, 0xDAB391, 0xBE9074 },
        { 0.84, 0.08, 1.2, 5.6, 0xCB9C7C, 0xA5765F } };
    for (int i = 0; i < 4; i++)
    {
        double at = x * hills[i].wide + hills[i].phase, top = hills[i].at - hills[i].high * (sin(at) + 0.35 * sin(at * 2.3 + 1));
        if (y > top) // the side away from the sun is darker, down from the crest
            c = mix(hex(hills[i].light), hex(hills[i].shade), clamp(0.5 - 0.5 * cos(at)) * 0.75 + 0.25 * smooth(0, 0.3, y - top));
    }
    return c;
}

int main(int argc, char **argv)
{
    int w = argc == 4 ? atoi(argv[2]) : 0, h = argc == 4 ? atoi(argv[3]) : 0;
    struct rgb (*draw)(double, double) = argc < 2 ? NULL : strcmp(argv[1], "glow") == 0 ? glow : strcmp(argv[1], "ridges") == 0 ? ridges : strcmp(argv[1], "waves") == 0 ? waves : strcmp(argv[1], "dunes") == 0 ? dunes : NULL;
    if (draw == NULL || w < 1 || h < 1)
        return fprintf(stderr, "usage: backgrounds glow|ridges|waves|dunes WIDTH HEIGHT > FILE.ppm\n"), 2;
    printf("P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            struct rgb sum = { 0, 0, 0 };
            for (int k = 0; k < 16; k++) // smooth edges
            {
                struct rgb c = draw((x + (k % 4 + 0.5) / 4 - w / 2.0) / h, (y + (k / 4 + 0.5) / 4) / h);
                sum.r += c.r / 16, sum.g += c.g / 16, sum.b += c.b / 16;
            }
            double grain = hash(y * w + x, 5) - 0.5; // no bands in the slow changes
            putchar((int)(clamp((sum.r + grain) / 255) * 255 + 0.5));
            putchar((int)(clamp((sum.g + grain) / 255) * 255 + 0.5));
            putchar((int)(clamp((sum.b + grain) / 255) * 255 + 0.5));
        }
    return 0;
}
