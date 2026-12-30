// A PNG writer (M32c, for wm's screenshots): 8-bit RGB from 0x00RRGGBB pixels.
// shortcut: the image data is a zlib stream of stored (uncompressed) blocks, so a file is as big as the
// raw pixels (3 bytes each); compress it (zlib is a port) when the files matter.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static uint32_t png_crc;

static void png_put(FILE *f, const void *data, size_t n)
{
    const uint8_t *p = data;
    fwrite(p, 1, n, f);
    png_crc = ~png_crc;
    while (n--)
    {
        png_crc ^= *p++;
        for (int k = 0; k < 8; k++)
            png_crc = (png_crc >> 1) ^ (0xEDB88320u & -(png_crc & 1));
    }
    png_crc = ~png_crc;
}

static void png_be32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24, p[1] = v >> 16, p[2] = v >> 8, p[3] = v;
}

// a chunk: length, type, data, CRC of type and data; the data of an IDAT is written by the caller after png_begin
static void png_begin(FILE *f, const char *type, uint32_t length)
{
    uint8_t len[4];
    png_be32(len, length);
    fwrite(len, 1, 4, f);
    png_crc = 0;
    png_put(f, type, 4);
}

static void png_end(FILE *f)
{
    uint8_t crc[4];
    png_be32(crc, png_crc);
    fwrite(crc, 1, 4, f);
}

// writes the width x height picture to path; 0, or -1 (nothing useful is left of a failed file)
static int png_write(const char *path, const uint32_t *px, int width, int height)
{
    if (width <= 0 || height <= 0)
        return -1;
    size_t row = 1 + 3 * (size_t)width, total = row * height; // each row starts with a filter byte, 0
    uint8_t *raw = malloc(total);
    FILE *f = raw ? fopen(path, "wb") : NULL;
    if (f == NULL)
    {
        free(raw);
        return -1;
    }
    for (int y = 0; y < height; y++)
    {
        uint8_t *r = raw + y * row;
        *r++ = 0;
        for (int x = 0; x < width; x++, r += 3)
        {
            uint32_t p = px[(size_t)y * width + x];
            r[0] = p >> 16, r[1] = p >> 8, r[2] = p;
        }
    }
    static const uint8_t signature[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    fwrite(signature, 1, 8, f);
    uint8_t ihdr[13] = { 0, 0, 0, 0, 0, 0, 0, 0, 8, 2, 0, 0, 0 }; // 8 bits, RGB, no interlace
    png_be32(ihdr, width);
    png_be32(ihdr + 4, height);
    png_begin(f, "IHDR", 13);
    png_put(f, ihdr, 13);
    png_end(f);

    size_t blocks = (total + 65534) / 65535;
    png_begin(f, "IDAT", 2 + blocks * 5 + total + 4);
    png_put(f, "\x78\x01", 2);
    uint32_t a = 1, b = 0;
    for (size_t at = 0; at < total;)
    {
        size_t n = total - at < 65535 ? total - at : 65535;
        uint8_t head[5] = { at + n == total, n, n >> 8, ~n, ~n >> 8 }; // final flag, LEN and NLEN little-endian
        png_put(f, head, 5);
        png_put(f, raw + at, n);
        for (size_t i = 0; i < n;) // Adler-32: reduce every 5552 bytes
        {
            size_t m = n - i < 5552 ? n - i : 5552;
            for (size_t k = 0; k < m; k++)
                a += raw[at + i + k], b += a;
            a %= 65521, b %= 65521;
            i += m;
        }
        at += n;
    }
    uint8_t adler[4];
    png_be32(adler, b << 16 | a);
    png_put(f, adler, 4);
    png_end(f);
    png_begin(f, "IEND", 0);
    png_end(f);
    free(raw);
    bool ok = !ferror(f); // a full disk may show in an earlier write only
    return fclose(f) == 0 && ok ? 0 : -1;
}
