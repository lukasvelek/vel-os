// The top of the login and the lock screen (greeter.c, lock.c): the time, the date and who it is about, in a circle their
// picture or the first letter of the name. wm shows their window without a bar, in the middle of the wallpaper (vui_window_card).
#pragma once
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <velos/theme.h>
#include <velos/vui.h>
#include "face.h"

#define CARD_W 300
#define CARD_CIRCLE 72

static char card_name[64]; // "": nobody yet
static uint32_t *card_face; // the user's picture, or NULL
static int card_face_px;
static vui_widget *card_top;
static int card_minute = -1; // the one it shows

static void card_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    *pw = CARD_W;
    *ph = 54 + VUI_FONT_H + 16 + CARD_CIRCLE + 8 + 26 + 4;
}

static void card_line(vui_widget *w, int style, int y, const char *text, uint32_t colour) // in the middle
{
    int wide = vui_text_width_as(style, text, 999);
    wide = wide < w->w ? wide : w->w;
    vui_text_fit(w->win, style, w->x + (w->w - wide) / 2, w->y + y, text, wide, colour);
}

static void card_draw(vui_widget *w)
{
    const struct vel_theme *c = vui_palette();
    time_t now = time(NULL);
    struct tm tm;
    char text[64], day[8], month[8];
    localtime_r(&now, &tm);
    card_minute = tm.tm_min;
    strftime(text, sizeof(text), "%H:%M", &tm);
    card_line(w, VUI_CLOCK, 0, text, c->text_strong);
    strftime(day, sizeof(day), "%a", &tm);
    strftime(month, sizeof(month), "%b", &tm);
    snprintf(text, sizeof(text), _("%s %d %s"), _(day), tm.tm_mday, _(month));
    card_line(w, VUI_NORMAL, 54, text, c->text_secondary);

    int x = w->x + (w->w - CARD_CIRCLE) / 2, y = 54 + VUI_FONT_H + 16;
    if (card_face == NULL)
        vui_fill_round(w->win, x, w->y + y, CARD_CIRCLE, CARD_CIRCLE, CARD_CIRCLE / 2, c->accent_on ? c->accent_on : c->hover); // high contrast has none
    if (card_face)
        vui_blit_alpha(w->win, x, w->y + y, card_face, card_face_px, card_face_px);
    else if (card_name[0] == '\0')
        vui_icon(w->win, "users", x + 18, w->y + y + 18, CARD_CIRCLE - 36, 0xFFFFFF);
    else
    {
        int n = 1;
        while (((unsigned char)card_name[n] & 0xC0) == 0x80) // all of its first character
            n++;
        snprintf(text, sizeof(text), "%.*s", n, card_name);
        text[0] = (char)toupper((unsigned char)text[0]);
        card_line(w, VUI_CLOCK, y + (CARD_CIRCLE - 54) / 2, text, 0xFFFFFF);
    }
    card_line(w, VUI_HEADING, y + CARD_CIRCLE + 8, card_name, c->text_strong);
}

static void card_tick(vui_window *win, void *ctx)
{
    (void)win, (void)ctx;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (tm.tm_min != card_minute)
        vui_invalidate(card_top);
}

static void card_add(vui_window *win) // above all else in win
{
    static const struct vui_ops ops = { .measure = card_measure, .draw = card_draw };
    vui_window_card(win);
    vui_box_set(vui_root(win), 20, 8);
    card_top = calloc(1, sizeof(*card_top));
    vui_widget_init(card_top, vui_root(win), &ops);
    vui_timer(win, 1000, true, card_tick, NULL);
}

static void card_who(const char *name, const struct passwd *face) // face: whose picture to show, or NULL
{
    free(card_face);
    card_face = face_of(face, card_face_px = face_px(CARD_CIRCLE));
    snprintf(card_name, sizeof(card_name), "%s", name);
    vui_invalidate(card_top);
}
