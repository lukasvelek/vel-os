#pragma once
// Keyboard layouts (M28a): what a Linux key code types, as UTF-8, with and without Shift (and AltGr).
// wm picks the layout (WM_REQ_LAYOUT, or /etc/keymap at start) and puts the result in WM_KEY's text.
// shortcut: no dead keys (the Czech ´ and ˇ type nothing), caps lock only changes a-z, and AltGr
// has just the Czech symbols that US keys type without it; add more when someone needs them.
#include <stdbool.h>
#include <stddef.h>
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
      { 0, 0, "+", "ě", "š", "č", "ř", "ž", "ý", "á", "í", "é", "=", 0, 0,
        0, "q", "w", "e", "r", "t", "z", "u", "i", "o", "p", "ú", ")", 0,
        0, "a", "s", "d", "f", "g", "h", "j", "k", "l", "ů", "§", ";",
        0, 0, "y", "x", "c", "v", "b", "n", "m", ",", ".", "-", 0, 0, 0, " " },
      { 0, 0, "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "%", 0, 0,
        0, "Q", "W", "E", "R", "T", "Z", "U", "I", "O", "P", "/", "(", 0,
        0, "A", "S", "D", "F", "G", "H", "J", "K", "L", "\"", "!", "°",
        0, 0, "Y", "X", "C", "V", "B", "N", "M", "?", ":", "_", 0, 0, 0, " " },
      // AltGr: Q \  W |  E €  F [  G ]  V @  B {  N }  C &  X #  , <  . >
      { [16] = "\\", [17] = "|", [18] = "€", [33] = "[", [34] = "]", [47] = "@", [48] = "{", [49] = "}",
        [46] = "&", [45] = "#", [51] = "<", [52] = ">" } },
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
        bool letter = l->plain[code] && l->plain[code][0] >= 'a' && l->plain[code][0] <= 'z' && l->plain[code][1] == 0;
        s = (letter ? shift != caps : shift) ? l->shift[code] : l->plain[code];
    }
    return s ? s : "";
}
