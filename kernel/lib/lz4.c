#include "lib/lz4.h"
#include "lib/string.h"

// A block is a row of sequences: a token (literal count, match length - 4; 15 in either: more bytes follow), the literals,
// and a 2-byte distance back to the match. The last sequence is literals only.
#define HASH_BITS 11

static uint32_t rd32(const uint8_t *p) { uint32_t v; __builtin_memcpy(&v, p, 4); return v; }

// one sequence at *o; match 0: the last. false: no room
static int put(uint8_t *out, size_t *o, size_t cap, const uint8_t *lit, size_t nlit, size_t dist, size_t match)
{
    size_t m = match ? match - 4 : 0;
    if (*o + 1 + nlit / 255 + 1 + nlit + 2 + m / 255 + 1 > cap)
        return 0;
    uint8_t *token = &out[(*o)++];
    *token = (uint8_t)((nlit < 15 ? nlit : 15) << 4 | (m < 15 ? m : 15));
    if (nlit >= 15)
    {
        size_t n = nlit - 15;
        for (; n >= 255; n -= 255)
            out[(*o)++] = 255;
        out[(*o)++] = (uint8_t)n;
    }
    memcpy(out + *o, lit, nlit);
    *o += nlit;
    if (match == 0)
        return 1;
    out[(*o)++] = (uint8_t)dist;
    out[(*o)++] = (uint8_t)(dist >> 8);
    if (m >= 15)
    {
        for (m -= 15; m >= 255; m -= 255)
            out[(*o)++] = 255;
        out[(*o)++] = (uint8_t)m;
    }
    return 1;
}

size_t lz4_pack(const uint8_t *in, size_t len, uint8_t *out, size_t cap)
{
    static uint16_t table[1 << HASH_BITS]; // where a group of 4 bytes was last seen, by its hash
    memset(table, 0, sizeof(table));
    size_t at = 1, from = 0, o = 0;
    while (at + 12 < len) // the format's rule: no match starts in the last 12 bytes, and the last 5 are literals
    {
        uint32_t v = rd32(in + at);
        uint32_t h = v * 2654435761u >> (32 - HASH_BITS);
        size_t ref = table[h];
        table[h] = (uint16_t)at;
        if (ref >= at || rd32(in + ref) != v)
        {
            at += 1 + ((at - from) >> 6); // faster through what doesn't compress
            continue;
        }
        size_t n = 4;
        while (at + n < len - 5 && in[ref + n] == in[at + n])
            n++;
        if (!put(out, &o, cap, in + from, at - from, at - ref, n))
            return 0;
        at += n;
        from = at;
    }
    return put(out, &o, cap, in + from, len - from, 0, 0) ? o : 0;
}

int lz4_unpack(const uint8_t *in, size_t len, uint8_t *out, size_t out_len)
{
    size_t i = 0, o = 0;
    while (i < len)
    {
        uint8_t token = in[i++];
        size_t n = token >> 4;
        for (uint8_t b = 255; n >= 15 && b == 255; n += b)
        {
            if (i >= len)
                return -1;
            b = in[i++];
        }
        if (n > len - i || n > out_len - o)
            return -1;
        memcpy(out + o, in + i, n);
        i += n, o += n;
        if (o == out_len)
            return 0;
        if (len - i < 2)
            return -1;
        size_t dist = in[i] | (size_t)in[i + 1] << 8;
        i += 2;
        n = token & 15;
        for (uint8_t b = 255; n >= 15 && b == 255; n += b)
        {
            if (i >= len)
                return -1;
            b = in[i++];
        }
        n += 4;
        if (dist == 0 || dist > o || n > out_len - o)
            return -1;
        for (size_t k = 0; k < n; k++, o++) // may overlap itself
            out[o] = out[o - dist];
    }
    return -1;
}
