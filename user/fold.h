// M53d: text for searching: one UTF-8 character read, in lower case (Latin with accents, Greek and Cyrillic too: the C library's
// towlower knows ASCII only), and written.
#pragma once
#include <stddef.h>
#include <stdint.h>

static inline uint32_t fold_next(const unsigned char **p, const unsigned char *end) // moves on; 0 at the end, ' ' for a bad sequence
{
    if (*p >= end)
        return 0;
    uint32_t c = *(*p)++;
    int more = c >= 0xF0 && c < 0xF8 ? 3 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xC0 && c < 0xE0 ? 1 : 0;
    if (c >= 0x80 && more == 0)
        return ' ';
    c = more == 3 ? c & 7 : more == 2 ? c & 15 : more == 1 ? c & 31 : c;
    for (; more > 0; more--)
    {
        if (*p >= end || (**p & 0xC0) != 0x80)
            return ' ';
        c = c << 6 | (*(*p)++ & 63);
    }
    if ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9) || (c >= 0x410 && c <= 0x42F))
        return c + 32;
    if (c >= 0x400 && c <= 0x40F)
        return c + 80;
    if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) // pairs that start at an odd number
        return c & 1 ? c + 1 : c;
    if (c >= 0x100 && c <= 0x177)
        return c | 1;
    return c == 0 ? ' ' : c;
}

static inline size_t fold_put(char *out, uint32_t c) // up to 4 bytes
{
    if (c < 0x80)
        return out[0] = (char)c, 1;
    size_t n = c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    for (size_t i = n; i-- > 1; c >>= 6)
        out[i] = (char)(0x80 | (c & 63));
    out[0] = (char)((n == 2 ? 0xC0 : n == 3 ? 0xE0 : 0xF0) | c);
    return n;
}

// text in lower case into out, NUL-terminated
static inline void fold(char *out, size_t size, const char *text)
{
    const unsigned char *p = (const unsigned char *)text, *end = p;
    while (*end)
        end++;
    size_t n = 0;
    for (uint32_t c; n + 5 < size && (c = fold_next(&p, end)) != 0;)
        n += fold_put(out + n, c);
    out[n] = '\0';
}
