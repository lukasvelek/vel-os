#pragma once
// X11 keysyms, which VNC sends instead of key codes (M55b): the Linux key code of those that type nothing, and the
// character of the others.
#include <stdint.h>

static inline int keysym_code(uint32_t sym) // 0: none
{
    static const struct { uint16_t sym, code; } keys[] = {
        { 0xff08, 14 }, { 0xff09, 15 }, { 0xfe20, 15 }, { 0xff0d, 28 }, { 0xff8d, 28 }, { 0xff1b, 1 }, { 0xffff, 111 },
        { 0xff50, 102 }, { 0xff51, 105 }, { 0xff52, 103 }, { 0xff53, 106 }, { 0xff54, 108 }, { 0xff55, 104 }, { 0xff56, 109 },
        { 0xff57, 107 }, { 0xff63, 110 }, { 0xff61, 99 }, { 0xff67, 127 },
        { 0xff95, 102 }, { 0xff96, 105 }, { 0xff97, 103 }, { 0xff98, 106 }, { 0xff99, 108 }, { 0xff9a, 104 }, { 0xff9b, 109 },
        { 0xff9c, 107 }, { 0xff9e, 110 }, { 0xff9f, 111 }, // the keypad without Num Lock
        { 0xffc8, 87 }, { 0xffc9, 88 }, { 0xffe1, 42 }, { 0xffe2, 54 }, { 0xffe3, 29 }, { 0xffe4, 97 }, { 0xffe5, 58 },
        { 0xffe9, 56 }, { 0xffea, 100 }, { 0xfe03, 100 }, { 0xffeb, 125 }, { 0xffec, 126 },
    };
    if (sym >= 0xffbe && sym <= 0xffc7) // F1 to F10
        return 59 + (int)(sym - 0xffbe);
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        if (keys[i].sym == sym)
            return keys[i].code;
    return 0;
}

static inline uint32_t keysym_char(uint32_t sym) // its Unicode character; 0: none
{
    static const uint16_t latin2[] = { // ISO 8859-2 from 0xa1
        0x104, 0x2d8, 0x141, 0xa4, 0x13d, 0x15a, 0xa7, 0xa8, 0x160, 0x15e, 0x164, 0x179, 0xad, 0x17d, 0x17b, 0xb0,
        0x105, 0x2db, 0x142, 0xb4, 0x13e, 0x15b, 0x2c7, 0xb8, 0x161, 0x15f, 0x165, 0x17a, 0x2dd, 0x17e, 0x17c, 0x154,
        0xc1, 0xc2, 0x102, 0xc4, 0x139, 0x106, 0xc7, 0x10c, 0xc9, 0x118, 0xcb, 0x11a, 0xcd, 0xce, 0x10e, 0x110,
        0x143, 0x147, 0xd3, 0xd4, 0x150, 0xd6, 0xd7, 0x158, 0x16e, 0xda, 0x170, 0xdc, 0xdd, 0x162, 0xdf, 0x155,
        0xe1, 0xe2, 0x103, 0xe4, 0x13a, 0x107, 0xe7, 0x10d, 0xe9, 0x119, 0xeb, 0x11b, 0xed, 0xee, 0x10f, 0x111,
        0x144, 0x148, 0xf3, 0xf4, 0x151, 0xf6, 0xf7, 0x159, 0x16f, 0xfa, 0x171, 0xfc, 0xfd, 0x163, 0x2d9 };
    static const uint8_t koi8[] = { // the Russian letter at 0x6c0 on, as its place after U+0430
        30, 0, 1, 22, 4, 5, 20, 3, 21, 8, 9, 10, 11, 12, 13, 14, 15, 31, 16, 17, 18, 19, 6, 2, 28, 27, 7, 24, 29, 25, 23, 26 };
    if ((sym >= 0x20 && sym < 0x7f) || (sym >= 0xa0 && sym < 0x100))
        return sym;
    if (sym >= 0x01000100 && sym <= 0x0110ffff)
        return sym - 0x01000000;
    if (sym >= 0x1a1 && sym <= 0x1ff)
        return latin2[sym - 0x1a1];
    if (sym >= 0x6c0 && sym <= 0x6ff)
        return (sym < 0x6e0 ? 0x430 : 0x410) + koi8[(sym - 0x6c0) % 32];
    if (sym == 0x6a3 || sym == 0x6b3)
        return sym == 0x6a3 ? 0x451 : 0x401;
    if (sym == 0x20ac)
        return sym; // the euro sign
    if (sym >= 0xffaa && sym <= 0xffb9) // the keypad: * + , - . / and the digits
        return sym - 0xff80;
    return 0;
}

static inline int keysym_utf8(uint32_t c, char out[5]) // its length
{
    int n = 0;
    if (c < 0x80)
        out[n++] = (char)c;
    else if (c < 0x800)
        out[n++] = (char)(0xc0 | c >> 6), out[n++] = (char)(0x80 | (c & 63));
    else if (c < 0x10000)
        out[n++] = (char)(0xe0 | c >> 12), out[n++] = (char)(0x80 | (c >> 6 & 63)), out[n++] = (char)(0x80 | (c & 63));
    else
        out[n++] = (char)(0xf0 | c >> 18), out[n++] = (char)(0x80 | (c >> 12 & 63)), out[n++] = (char)(0x80 | (c >> 6 & 63)),
        out[n++] = (char)(0x80 | (c & 63));
    out[n] = '\0';
    return n;
}
