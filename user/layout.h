#pragma once
// Keyboard layouts (M28a): what a Linux key code types, as UTF-8, with and without Shift (and AltGr).
// wm picks the layout (WM_REQ_LAYOUT, or /etc/keymap at start) and puts the result in WM_KEY's text.
// M39a: dead keys are the combining marks (U+0301 ´, U+030C ˇ, U+0308 ¨, U+0302 ^, U+0300 `, U+030A °): wm keeps
// one and puts it on the next letter (layout_compose), or types it as itself before a key it does not go with. The
// Compose key (Menu) takes two keys: ' a is á, v c is č, " u is ü, s s is ß, e = is €.
// shortcut: caps lock only changes a-z (and ASCII-looking letters), AltGr has a few symbols per layout, and the
// Russian layout has no AltGr; add more when someone needs them.
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

struct layout {
    const char *name;
    const char *plain[58];  // by key code 0-57
    const char *shift[58];
    const char *altgr[58];  // NULL for the layouts without AltGr
};

static const struct layout layouts[] = {
    { "us",
      { 0, 0, "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", "=", 0,
        0, "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "[", "]", 0,
        0, "a", "s", "d", "f", "g", "h", "j", "k", "l", ";", "'", "`",
        0, "\\", "z", "x", "c", "v", "b", "n", "m", ",", ".", "/", 0, 0, 0, " " },
      { 0, 0, "!", "@", "#", "$", "%", "^", "&", "*", "(", ")", "_", "+", 0,
        0, "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "{", "}", 0,
        0, "A", "S", "D", "F", "G", "H", "J", "K", "L", ":", "\"", "~",
        0, "|", "Z", "X", "C", "V", "B", "N", "M", "<", ">", "?", 0, 0, 0, " " },
      { 0 } },
    // Czech (QWERTZ): digits on the shifted number row
    { "cz",
      { 0, 0, "+", "ě", "š", "č", "ř", "ž", "ý", "á", "í", "é", "=", "\xcc\x81", 0,
        0, "q", "w", "e", "r", "t", "z", "u", "i", "o", "p", "ú", ")", 0,
        0, "a", "s", "d", "f", "g", "h", "j", "k", "l", "ů", "§", ";",
        0, 0, "y", "x", "c", "v", "b", "n", "m", ",", ".", "-", 0, 0, 0, " " },
      { 0, 0, "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "%", "\xcc\x8c", 0,
        0, "Q", "W", "E", "R", "T", "Z", "U", "I", "O", "P", "/", "(", 0,
        0, "A", "S", "D", "F", "G", "H", "J", "K", "L", "\"", "!", "\xcc\x8a",
        0, 0, "Y", "X", "C", "V", "B", "N", "M", "?", ":", "_", 0, 0, 0, " " },
      // AltGr: Q \  W |  E €  F [  G ]  V @  B {  N }  C &  X #  , <  . >
      { [16] = "\\", [17] = "|", [18] = "€", [33] = "[", [34] = "]", [47] = "@", [48] = "{", [49] = "}",
        [46] = "&", [45] = "#", [51] = "<", [52] = ">" } },
    // Slovak (QWERTZ): Czech's keys with ľ ť ä ô and the dead marks on the same key
    { "sk",
      { 0, 0, "+", "ľ", "š", "č", "ť", "ž", "ý", "á", "í", "é", "=", "\xcc\x81", 0,
        0, "q", "w", "e", "r", "t", "z", "u", "i", "o", "p", "ú", "ä", 0,
        0, "a", "s", "d", "f", "g", "h", "j", "k", "l", "ô", "§", ";",
        0, "ň", "y", "x", "c", "v", "b", "n", "m", ",", ".", "-", 0, 0, 0, " " },
      { 0, 0, "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "%", "\xcc\x8c", 0,
        0, "Q", "W", "E", "R", "T", "Z", "U", "I", "O", "P", "/", "(", 0,
        0, "A", "S", "D", "F", "G", "H", "J", "K", "L", "\"", "!", "\xcc\x8a",
        0, ")", "Y", "X", "C", "V", "B", "N", "M", "?", ":", "_", 0, 0, 0, " " },
      { [16] = "\\", [17] = "|", [18] = "€", [33] = "[", [34] = "]", [47] = "@", [48] = "{", [49] = "}",
        [46] = "&", [45] = "#", [51] = "<", [52] = ">" } },
    // German (QWERTZ): ^ and ´ are dead keys
    { "de",
      { 0, 0, "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "ß", "\xcc\x81", 0,
        0, "q", "w", "e", "r", "t", "z", "u", "i", "o", "p", "ü", "+", 0,
        0, "a", "s", "d", "f", "g", "h", "j", "k", "l", "ö", "ä", "\xcc\x82",
        0, "#", "y", "x", "c", "v", "b", "n", "m", ",", ".", "-", 0, 0, 0, " " },
      { 0, 0, "!", "\"", "§", "$", "%", "&", "/", "(", ")", "=", "?", "\xcc\x80", 0,
        0, "Q", "W", "E", "R", "T", "Z", "U", "I", "O", "P", "Ü", "*", 0,
        0, "A", "S", "D", "F", "G", "H", "J", "K", "L", "Ö", "Ä", "°",
        0, "'", "Y", "X", "C", "V", "B", "N", "M", ";", ":", "_", 0, 0, 0, " " },
      { [16] = "@", [18] = "€", [8] = "{", [9] = "[", [10] = "]", [11] = "}", [12] = "\\", [27] = "~", [50] = "µ" } },
    // French (AZERTY): ^ and ¨ are dead keys, digits with Shift
    { "fr",
      { 0, 0, "&", "é", "\"", "'", "(", "-", "è", "_", "ç", "à", ")", "=", 0,
        0, "a", "z", "e", "r", "t", "y", "u", "i", "o", "p", "\xcc\x82", "$", 0,
        0, "q", "s", "d", "f", "g", "h", "j", "k", "l", "m", "ù", "²",
        0, "*", "w", "x", "c", "v", "b", "n", ",", ";", ":", "!", 0, 0, 0, " " },
      { 0, 0, "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "°", "+", 0,
        0, "A", "Z", "E", "R", "T", "Y", "U", "I", "O", "P", "\xcc\x88", "£", 0,
        0, "Q", "S", "D", "F", "G", "H", "J", "K", "L", "M", "%", "~",
        0, "µ", "W", "X", "C", "V", "B", "N", "?", ".", "/", "§", 0, 0, 0, " " },
      { [3] = "~", [4] = "#", [5] = "{", [6] = "[", [7] = "|", [8] = "`", [9] = "\\", [10] = "^", [11] = "@", [12] = "]",
        [13] = "}", [18] = "€" } },
    // Polish (programmer's): US keys, the Polish letters with AltGr
    { "pl",
      { 0, 0, "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", "=", 0,
        0, "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "[", "]", 0,
        0, "a", "s", "d", "f", "g", "h", "j", "k", "l", ";", "'", "`",
        0, "\\", "z", "x", "c", "v", "b", "n", "m", ",", ".", "/", 0, 0, 0, " " },
      { 0, 0, "!", "@", "#", "$", "%", "^", "&", "*", "(", ")", "_", "+", 0,
        0, "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "{", "}", 0,
        0, "A", "S", "D", "F", "G", "H", "J", "K", "L", ":", "\"", "~",
        0, "|", "Z", "X", "C", "V", "B", "N", "M", "<", ">", "?", 0, 0, 0, " " },
      { [30] = "ą", [46] = "ć", [18] = "ę", [38] = "ł", [49] = "ń", [24] = "ó", [31] = "ś", [45] = "ź", [44] = "ż", [22] = "€" } },
    // Russian (ЙЦУКЕН)
    { "ru",
      { 0, 0, "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", "=", 0,
        0, "й", "ц", "у", "к", "е", "н", "г", "ш", "щ", "з", "х", "ъ", 0,
        0, "ф", "ы", "в", "а", "п", "р", "о", "л", "д", "ж", "э", "ё",
        0, "\\", "я", "ч", "с", "м", "и", "т", "ь", "б", "ю", ".", 0, 0, 0, " " },
      { 0, 0, "!", "\"", "№", ";", "%", ":", "?", "*", "(", ")", "_", "+", 0,
        0, "Й", "Ц", "У", "К", "Е", "Н", "Г", "Ш", "Щ", "З", "Х", "Ъ", 0,
        0, "Ф", "Ы", "В", "А", "П", "Р", "О", "Л", "Д", "Ж", "Э", "Ё",
        0, "/", "Я", "Ч", "С", "М", "И", "Т", "Ь", "Б", "Ю", ",", 0, 0, 0, " " },
      { 0 } },
};
#define LAYOUT_COUNT ((int)(sizeof(layouts) / sizeof(layouts[0])))

static inline int layout_find(const char *name)
{
    for (int i = 0; i < LAYOUT_COUNT; i++)
        if (strcmp(layouts[i].name, name) == 0)
            return i;
    return -1;
}

// the text a key types (UTF-8) or "" for none
static inline const char *layout_text(int layout, int code, int shift, int caps, int altgr)
{
    if (code < 0 || code > 57)
        return "";
    const struct layout *l = &layouts[layout];
    const char *s = altgr && l->altgr[code] ? l->altgr[code] : l->plain[code];
    if (!(altgr && l->altgr[code]))
    {
        const char *p = l->plain[code], *sh = l->shift[code];
        bool letter = p && sh && strcmp(p, sh) != 0 && ((p[0] >= 'a' && p[0] <= 'z' && p[1] == 0) || ((unsigned char)p[0] >= 0xC3 && (unsigned char)sh[0] >= 0xC3));
        s = (letter ? shift != caps : shift) ? l->shift[code] : l->plain[code];
    }
    return s ? s : "";
}

// a dead key's text: a combining mark alone
static inline bool layout_dead(const char *s)
{
    return (unsigned char)s[0] == 0xCC && (unsigned char)s[1] >= 0x80 && s[2] == 0;
}

// what a dead key (or the Compose key's first key) and the next key type together, or NULL for nothing
static inline const char *layout_compose(const char *first, const char *second)
{
    // marks: the dead key or the ASCII key Compose takes for it, then pairs of letter and result
    static const struct { const char *mark, *ascii, *pairs; } marks[] = {
        { "\xcc\x81", "'", "aáeéiíoóuúyýcćnńsśzźlĺrŕAÁEÉIÍOÓUÚYÝCĆNŃSŚZŹLĹRŔ ´" },
        { "\xcc\x8c", "v", "cčsšzžrřeěnňdďtťlľCČSŠZŽRŘEĚNŇDĎTŤLĽ ˇ" },
        { "\xcc\x88", "\"", "aäeëiïoöuüyÿAÄEËIÏOÖUÜ ¨" },
        { "\xcc\x82", "^", "aâeêiîoôuûAÂEÊIÎOÔUÛ ^" },
        { "\xcc\x80", "`", "aàeèiìoòuùAÀEÈIÌOÒUÙ `" },
        { "\xcc\x8a", "o", "uůaåUŮAÅ °" },
    };
    static const char *const other[] = { "ss", "ß", "e=", "€", "c,", "ç", "C,", "Ç", "n~", "ñ", "N~", "Ñ", "l/", "ł",
                                         "L/", "Ł", "o/", "ø", "O/", "Ø", "ae", "æ", "AE", "Æ", "<<", "«", ">>", "»", NULL };
    for (size_t m = 0; m < sizeof(marks) / sizeof(marks[0]); m++)
    {
        if (strcmp(first, marks[m].mark) != 0 && strcmp(first, marks[m].ascii) != 0)
            continue;
        for (const char *p = marks[m].pairs; *p;)
        {
            const char *r = p + 1;      // the result after a one-byte letter, up to the next ASCII letter
            size_t n = 1;
            while (r[n] && (unsigned char)r[n] >= 0x80)
                n++;
            if (second[0] == *p && second[1] == 0)
            {
                static char out[8];
                memcpy(out, r, n < 7 ? n : 7);
                out[n < 7 ? n : 7] = 0;
                return out;
            }
            p = r + n;
        }
        return NULL;
    }
    for (int i = 0; other[i]; i += 2)
        if (first[0] == other[i][0] && first[1] == 0 && second[0] == other[i][1] && second[1] == 0)
            return other[i + 1];
    return NULL;
}

// wm's dead key and Compose state: layout_feed takes each key press (its code and layout_text) and returns what it
// types, "" while a dead key or Compose waits for the next key. out holds at least 24 bytes.
#define LAYOUT_COMPOSE_KEY 127 // the Menu key
struct layout_keys { char pending[8]; int compose; }; // compose: 1 waits for the first key, 2 for the second

static inline const char *layout_feed(struct layout_keys *k, int code, const char *text, char *out)
{
    if (code == LAYOUT_COMPOSE_KEY)
    {
        k->compose = 1;
        k->pending[0] = 0;
        return "";
    }
    if (text[0] == 0) // Shift and the other keys that type nothing leave it waiting
        return text;
    if (k->compose == 1 || (k->pending[0] == 0 && layout_dead(text)))
    {
        snprintf(k->pending, sizeof(k->pending), "%s", text);
        k->compose = k->compose ? 2 : 0;
        return "";
    }
    if (k->pending[0] == 0)
        return text;
    const char *both = layout_compose(k->pending, text);
    if (both)
        snprintf(out, 24, "%s", both);
    else if (layout_dead(k->pending)) // it does not go with this key: the mark by itself, then the key
    {
        const char *alone = layout_compose(k->pending, " ");
        snprintf(out, 24, "%s%s", alone ? alone : "", text);
    }
    else
        snprintf(out, 24, "%s", text);
    k->pending[0] = 0;
    k->compose = 0;
    return out;
}
