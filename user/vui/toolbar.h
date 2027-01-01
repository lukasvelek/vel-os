// Windows whose toolbar is their title bar (vui_toolbar), between libvui and wm. Here and not in wm.h, which ports are built
// from: a change there builds Qt again.
// WM_REQ_POPUP with `width` TOOLBAR_WINDOW, before the first present: this window gets no bar from wm. Its first TOOLBAR_H
//   rows are one, and wm draws the three controls on them, in the TOOLBAR_LEAD pixels at the left, which also get their clicks.
// WM_REQ_POPUP with `width` TOOLBAR_PRESSED: (such a window) the left button went down on an empty place of the bar: wm does
//   what it does on its own bars: drags the window while the button is down, and the second press in a row maximizes it.
#pragma once
#define TOOLBAR_WINDOW  5
#define TOOLBAR_PRESSED 6
#define TOOLBAR_H       44 // at 100 %, like THEME_TITLE_H
#define TOOLBAR_LEAD    76
