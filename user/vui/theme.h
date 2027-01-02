// <velos/theme.h> (M37a): the desktop's colours and sizes from docs/UI.md, one table for wm, the
// panel and libvui. Colours are 0x00RRGGBB (wm.h's pixels). The light palette has the same names,
// so code switches palettes, not colours.
#pragma once
#include <stdint.h>
#include <string.h>
#include "settings.h"

struct vel_theme {
    // surfaces
    uint32_t desktop, chrome, outline, window, title_focused, title_unfocused, title_line, content_dark,
             current_line, menu, hover, separator, row_line, tile, tile_pressed, control_off;
    // text and icons
    uint32_t text_strong, text, text_secondary, text_muted, text_faint, icon, dot;
    // window controls, and the glyphs shown on them on hover
    uint32_t close, minimize, maximize, close_glyph, minimize_glyph, maximize_glyph;
    // accents
    uint32_t accent, accent_on, sand, sage;
    uint8_t shadow_alpha;   // the one blended colour: black at this alpha (of 255)
};

static const struct vel_theme vel_theme_dark = {
    0x2B3038, 0x1F2329, 0x15181C, 0x2F343C, 0x363B44, 0x2A2F36, 0x2A2E35, 0x1C1F24,
    0x252A31, 0x262A31, 0x3B414B, 0x353A42, 0x383D46, 0x353A43, 0x454B55, 0x4A505A,
    0xECEEF1, 0xD4D7DC, 0xA3A8B0, 0x7E848D, 0x5C626B, 0xC4C8CF, 0xAEB3BB,
    0xC9706A, 0xC9A55E, 0x7FA97A, 0x5A2420, 0x5A4313, 0x2D4A2A,
    0x62A8FF, 0x1467D2, 0xB9A27A, 0x9DB89A,
    89, // 35 %
};

static const struct vel_theme vel_theme_light = {
    0xC9CED6, 0xECEEF1, 0xB4BAC3, 0xF7F8FA, 0xE3E6EA, 0xEEF0F3, 0xD5D9DF, 0xFFFFFF,
    0xF0F3F7, 0xFBFBFC, 0xDDE2E8, 0xE1E4E8, 0xE4E7EB, 0xE0E4E9, 0xCDD3DA, 0xC3C9D1,
    0x1B1F24, 0x2B3038, 0x555C66, 0x6E757F, 0xA4AAB2, 0x4A515B, 0x6B727C,
    0xD9746D, 0xD6AE5E, 0x7FAE79, 0x5A2420, 0x5A4313, 0x2D4A2A,
    0x1467D2, 0x1467D2, 0x8A6C38, 0x4F7A4B,
    46, // 18 %
};

// M37e: high contrast, black and white with saturated accents; the settings' theme "contrast"
static const struct vel_theme vel_theme_contrast = {
    0x000000, 0x000000, 0xFFFFFF, 0x000000, 0x000000, 0x000000, 0xFFFFFF, 0x000000,
    0x202020, 0x000000, 0x0050A0, 0xFFFFFF, 0x808080, 0x000000, 0x404040, 0xC0C0C0,
    0xFFFFFF, 0xFFFFFF, 0xFFFFFF, 0xE0E0E0, 0xC0C0C0, 0xFFFFFF, 0xFFFF00,
    0xFF4040, 0xFFD000, 0x40FF40, 0x000000, 0x000000, 0x000000,
    0x40C0FF, 0x000000, 0xFFD000, 0x40FF40,
    0,
};

// the accents the user can choose (the setting accent): on is ACCENT_ON, which has white text on it; dark is ACCENT in the
// dark palette, where it must be lighter; the light palette's ACCENT is on. The first is the palettes' own
static const struct vel_accent { const char *name; uint32_t on, dark; } vel_accents[] = {
    { "blue", 0x1467D2, 0x62A8FF }, { "purple", 0x8A46C4, 0xC594F5 }, { "pink", 0xC2317A, 0xF58CBA }, { "red", 0xC93C37, 0xFF8A84 },
    { "orange", 0xB4560A, 0xF2A35E }, { "green", 0x2B7D3E, 0x7CC98B }, { "slate", 0x5A7592, 0x8FA9C4 },
};

// the palette a theme setting names: "light", "contrast", else dark; but for contrast in the accent of the settings
static inline const struct vel_theme *vel_theme_named(const char *name)
{
    enum { N = sizeof(vel_accents) / sizeof(vel_accents[0]) };
    static struct vel_theme made[2][N]; // one place for each, so that another choice is another pointer
    if (strcmp(name, "contrast") == 0)
        return &vel_theme_contrast;
    int light = strcmp(name, "light") == 0, i = N - 1;
    char accent[16];
    vel_setting("accent", accent, sizeof(accent), vel_accents[0].name);
    while (i > 0 && strcmp(accent, vel_accents[i].name) != 0)
        i--;
    made[light][i] = light ? vel_theme_light : vel_theme_dark;
    made[light][i].accent_on = vel_accents[i].on;
    made[light][i].accent = light ? vel_accents[i].on : vel_accents[i].dark;
    return &made[light][i];
}

static inline int vel_theme_is_light(const struct vel_theme *t) { return t->window == vel_theme_light.window; }

// sizes (pixels at 100 %)
#define THEME_TITLE_H       30  // window title bar, plus a 1 px TITLE_LINE under it
#define THEME_CONTROL_D     12  // the round window controls' diameter
#define THEME_CONTROL_X0    18  // the controls' centres from the window's left edge
#define THEME_CONTROL_STEP  19
#define THEME_CONTROL_HIT   20  // the square around each centre that a click hits
#define THEME_TITLE_RESERVE 70  // kept free beside the centred title
#define THEME_RADIUS_WINDOW 12
#define THEME_RADIUS_MENU   10
#define THEME_RADIUS_ITEM   6
#define THEME_RADIUS_FIELD  8   // buttons and text fields
#define THEME_FIELD_H       32  // their height
#define THEME_PANEL_H       26
#define THEME_FONT_UI       13  // the UI font's pixel size; small 11, heading 20
#define THEME_FONT_SMALL    11
#define THEME_FONT_HEADING  20
#define THEME_FONT_CLOCK    44  // on the login and the lock screen
#define THEME_MIN_W         200 // the smallest window
#define THEME_MIN_H         120