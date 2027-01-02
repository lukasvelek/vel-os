// Windows whose toolbar is their title bar (vui_toolbar), between libvui and wm. Here and not in wm.h, which ports are built
// from: a change there builds Qt again.
// WM_REQ_POPUP with `width` TOOLBAR_WINDOW, before the first present: this window gets no bar from wm. Its first TOOLBAR_H
//   rows are one, and wm draws the three controls on them, in the TOOLBAR_LEAD pixels at the left, which also get their clicks.
// WM_REQ_POPUP with `width` TOOLBAR_PRESSED: (such a window) the left button went down on an empty place of the bar: wm does
//   what it does on its own bars: drags the window while the button is down, and the second press in a row maximizes it.
#pragma once
#include "theme.h"

// theme.h's palette as libvui and wm draw it: windows without a bar of another colour, sidebars lighter than they are, and
// bright window controls. Here and not in theme.h, which ports are built from too.
static inline const struct vel_theme *vel_look(const struct vel_theme *named) // what vel_theme_named gave
{
    if (named == &vel_theme_contrast)
        return named;
    struct vel_theme *t = (struct vel_theme *)named; // one of its two tables, filled again by each call
    if (!vel_theme_is_light(t))
        t->window = 0x24272D, t->title_unfocused = 0x2C3038;
    t->title_line = t->window;
    t->close = 0xFF6159, t->minimize = 0xFEBC2E, t->maximize = 0x2BC840;
    return t;
}

#define TOOLBAR_WINDOW  5
#define TOOLBAR_PRESSED 6
#define TOOLBAR_H       44 // at 100 %, like THEME_TITLE_H
#define TOOLBAR_LEAD    76
