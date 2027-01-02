// libvui (M26g): see vui.h. One file: the window and event loop, drawing, and the built-in widgets.
#define _GNU_SOURCE // program_invocation_short_name
#include <dirent.h>
#include <errno.h>
#include "picture.h"
#include "settings.h"
#include "reader.h"
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "vui.h"
#include "theme.h"
#include "round.h"
#include "toolbar.h"
#include "word.h"
#include "icons.h"
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include <hb.h>
#include <hb-ft.h>
#include <fribidi.h>
#include "font8x16.h"
#include <velos/wm.h>
#include "../areas.h"
#include "../places.h"
#include <sys/socket.h>
#include <sys/wait.h>
#include "files.h"
#include "../raw_syscall.h"

// shortcut: fixed tables of timers and watched descriptors (vui_timer and vui_watch_fd fail when full)
#define MAX_TIMERS 16
#define MAX_WATCHES 16
#define MAX_WINDOWS 8 // a program's windows

// ---- translations (M63) ----
static struct text { char *id, *str[4]; } *texts; // sorted by id; str[1..]: the plural forms
static int ntexts;

static int text_cmp(const void *a, const void *b) { return strcmp(((const struct text *)a)->id, ((const struct text *)b)->id); }

// the quoted strings from *p on (they may go over several lines), joined in place; *p goes past them
static char *po_string(char **p)
{
    char *s = *p + strcspn(*p, "\"\n"), *start = s, *out = s;
    while (*s == '"')
    {
        for (s++; *s && *s != '"' && *s != '\n'; s++)
            if (*s == '\\' && s[1])
                s++, *out++ = *s == 'n' ? '\n' : *s == 't' ? '\t' : *s;
            else
                *out++ = *s;
        s += strcspn(s, "\n");
        s += strspn(s, "\r\n");
    }
    *p = s;
    if (out < s || *s == '\0')
        *out = '\0';
    return start;
}

static const char *language(void) // "cs" of cs_CZ.UTF-8
{
    static char lang[4];
    const char *env = getenv("LANG");
    size_t n = env ? strspn(env, "abcdefghijklmnopqrstuvwxyz") : 0;
    if (lang[0] == '\0')
        snprintf(lang, sizeof(lang), "%.*s", n == 2 || n == 3 ? (int)n : 2, n == 2 || n == 3 ? env : "en");
    return lang;
}

bool vui_week_sunday(void)
{
    const char *env = getenv("LANG"), *region = env ? strchr(env, '_') : NULL;
    return region && (strncmp(region, "_IL", 3) == 0 || strncmp(region, "_US", 3) == 0);
}

char *vui_decimal(char *text)
{
    const char *env = getenv("LANG");
    char *point = env && strncmp(env, "cs", 2) == 0 ? strchr(text, '.') : NULL;
    if (point)
        *point = ',';
    return text;
}

static void catalogue_load(const char *path)
{
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    char *po = fd >= 0 && fstat(fd, &st) == 0 ? calloc(1, st.st_size + 1) : NULL; // kept: the texts are in it
    bool ok = po && read(fd, po, st.st_size) == st.st_size;
    if (fd >= 0)
        close(fd);
    static int room;
    struct text *t = NULL;
    for (char *p = po; ok && *p;)
    {
        if (strncmp(p, "msgid ", 6) == 0)
        {
            if (ntexts == room)
            {
                struct text *more = realloc(texts, (room += 256) * sizeof(*texts));
                if (more == NULL)
                    break;
                texts = more;
            }
            t = &texts[ntexts++];
            *t = (struct text){ .id = po_string(&p) };
        }
        else if (t && strncmp(p, "msgstr ", 7) == 0)
            t->str[0] = po_string(&p);
        else if (t && strncmp(p, "msgstr[", 7) == 0 && p[7] >= '0' && p[7] < '4')
        {
            int form = p[7] - '0';
            t->str[form] = po_string(&p);
        }
        else // a comment, msgid_plural, an empty line
        {
            p += strcspn(p, "\n");
            p += *p == '\n';
        }
    }
}

static void texts_load(void)
{
    static bool done;
    if (done)
        return;
    done = true;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "/usr/share/locale/%s/vel.po", language());
    catalogue_load(path);
    const char *app = getenv("VELAPP"); // M54a: the bundle this program runs from has texts of its own
    if (app && snprintf(path, sizeof(path), "%s/share/locale/%s/vel.po", app, language()) < (int)sizeof(path))
        catalogue_load(path);
    if (ntexts)
        qsort(texts, ntexts, sizeof(*texts), text_cmp);
}

static const struct text *text_find(const char *id)
{
    texts_load();
    struct text key = { .id = (char *)id };
    return id && id[0] && ntexts ? bsearch(&key, texts, ntexts, sizeof(*texts), text_cmp) : NULL;
}

const char *vui_tr(const char *text)
{
    const struct text *t = text_find(text);
    return t && t->str[0] && t->str[0][0] ? t->str[0] : text;
}

const char *vui_trn(const char *one, const char *many, long n)
{
    const struct text *t = text_find(one);
    // shortcut: Czech's rule and English's are built in; read Plural-Forms when a language needs another
    int form = strcmp(language(), "cs") == 0 ? (n == 1 ? 0 : n >= 2 && n <= 4 ? 1 : 2) : n != 1;
    return t && t->str[form] && t->str[form][0] ? t->str[form] : n == 1 ? one : many;
}

bool vui_rtl(void)
{
    const char *l = language();
    return strcmp(l, "he") == 0 || strcmp(l, "ar") == 0 || strcmp(l, "fa") == 0;
}

static bool theme_load(void);
static void tip_hide(vui_window *win);
static void tip_fire(vui_window *win, void *ctx);
static vui_widget *tip_owner(vui_widget *w);
static void dirty_rect(vui_window *win, int x, int y, int width, int height);
static void theme_tick(vui_window *win, void *ctx);
static void say_widget(char how, vui_widget *w);
static long long now_ms(void);
static void tell_reload(void);
static void menubar_pick(void *item, int index);
static bool alive(vui_window *win);
static const struct vel_theme *palette;
static void menu_dismiss(vui_window *win);
static void scale_check(void);

struct vui_theme vui_theme = { // theme.h's dark palette until theme_load reads the file
    .bg = 0x24272D, .fg = 0xD4D7DC, .button = 0x353A43, .button_hot = 0x3B414B, .button_down = 0x454B55,
    .border = 0x4A505A, .field = 0x1C1F24, .field_fg = 0xD4D7DC, .accent = 0x62A8FF, .accent_fg = 0x1C1F24,
    .disabled = 0x5C626B, .strong = 0xECEEF1, .accent_on = 0x1467D2, .knob = 0xECEEF1, .knob_ring = 0xECEEF1, .icon = 0xC4C8CF,
};

struct timer {
    int id;           // 0: free
    long long due;    // CLOCK_MONOTONIC, ms
    int interval;
    bool repeat;
    vui_window_cb cb;
    void *ctx;
};

struct watch {
    int fd;           // -1: free
    void (*cb)(vui_window *win, int fd, void *ctx);
    void *ctx;
};

struct vui_window {
    struct wm_window wm;        // its four descriptors
    uint32_t *px;               // what is drawn into: the window's w x h pixels (logical ones)
    uint32_t *shm;              // the buffer wm gave us; px itself at scale 1, else px is drawn upscaled into it
    int scale;                  // (M32c) 1 or 2: a logical pixel is scale x scale on the screen
    size_t size;
    int w, h, req_w, req_h;
    int screen_w;               // vui_window_screen_width, or 0
    int desk_h;                 // the desktop's (vui_window_desktop) height on the screen, or 0
    enum { NO_GLASS, GLASS_TOP, GLASS_BOTTOM, GLASS_FULL, GLASS_CARD } glass; // vui_window_glass, vui_window_full, dialog_text
    uint32_t *glass_px;         // its background, glass_w x glass_h physical pixels
    int glass_w, glass_h;       // 0: it is to be made
    char title[32];
    char preedit[24];           // M39b: the input method's text being composed (WM_PREEDIT)
    int caret_sent[3];          // M39b: the caret last told to wm (WM_REQ_CARET)
    vui_widget *root, *focus, *hover, *grab;
    vui_widget *toolbar, *content; // vui_toolbar, and what is under it; or NULL
    vui_widget *side;           // the sidebar under the toolbar, which goes up to the window's top, or NULL
    vui_widget *pathbar;        // its vui_pathbar, which Ctrl+L goes to, or NULL
    vui_window *over;           // the dialog that was modal when this one opened, or NULL
    bool active, need_layout, sized, opened, quit;
    struct area dirty[WM_AREAS]; // what needs redrawing
    int ndirty;
    int cx0, cy0, cx1, cy1;     // drawing is clipped to this
    int mods, buttons, pointer_x, pointer_y;
    long long last_down_ms;     // the last button press, for double clicks
    long long key_ms;           // the last key press (M64)
    int last_down_x, last_down_y, last_down_button;
    bool caps;
    int cursor;                 // the shape last asked of wm
    int tip_timer;              // the timer that shows the tooltip of the hovered widget (0: none)
    const char *tip_text;       // the tooltip on the screen, or NULL
    vui_window *tip_win;        // the popup it is in
    bool dock;                  // vui_window_dock
    vui_window_cb on_close;
    void *close_ctx;
    vui_window_cb on_closed;    // vui_menu_on_close: a menu or popup is gone
    void *closed_ctx;
    struct { void *bar_item; int item; } menu_items[32]; // M37b: its menubar items as wm (and the panel) know them
    int nmenu_items;
    vui_key_cb on_key;
    void *key_ctx;
    vui_event_cb on_event;
    vui_drop_cb on_drop;
    void *drop_ctx;
    void *event_ctx;
    struct timer timers[MAX_TIMERS];
    int next_timer;
    struct watch watches[MAX_WATCHES];
    struct {                    // a scroll on its way (vui_glide); physical pixels
        bool on;
        int x, y, w, h, stride, scale; // where; the window's row and scale then
        int shift, left;        // how far it goes (up: positive), and how much of that the screen does not show yet
        long long start;
        uint32_t *old;          // what was there
        int timer;
    } glide;
    int last_y0, last_y1, presents;
};

static void *xcalloc(size_t n)
{
    void *p = calloc(1, n);
    if (p == NULL)
    {
        fprintf(stderr, "vui: out of memory\n"); // shortcut: no recovery, a toolkit that can't allocate can't draw
        abort();
    }
    return p;
}

static char *xstrdup(const char *s)
{
    char *p = strdup(s ? s : "");
    if (p == NULL)
        abort();
    return p;
}

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }

// ---- drawing ----

// M37e: widgets work in logical pixels; the window's buffer is wm's, in physical ones, scale/4 times as many each way
// (scale is in quarters: 4 is 100 %, 6 is 150 %). Edges map with P(), so neighbouring rectangles still meet.
#define P(win, v) ((v) * (win)->scale / 4)
#define PW(win) P(win, (win)->w) // the physical row length

void vui_fill(vui_window *win, int x, int y, int width, int height, uint32_t colour)
{
    int x0 = P(win, imax(x, win->cx0)), x1 = P(win, imin(x + width, win->cx1));
    int y0 = P(win, imax(y, win->cy0)), y1 = P(win, imin(y + height, win->cy1));
    int stride = PW(win);
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x0; xx < x1; xx++)
            win->px[yy * stride + xx] = colour;
}

void vui_tint(vui_window *win, int x, int y, int width, int height, uint32_t colour, int alpha)
{
    int x0 = P(win, imax(x, win->cx0)), x1 = P(win, imin(x + width, win->cx1));
    int y0 = P(win, imax(y, win->cy0)), y1 = P(win, imin(y + height, win->cy1));
    int stride = PW(win);
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x0; xx < x1; xx++)
            win->px[yy * stride + xx] = mix(win->px[yy * stride + xx], colour, alpha);
}

void vui_blit(vui_window *win, int x, int y, const uint32_t *pixels, int width, int height)
{
    int x0 = imax(imax(x, win->cx0), 0), x1 = imin(imin(x + width, win->cx1), win->w);
    int y0 = imax(y, win->cy0), y1 = imin(imin(y + height, win->cy1), win->h);
    int stride = PW(win);
    if (win->scale == 4)
    {
        for (int yy = y0; yy < y1 && x0 < x1; yy++)
            memcpy(&win->px[yy * stride + x0], &pixels[(yy - y) * width + (x0 - x)], (x1 - x0) * 4);
        return;
    }
    for (int py = P(win, y0); py < P(win, y1); py++) // nearest neighbour: each physical pixel from its logical one
    {
        int sy = py * 4 / win->scale - y;
        for (int px = P(win, x0); px < P(win, x1); px++)
        {
            int sx = px * 4 / win->scale - x;
            if (sx >= 0 && sx < width && sy >= 0 && sy < height)
                win->px[py * stride + px] = pixels[sy * width + sx];
        }
    }
}

void vui_frame(vui_window *win, int x, int y, int width, int height, uint32_t colour)
{
    vui_fill(win, x, y, width, 1, colour);
    vui_fill(win, x, y + height - 1, width, 1, colour);
    vui_fill(win, x, y, 1, height, colour);
    vui_fill(win, x + width - 1, y, 1, height, colour);
}

// ---- text ----
// M39a: UTF-8 text shaped by HarfBuzz and drawn by FreeType: Noto Sans first, then DejaVu Sans and the other Noto fonts of
// /usr/share/fonts/noto for what it lacks (a character takes the first font that has it, marks stay with the
// character before them); FriBidi orders right-to-left runs (Arabic, Hebrew) for display. Glyphs are rendered at the
// window's scale, so text is sharp at 150 % too, and at a quarter of a pixel, so the gaps between letters are even. Without any font file, the 8x16 bitmap font (ASCII only).
// UI.md's text styles (VUI_STRONG...) are sizes of the same font, the strong ones with their outlines a third of a pixel
// thicker, and DejaVu Sans Mono, whose characters are a whole number of pixels wide so that columns line up.
// shortcut: no kerning across font changes, a line's direction from its first strong character, and the layout cache
// holds 128 lines; a caret inside right-to-left text sits where the logical prefix ends

#define FALLBACK_DIR "/usr/share/fonts/noto"
#define FONT_NAME "NotoSans-Regular.ttf" // in there
#define SYMBOL_FILE "/usr/share/fonts/DejaVuSans.ttf" // what Noto Sans lacks; the UI's font where the Noto port is not installed
#define MONO_FILE "/usr/share/fonts/DejaVuSansMono.ttf"
#define MAX_FACES 13
static const struct { int em, baseline, h; bool strong; } styles[] = { // pixels at 100 %, in a line of h
    [VUI_NORMAL] = { THEME_FONT_UI, 12, VUI_FONT_H, false }, [VUI_STRONG] = { THEME_FONT_UI, 12, VUI_FONT_H, true }, [VUI_SMALL] = { THEME_FONT_SMALL, 12, VUI_FONT_H, false },
    [VUI_HEADING] = { THEME_FONT_HEADING, 20, 26, true }, [VUI_MONO] = { THEME_FONT_UI, 12, VUI_FONT_H, false },
    [VUI_CLOCK] = { THEME_FONT_CLOCK, 43, 54, false }, [VUI_TITLE] = { 15, 18, 26, true }, [VUI_KEYCAP] = { THEME_FONT_HEADING, 20, 26, false } };
#define SIZE(style, scale) ((style) << 4 | (scale)) // what the caches key on

static FT_Library ft;
static FT_Face faces[MAX_FACES];
static hb_font_t *hb_fonts[MAX_FACES];
static int face_em[MAX_FACES];   // the pixel size each is set to
static int nfaces, mono_face = -1;
static int font_state;         // 0 not tried, 1 loaded, -1 none

static int face_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void add_face(const char *path)
{
    if (nfaces < MAX_FACES && FT_New_Face(ft, path, 0, &faces[nfaces]) == 0)
        nfaces++;
}

static void size_face(int i, int size)
{
    int em = styles[size >> 4].em * (size & 15) / 4;
    if (face_em[i] == em)
        return;
    face_em[i] = em;
    FT_Set_Pixel_Sizes(faces[i], 0, em);
    if (hb_fonts[i])
        hb_ft_font_changed(hb_fonts[i]);
    else
        hb_fonts[i] = hb_ft_font_create_referenced(faces[i]);
}

static bool font_ready(void)
{
    if (font_state == 0)
    {
        font_state = -1;
        if (FT_Init_FreeType(&ft) == 0)
        {
            add_face(FALLBACK_DIR "/" FONT_NAME);
            add_face(SYMBOL_FILE);
            int before = nfaces;
            add_face(MONO_FILE);
            mono_face = nfaces > before ? before : -1;
            char *names[MAX_FACES];
            int n = 0;
            DIR *d = opendir(FALLBACK_DIR);
            for (struct dirent *e; d && (e = readdir(d)) && n < MAX_FACES;)
                if (e->d_name[0] != '.' && strcmp(e->d_name, FONT_NAME) != 0)
                    names[n++] = xstrdup(e->d_name);
            if (d)
                closedir(d);
            qsort(names, n, sizeof(names[0]), face_cmp);
            for (int i = 0; i < n; i++)
            {
                char path[PATH_MAX];
                snprintf(path, sizeof(path), FALLBACK_DIR "/%s", names[i]);
                add_face(path);
                free(names[i]);
            }
            if (nfaces > 0)
                font_state = 1;
        }
    }
    return font_state > 0;
}

// the code point at s and how many bytes it takes; a byte that isn't valid UTF-8 is itself, 1 byte
static int utf8_next(const char *s, int *cp)
{
    unsigned char c = (unsigned char)s[0];
    int n = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
    int v = n <= 0 ? c : c & (0x3F >> n);
    for (int i = 1; i <= n; i++)
    {
        if (((unsigned char)s[i] & 0xC0) != 0x80)
            n = -1;
        else
            v = v << 6 | ((unsigned char)s[i] & 0x3F);
    }
    if (n < 0 || v > 0x10FFFF)
    {
        *cp = c;
        return 1;
    }
    *cp = v;
    return n + 1;
}

// ---- rendered glyphs: by face, glyph, size and place in the pixel ----
struct glyph {
    int face, id, size;
    int quarter; // of a pixel, how far right of the pen's one it starts (0-3)
    int w, h, left, top; // the bitmap and where it goes from the pen (physical pixels)
    unsigned char *alpha;
    bool filled;
};
#define GLYPHS 1024
static struct glyph glyphs[GLYPHS];

static struct glyph *glyph_get(int face, int id, int size, int quarter)
{
    struct glyph *g = &glyphs[((unsigned)id * 31 + (unsigned)face * 7 + (unsigned)size + (unsigned)quarter * 257) % GLYPHS];
    if (g->filled && g->face == face && g->id == id && g->size == size && g->quarter == quarter)
        return g;
    free(g->alpha);
    *g = (struct glyph){ .face = face, .id = id, .size = size, .quarter = quarter, .filled = true };
    size_face(face, size);
    if (FT_Load_Glyph(faces[face], id, FT_LOAD_TARGET_LIGHT) != 0)
        return g;
    if (styles[size >> 4].strong && faces[face]->glyph->format == FT_GLYPH_FORMAT_OUTLINE)
        FT_Outline_Embolden(&faces[face]->glyph->outline, face_em[face] * 64 / 36);
    if (faces[face]->glyph->format == FT_GLYPH_FORMAT_OUTLINE)
        FT_Outline_Translate(&faces[face]->glyph->outline, quarter * 16, 0);
    if (FT_Render_Glyph(faces[face]->glyph, FT_RENDER_MODE_NORMAL) != 0)
        return g;
    FT_Bitmap *b = &faces[face]->glyph->bitmap;
    g->w = (int)b->width, g->h = (int)b->rows;
    g->left = faces[face]->glyph->bitmap_left, g->top = faces[face]->glyph->bitmap_top;
    if (g->w > 0 && g->h > 0)
    {
        g->alpha = xcalloc((size_t)g->w * g->h);
        for (int r = 0; r < g->h; r++)
            memcpy(g->alpha + r * g->w, b->buffer + r * b->pitch, g->w);
    }
    return g;
}

// ---- layout: a line of text as positioned glyphs, in display order ----
struct placed { int face, id, x, dx, y, byte; }; // 26.6 physical pixels: the pen from the line's start, HarfBuzz's offsets
struct layout {
    char *text;
    int n, size;
    struct placed *g;
    int count;
    int width; // physical pixels
    unsigned age;
};
#define LAYOUTS 128
static struct layout layouts[LAYOUTS];
static unsigned layout_clock;

static int face_for(int cp, int size)
{
    if (size >> 4 == VUI_MONO && mono_face >= 0 && FT_Get_Char_Index(faces[mono_face], cp) != 0)
        return mono_face;
    for (int i = 0; i < nfaces; i++)
        if (FT_Get_Char_Index(faces[i], cp) != 0)
            return i;
    return 0;
}

static void layout_build(struct layout *l, const char *text, int n, int size)
{
    // code points, with the byte each starts at (HarfBuzz clusters)
    FriBidiChar *cps = xcalloc((size_t)(n + 1) * sizeof(*cps));
    int *byte_of = xcalloc((size_t)(n + 1) * sizeof(int));
    int count = 0;
    for (const char *p = text; p < text + n && *p;)
    {
        int cp;
        byte_of[count] = (int)(p - text);
        p += utf8_next(p, &cp);
        cps[count++] = (FriBidiChar)cp;
    }
    // embedding levels (all 0 for left-to-right text: no FriBidi work)
    FriBidiLevel *levels = xcalloc((size_t)(count + 1) * sizeof(*levels));
    bool rtl = false;
    for (int i = 0; i < count && !rtl; i++)
        rtl = FRIBIDI_IS_RTL(fribidi_get_bidi_type(cps[i]));
    if (rtl)
    {
        FriBidiCharType *types = xcalloc((size_t)(count + 1) * sizeof(*types));
        FriBidiBracketType *brackets = xcalloc((size_t)(count + 1) * sizeof(*brackets));
        fribidi_get_bidi_types(cps, count, types);
        fribidi_get_bracket_types(cps, count, types, brackets);
        FriBidiParType dir = FRIBIDI_PAR_ON;
        if (fribidi_get_par_embedding_levels_ex(types, brackets, count, &dir, levels) == 0)
            memset(levels, 0, (size_t)count * sizeof(*levels));
        free(types);
        free(brackets);
    }
    // runs of one level and one font, shaped in logical order
    struct run { int start, len, level, first, nglyphs; } *runs = xcalloc((size_t)(count + 1) * sizeof(*runs));
    int nruns = 0;
    int *font_of = xcalloc((size_t)(count + 1) * sizeof(int));
    for (int i = 0; i < count; i++)
    {
        bool mark = i > 0 && (hb_unicode_general_category(hb_unicode_funcs_get_default(), cps[i]) == HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK
                              || cps[i] == 0x200D || cps[i] == 0x200C);
        font_of[i] = mark ? font_of[i - 1] : face_for((int)cps[i], size);
        if (i == 0 || font_of[i] != font_of[i - 1] || levels[i] != levels[i - 1])
            runs[nruns++] = (struct run){ .start = i, .level = levels[i] };
        runs[nruns - 1].len++;
    }
    l->g = NULL;
    l->count = 0;
    struct placed *all = NULL;
    for (int r = 0; r < nruns; r++)
    {
        hb_buffer_t *buf = hb_buffer_create();
        hb_buffer_add_utf32(buf, cps, count, runs[r].start, runs[r].len);
        hb_buffer_set_direction(buf, runs[r].level & 1 ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
        hb_buffer_guess_segment_properties(buf);
        int f = font_of[runs[r].start];
        size_face(f, size);
        hb_shape(hb_fonts[f], buf, NULL, 0);
        unsigned gn;
        hb_glyph_info_t *info = hb_buffer_get_glyph_infos(buf, &gn);
        hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(buf, &gn);
        all = realloc(all, (size_t)(l->count + gn + 1) * sizeof(*all));
        runs[r].first = l->count;
        runs[r].nglyphs = (int)gn;
        for (unsigned k = 0; k < gn; k++) // x holds the advance until the runs are in display order
            all[l->count++] = (struct placed){ .face = f, .id = (int)info[k].codepoint,
                                               .x = size >> 4 == VUI_MONO ? (pos[k].x_advance + 32) & ~63 : pos[k].x_advance,
                                               .dx = pos[k].x_offset, .y = pos[k].y_offset, .byte = byte_of[info[k].cluster] };
        hb_buffer_destroy(buf);
    }
    // display order of the runs (Unicode's L2: reverse each sequence at a level or above, from the highest level
    // down to the lowest odd one); a right-to-left run's glyphs come from HarfBuzz already left to right
    int *order = xcalloc((size_t)(nruns + 1) * sizeof(int)), maxl = 0, minodd = 255;
    for (int r = 0; r < nruns; r++)
    {
        order[r] = r;
        maxl = imax(maxl, runs[r].level);
        if (runs[r].level & 1)
            minodd = imin(minodd, runs[r].level);
    }
    for (int lv = maxl; lv >= minodd && lv > 0; lv--)
        for (int r = 0; r < nruns;)
        {
            if (runs[order[r]].level < lv)
            {
                r++;
                continue;
            }
            int e = r;
            while (e < nruns && runs[order[e]].level >= lv)
                e++;
            for (int a = r, b = e - 1; a < b; a++, b--)
            {
                int t = order[a];
                order[a] = order[b];
                order[b] = t;
            }
            r = e;
        }
    l->g = xcalloc((size_t)(l->count + 1) * sizeof(*l->g));
    int pen = 0, k = 0;
    for (int r = 0; r < nruns; r++)
        for (int i = 0; i < runs[order[r]].nglyphs; i++)
        {
            struct placed p = all[runs[order[r]].first + i];
            int adv = p.x;
            p.x = pen;
            l->g[k++] = p;
            pen += adv;
        }
    l->width = (pen + 32) >> 6;
    free(order);
    free(all);
    free(runs);
    free(font_of);
    free(levels);
    free(byte_of);
    free(cps);
}

static struct layout *layout_get(const char *text, int n, int size)
{
    struct layout *oldest = &layouts[0];
    for (int i = 0; i < LAYOUTS; i++)
    {
        struct layout *l = &layouts[i];
        if (l->text && l->n == n && l->size == size && memcmp(l->text, text, n) == 0)
        {
            l->age = ++layout_clock;
            return l;
        }
        if (l->age < oldest->age)
            oldest = l;
    }
    free(oldest->text);
    free(oldest->g);
    oldest->text = xcalloc(n + 1);
    memcpy(oldest->text, text, n);
    oldest->n = n;
    oldest->size = size;
    oldest->age = ++layout_clock;
    layout_build(oldest, text, n, size);
    return oldest;
}

// at physical (gx, gy) = the glyph's top left
static void blend_glyph(vui_window *win, int gx, int gy, const struct glyph *g, uint32_t top, uint32_t colour) // from one colour to the other, down
{
    if (g->alpha == NULL)
        return;
    int stride = PW(win);
    int cx0 = P(win, win->cx0), cx1 = P(win, win->cx1), cy0 = P(win, win->cy0), cy1 = P(win, win->cy1);
    for (int r = 0; r < g->h; r++)
    {
        int yy = gy + r;
        if (yy < cy0 || yy >= cy1)
            continue;
        uint32_t ink = top == colour ? colour : mix(top, colour, r * 255 / g->h);
        for (int c = 0; c < g->w; c++)
        {
            int xx = gx + c, a = g->alpha[r * g->w + c];
            if (a == 0 || xx < cx0 || xx >= cx1)
                continue;
            win->px[yy * stride + xx] = mix_text(win->px[yy * stride + xx], ink, a);
        }
    }
}

// n bytes of text at most
void vui_text_as(vui_window *win, int style, int x, int y, const char *text, int n, uint32_t colour)
{
    if (y + styles[style].h <= win->cy0 || y >= win->cy1)
        return;
    n = (int)strnlen(text, n);
    if (font_ready())
    {
        struct layout *l = layout_get(text, n, SIZE(style, win->scale));
        int px0 = P(win, x), base = P(win, y) + P(win, styles[style].baseline);
        for (int i = 0; i < l->count; i++)
        {
            int pen = l->g[i].x + l->g[i].dx + 8, gx = px0 + (pen >> 6); // to the nearest quarter
            if (gx >= P(win, win->cx1))
                break;
            struct glyph *g = glyph_get(l->g[i].face, l->g[i].id, SIZE(style, win->scale), pen >> 4 & 3);
            blend_glyph(win, gx + g->left, base - (l->g[i].y >> 6) - g->top, g, colour, colour);
        }
        return;
    }
    for (const char *p = text; p < text + n;)
    {
        int cp;
        p += utf8_next(p, &cp);
        if (x >= win->cx1)
            break;
        if (x + VUI_FONT_W > win->cx0)
        {
            const uint8_t *glyph = &vel_font8x16[(cp < 256 ? cp : '?') * VUI_FONT_H];
            for (int r = 0; r < VUI_FONT_H; r++)
                for (int b = 0; b < VUI_FONT_W; b++)
                    if (glyph[r] & (0x80 >> b))
                        vui_fill(win, x + b, y + r, 1, 1, colour);
        }
        x += VUI_FONT_W;
    }
}

// the text, cut with an ellipsis if it is wider than width
void vui_text_fit(vui_window *win, int style, int x, int y, const char *text, int width, uint32_t colour)
{
    int n = (int)strlen(text), dots = vui_text_width_as(style, "\u2026", 3);
    if (vui_text_width_as(style, text, n) <= width)
        return vui_text_as(win, style, x, y, text, n, colour);
    int room = width - dots;
    while (n > 0 && vui_text_width_as(style, text, n) > room)
        do n--; while (n > 0 && (text[n] & 0xC0) == 0x80);
    vui_text_as(win, style, x, y, text, n, colour);
    vui_text_as(win, style, x + vui_text_width_as(style, text, n), y, "\u2026", 3, colour);
}

void vui_text_n(vui_window *win, int x, int y, const char *text, int n, uint32_t colour)
{
    vui_text_as(win, VUI_NORMAL, x, y, text, n, colour);
}

void vui_text(vui_window *win, int x, int y, const char *text, uint32_t colour)
{
    vui_text_n(win, x, y, text, (int)strlen(text), colour);
}

// the width of the first n bytes, in logical pixels (laid out at the scale every window has, so the faces keep one size)
static int scale_wanted;
int vui_text_width_as(int style, const char *text, int n)
{
    n = (int)strnlen(text, n);
    if (font_ready())
    {
        int s = scale_wanted ? scale_wanted : 4;
        return (layout_get(text, n, SIZE(style, s))->width * 4 + s / 2) / s;
    }
    int w = 0;
    for (const char *p = text; p < text + n;)
    {
        int cp;
        p += utf8_next(p, &cp);
        w += VUI_FONT_W;
    }
    return w;
}

static int text_width_n(const char *text, int n) { return vui_text_width_as(VUI_NORMAL, text, n); }

int vui_text_width(const char *text)
{
    return text_width_n(text, (int)strlen(text));
}

// M39a: where the character at byte starts on the screen, in logical pixels from the text's left edge: its glyph's left
// in left-to-right text, its right edge in right-to-left text (where a caret before it goes); the end of the text for
// byte = its length
int vui_text_x(const char *text, int byte)
{
    int n = (int)strlen(text);
    if (!font_ready())
        return text_width_n(text, byte);
    int s = scale_wanted ? scale_wanted : 4;
    struct layout *l = layout_get(text, n, SIZE(VUI_NORMAL, s));
    int best = -1;
    for (int i = 0; i < l->count; i++)
        if (l->g[i].byte == byte)
        {
            // a right-to-left glyph: the next glyph in display order starts where this one ends
            bool rtl = i + 1 < l->count ? l->g[i + 1].byte < byte : i > 0 && l->g[i - 1].byte > byte;
            int end = i + 1 < l->count ? l->g[i + 1].x : l->width << 6;
            best = rtl ? end : l->g[i].x;
            break;
        }
    if (best < 0) // the end, or inside a cluster: after the last glyph before it
        return byte >= n ? (l->width * 4 + s / 2) / s : text_width_n(text, byte);
    return ((best >> 6) * 4 + s / 2) / s;
}

// M39a: whether every character has a glyph in one of the fonts
bool vui_text_covered(const char *text)
{
    if (!font_ready())
        return false;
    for (const char *p = text; *p;)
    {
        int cp;
        p += utf8_next(p, &cp);
        bool found = false;
        for (int i = 0; i < nfaces && !found; i++)
            found = FT_Get_Char_Index(faces[i], cp) != 0;
        if (!found)
            return false;
    }
    return true;
}

// ---- the tree ----

static void dirty_rect(vui_window *win, int x, int y, int width, int height)
{
    area_add(win->dirty, &win->ndirty, WM_AREAS, (struct area){ imax(x, 0), imax(y, 0), imin(x + width, win->w), imin(y + height, win->h) });
}

static void dirty_all(vui_window *win)
{
    win->dirty[0] = (struct area){ 0, 0, win->w, win->h };
    win->ndirty = 1;
}

void vui_widget_init(vui_widget *w, vui_widget *parent, const struct vui_ops *ops)
{
    w->ops = ops;
    w->parent = parent;
    w->win = parent->win;
    if (parent->last)
        parent->last->next = w;
    else
        parent->first = w;
    parent->last = w;
    w->win->need_layout = true;
}

static void *new_widget(size_t size, vui_widget *parent, const struct vui_ops *ops)
{
    vui_widget *w = xcalloc(size);
    vui_widget_init(w, parent, ops);
    return w;
}

void vui_measure(vui_widget *w)
{
    w->pw = w->ph = 0;
    if (w->ops->measure)
        w->ops->measure(w, &w->pw, &w->ph);
}

void vui_place(vui_widget *w, int x, int y, int width, int height)
{
    vui_widget *p = w->parent;
    w->x = p && vui_rtl() ? 2 * p->x + p->w - x - width : x; // M63: right to left mirrors each box in its parent
    w->y = y;
    w->w = width;
    w->h = height;
    if (w->ops->layout)
        w->ops->layout(w);
}

void vui_invalidate(vui_widget *w)
{
    if (w->win)
        dirty_rect(w->win, w->x, w->y, w->w, w->h);
}

void vui_invalidate_rect(vui_widget *w, int x, int y, int width, int height)
{
    if (w->win)
        dirty_rect(w->win, x, y, width, height);
}

void vui_changed(vui_widget *w)
{
    int pw = w->pw, ph = w->ph;
    vui_measure(w);
    if (pw != w->pw || ph != w->ph)
        w->win->need_layout = true; // its size changed: everything moves
    else
        vui_invalidate(w);
}

static bool in_tree(vui_widget *root, vui_widget *w)
{
    for (; w; w = w->parent)
        if (w == root)
            return true;
    return false;
}

// frees w, what it owns and everything under it (not the links: the caller has dealt with those)
static void free_tree(vui_widget *w)
{
    while (w->first)
    {
        vui_widget *c = w->first;
        w->first = c->next;
        free_tree(c);
    }
    if (w->ops->destroy)
        w->ops->destroy(w);
    free(w->tip);
    free(w->name);
    free(w);
}

void vui_destroy(vui_widget *w)
{
    vui_window *win = w->win;
    vui_widget *parent = w->parent;
    if (parent == NULL)
        return; // the root goes with the window
    if (win->focus && in_tree(w, win->focus)) win->focus = NULL;
    if (win->hover && in_tree(w, win->hover)) win->hover = NULL;
    if (win->grab && in_tree(w, win->grab)) win->grab = NULL;
    tip_hide(win); // its text may be freed here
    vui_invalidate(w);
    vui_widget **link = &parent->first;
    vui_widget *prev = NULL;
    while (*link != w)
    {
        prev = *link;
        link = &prev->next;
    }
    *link = w->next;
    if (parent->last == w)
        parent->last = prev;
    win->need_layout = true;
    free_tree(w);
}

static void draw_tree(vui_widget *w)
{
    vui_window *win = w->win;
    if ((w->flags & VUI_HIDDEN) || w->x >= win->cx1 || w->x + w->w <= win->cx0 || w->y >= win->cy1 || w->y + w->h <= win->cy0)
        return; // nothing of it is being redrawn
    if (w->ops->draw)
        w->ops->draw(w);
    int c0 = win->cx0, r0 = win->cy0, c1 = win->cx1, r1 = win->cy1;
    if (w->flags & VUI_CLIP) // what is under it is drawn only inside it
    {
        win->cx0 = imax(c0, w->x), win->cy0 = imax(r0, w->y);
        win->cx1 = imin(c1, w->x + w->w), win->cy1 = imin(r1, w->y + w->h);
    }
    for (vui_widget *c = w->first; c; c = c->next)
        draw_tree(c);
    win->cx0 = c0, win->cy0 = r0, win->cx1 = c1, win->cy1 = r1;
}

// the deepest widget holding (x, y)
static vui_widget *hit(vui_widget *w, int x, int y)
{
    if ((w->flags & VUI_HIDDEN) || x < w->x || x >= w->x + w->w || y < w->y || y >= w->y + w->h)
        return NULL;
    for (vui_widget *c = w->first; c; c = c->next)
    {
        vui_widget *r = hit(c, x, y);
        if (r)
            return r;
    }
    return w;
}

static bool inside(vui_widget *w, int x, int y)
{
    return x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h;
}

// ---- focus ----

bool vui_has_focus(vui_widget *w)
{
    return w->win->focus == w && w->win->active;
}

static void path_leave(vui_widget *left);

void vui_focus(vui_widget *w)
{
    vui_window *win = w->win;
    vui_widget *left = win->focus;
    if (win->focus == w || (w->flags & (VUI_FOCUSABLE | VUI_DISABLED)) != VUI_FOCUSABLE)
        return;
    if (win->focus)
        vui_invalidate(win->focus);
    char how = win->focus ? READER_NOW : READER_THEN; // the first focus comes with the window, after its title
    win->focus = w;
    if (left)
        path_leave(left);
    vui_invalidate(w);
    if (win->active)
        say_widget(how, w);
}

// the focusable widgets in tree order: stored in out (when not NULL), counted
static int collect_focusable(vui_widget *w, vui_widget **out, int n)
{
    if (w->flags & VUI_HIDDEN)
        return n;
    if ((w->flags & (VUI_FOCUSABLE | VUI_DISABLED)) == VUI_FOCUSABLE)
    {
        if (out)
            out[n] = w;
        n++;
    }
    for (vui_widget *c = w->first; c; c = c->next)
        n = collect_focusable(c, out, n);
    return n;
}

static void move_focus(vui_window *win, int dir)
{
    int n = collect_focusable(win->root, NULL, 0);
    if (n == 0)
        return;
    vui_widget **list = xcalloc(n * sizeof(*list));
    collect_focusable(win->root, list, 0);
    int at = -1;
    for (int i = 0; i < n; i++)
        if (list[i] == win->focus)
            at = i;
    vui_focus(list[at < 0 ? (dir > 0 ? 0 : n - 1) : (at + dir + n) % n]);
    free(list);
}

// ---- boxes ----

struct box {
    vui_widget base;
    bool horizontal;
    int padding, spacing;
    int least_h;
    int colour; // VUI_COLOUR + 1, or 0: the window's
};

static uint32_t colour_at(int offset) { return *(const uint32_t *)((const char *)palette + offset); }

static void box_measure(vui_widget *w, int *pw, int *ph)
{
    struct box *b = (struct box *)w;
    int main = 0, cross = 0, n = 0;
    for (vui_widget *c = w->first; c; c = c->next)
    {
        if (c->flags & VUI_HIDDEN)
            continue;
        n++;
        vui_measure(c);
        main += b->horizontal ? c->pw : c->ph;
        cross = imax(cross, b->horizontal ? c->ph : c->pw);
    }
    main += (n > 1 ? n - 1 : 0) * b->spacing + 2 * b->padding;
    cross += 2 * b->padding;
    *pw = b->horizontal ? main : cross;
    *ph = imax(b->horizontal ? cross : main, b->least_h);
}

static void box_layout(vui_widget *w)
{
    struct box *b = (struct box *)w;
    int inner_w = w->w - 2 * b->padding, inner_h = w->h - 2 * b->padding;
    int total = 0, n = 0, expanders = 0;
    for (vui_widget *c = w->first; c; c = c->next)
    {
        if (c->flags & VUI_HIDDEN)
            continue;
        n++;
        total += b->horizontal ? c->pw : c->ph;
        expanders += (c->flags & VUI_EXPAND) != 0;
    }
    total += (n > 1 ? n - 1 : 0) * b->spacing;
    int extra = (b->horizontal ? inner_w : inner_h) - total;
    int pos = (b->horizontal ? w->x : w->y) + b->padding, seen = 0;
    for (vui_widget *c = w->first; c; c = c->next)
    {
        if (c->flags & VUI_HIDDEN)
            continue;
        int size = b->horizontal ? c->pw : c->ph;
        if ((c->flags & VUI_EXPAND) && extra > 0)
            size += extra / expanders + (seen++ < extra % expanders);
        else if (c->flags & VUI_EXPAND) // less room than they asked for: what can grow gets smaller, and the rest stays in the window
            size = imax(size + extra / expanders, imin(size, 48));
        if (b->horizontal)
            vui_place(c, pos, w->y + b->padding, size, inner_h);
        else
            vui_place(c, w->x + b->padding, pos, inner_w, size);
        pos += size + b->spacing;
    }
}

// ---- the desktop's wallpaper: `wallpaper-image` in the settings, else `wallpaper`, else the theme's colour ----
static uint32_t *wall;      // in physical pixels, as big as the window, or NULL
static int wall_w, wall_h;  // the size it was read for; 0: it is to be read
static char wall_path[128];
static int wall_colour;     // -1: the theme's

static void wall_settings(void)
{
    char path[sizeof(wall_path)], hex[16];
    unsigned colour;
    vel_setting("wallpaper-image", path, sizeof(path), "");
    if (strcmp(path, wall_path) != 0)
        strcpy(wall_path, path), wall_w = 0;
    vel_setting("wallpaper", hex, sizeof(hex), "");
    wall_colour = sscanf(hex, "%x", &colour) == 1 ? (int)(colour & 0xFFFFFF) : -1;
}

static void wall_draw(vui_window *win)
{
    int w = PW(win), h = P(win, win->h);
    if (w != wall_w || h != wall_h)
    {
        free(wall);
        wall = wall_path[0] ? picture_cover(wall_path, w, h) : NULL;
        wall_w = w, wall_h = h;
    }
    if (wall == NULL)
        vui_fill(win, 0, 0, win->w, win->h, wall_colour >= 0 ? (uint32_t)wall_colour : palette->desktop);
    int x0 = P(win, win->cx0), x1 = P(win, imin(win->cx1, win->w));
    for (int y = P(win, win->cy0); wall && x0 < x1 && y < P(win, imin(win->cy1, win->h)); y++)
        memcpy(&win->px[y * w + x0], &wall[y * w + x0], (size_t)(x1 - x0) * 4);
}

// ---- glass: what the panel, the dock and the dialogs have behind them ----
#define GLASS_TINT(win) ((win)->glass == GLASS_FULL ? 170 : 192) // of 255: on any wallpaper TEXT (in a full window TEXT_STRONG) keeps a contrast of 4.5 to 1
static int screen_size[2]; // in physical pixels

static void soften(uint32_t *px, int w, int h) // each pixel takes half of its two neighbours', along the rows and then the columns
{
    for (int pass = 0; pass < 6; pass++)
    {
        int step = pass % 2 ? w : 1, lines = pass % 2 ? w : h, n = pass % 2 ? h : w;
        for (int l = 0; l < lines; l++)
        {
            uint32_t *p = px + (size_t)l * (pass % 2 ? 1 : w), before = p[0];
            for (int i = 0; i < n; i++, p += step)
            {
                uint32_t here = p[0];
                p[0] = mix(here, mix(before, i + 1 < n ? p[step] : here, 128), 128);
                before = here;
            }
        }
    }
}

static void glass_make(vui_window *win, int w, int h)
{
    static char path[sizeof(wall_path)]; // what small was read from
    static uint32_t *small; // the wallpaper in a few pixels: scaled up it is a blur for next to nothing
    static int small_w, small_h;
    if (strcmp(path, wall_path) != 0)
    {
        free(small);
        small = picture_read(wall_path, 48, &small_w, &small_h);
        if (small)
            soften(small, small_w, small_h); // else its pixels show as blocks on a whole screen
        strcpy(path, wall_path);
    }
    int y = win->glass == GLASS_CARD ? (screen_size[1] - h) / 2 : win->glass != GLASS_BOTTOM ? 0 : screen_size[1] - h - P(win, 11); // as wm's place_dock has it
    free(win->glass_px);
    win->glass_px = small && path[0] ? picture_part(small, small_w, small_h, screen_size[0], screen_size[1], (screen_size[0] - w) / 2, y, w, h) : NULL;
    for (size_t i = 0; win->glass_px && i < (size_t)w * h; i++)
        win->glass_px[i] = mix(win->glass_px[i], palette->chrome, GLASS_TINT(win));
    win->glass_w = w, win->glass_h = h;
}

static void glass_draw(vui_window *win)
{
    int w = PW(win), h = P(win, win->h);
    if (palette == &vel_theme_contrast)
        return vui_fill(win, 0, 0, win->w, win->h, palette->chrome);
    if (w != win->glass_w || h != win->glass_h)
        glass_make(win, w, h);
    if (win->glass_px == NULL)
        vui_fill(win, 0, 0, win->w, win->h, mix(wall_colour >= 0 ? (uint32_t)wall_colour : palette->desktop, palette->chrome, GLASS_TINT(win)));
    int x0 = P(win, win->cx0), x1 = P(win, imin(win->cx1, win->w));
    for (int y = P(win, win->cy0); win->glass_px && x0 < x1 && y < P(win, imin(win->cy1, win->h)); y++)
        memcpy(&win->px[y * w + x0], &win->glass_px[y * w + x0], (size_t)(x1 - x0) * 4);
}

static void box_draw(vui_widget *w)
{
    if (w->win->glass)
    {
        if (w == w->win->root)
            glass_draw(w->win);
        return;
    }
    if (w->win->desk_h && w == w->win->root)
        return wall_draw(w->win);
    int c = ((struct box *)w)->colour;
    vui_fill(w->win, w->x, w->y, w->w, w->h, c ? colour_at(c - 1) : vui_theme.bg);
}

static const struct vui_ops box_ops = { box_measure, box_layout, box_draw, NULL, NULL };

static vui_widget *make_box(vui_widget *parent, bool horizontal)
{
    struct box *b = new_widget(sizeof(*b), parent, &box_ops);
    b->horizontal = horizontal;
    b->padding = 8;
    b->spacing = 6;
    return &b->base;
}

vui_widget *vui_vbox(vui_widget *parent) { return make_box(parent, false); }
vui_widget *vui_hbox(vui_widget *parent) { return make_box(parent, true); }

void vui_box_set(vui_widget *box, int padding, int spacing)
{
    struct box *b = (struct box *)box;
    b->padding = padding;
    b->spacing = spacing;
    box->win->need_layout = true;
}

void vui_box_least(vui_widget *box, int height) { ((struct box *)box)->least_h = height; }

void vui_box_colour(vui_widget *box, int colour)
{
    ((struct box *)box)->colour = colour + 1;
    vui_invalidate(box);
}

void vui_expand(vui_widget *w)
{
    w->flags |= VUI_EXPAND;
    w->win->need_layout = true;
}

vui_widget *vui_root(vui_window *win)
{
    return win->content ? win->content : win->root;
}

// ---- the toolbar: a window's title bar with the program's own buttons (toolbar.h) ----
static bool is_tool(const vui_widget *w); // a button with an icon
static void fill_round(vui_window *win, int x, int y, int w, int h, int r, uint32_t colour);

static void toolbar_draw(vui_widget *w)
{
    vui_window *win = w->win;
    vui_fill(win, w->x, w->y, w->w, w->h, palette->window);
    if (win->side)
        vui_fill(win, win->side->x, w->y, win->side->w, w->h, palette->title_unfocused);
    if (palette == &vel_theme_contrast)
        vui_fill(win, w->x, w->y + w->h - 1, w->w, 1, palette->title_line);
    for (vui_widget *c = w->first, *to; c; c = c->next) // the icons that are side by side share a face
    {
        if (!is_tool(c) || c->flags & VUI_HIDDEN)
            continue;
        int x0 = c->x, x1 = c->x + c->w;
        for (to = c->next; to && (is_tool(to) || to->flags & VUI_HIDDEN); to = to->next)
            if (!(to->flags & VUI_HIDDEN))
                x0 = imin(x0, to->x), x1 = imax(x1, to->x + to->w), c = to;
        fill_round(win, x0, c->y, x1 - x0, c->h, c->h / 2, palette->title_focused);
    }
}

static void toolbar_lead_measure(vui_widget *w, int *pw, int *ph) // wm's controls, and the sidebar's width
{
    vui_widget *side = w->win->side;
    if (side && !vui_rtl())
        vui_measure(side);
    *pw = imax(TOOLBAR_LEAD, side && !vui_rtl() ? side->pw + 6 : 0) - 2 * 6;
    *ph = 0;
}

static void toolbar_title_measure(vui_widget *w, int *pw, int *ph)
{
    *pw = imin(vui_text_width_as(VUI_STRONG, w->win->title, 99), 240);
    *ph = VUI_FONT_H;
}

static void toolbar_title_draw(vui_widget *w)
{
    vui_text_fit(w->win, VUI_STRONG, w->x, w->y + (w->h - VUI_FONT_H) / 2, w->win->title, w->w, w->win->active ? palette->text_strong : palette->text_muted);
}

vui_widget *vui_toolbar(vui_window *win)
{
    static const struct vui_ops ops = { box_measure, box_layout, toolbar_draw, NULL, NULL }, lead_ops = { .measure = toolbar_lead_measure };
    wm_window_send(&win->wm, WM_REQ_POPUP, TOOLBAR_WINDOW, NULL);
    vui_box_set(win->root, 0, 0);
    win->toolbar = vui_hbox(win->root);
    win->toolbar->ops = &ops;
    vui_box_set(win->toolbar, 6, 6);
    vui_box_least(win->toolbar, TOOLBAR_H);
    new_widget(sizeof(vui_widget), win->toolbar, &lead_ops);
    win->content = vui_vbox(win->root);
    vui_expand(win->content);
    return win->toolbar;
}

void vui_toolbar_title(vui_widget *toolbar)
{
    static const struct vui_ops ops = { toolbar_title_measure, NULL, toolbar_title_draw, NULL, NULL };
    vui_expand(new_widget(sizeof(vui_widget), toolbar, &ops));
}

static bool toolbar_empty_at(vui_window *win, const vui_widget *under, int y) // nothing of the program's takes a press there
{
    return win->toolbar && y >= 0 && y < win->toolbar->h && under && !under->ops->event;
}

// ---- label ----

struct label {
    vui_widget base;
    char *text;
    int style, colour; // VUI_COLOUR + 1, or 0: text
    bool centred;
};

// a line per \n (M37e)
static void label_measure(vui_widget *w, int *pw, int *ph)
{
    *pw = 0;
    *ph = 0;
    for (const char *s = ((struct label *)w)->text;; s++)
    {
        int n = (int)strcspn(s, "\n");
        *pw = imax(*pw, vui_text_width_as(((struct label *)w)->style, s, n));
        *ph += styles[((struct label *)w)->style].h + (*ph ? 2 : 0);
        if (s[n] == '\0')
            break;
        s += n;
    }
}

static void label_draw(vui_widget *w)
{
    struct label *l = (struct label *)w;
    int y = w->y + imax(w->h - w->ph, 0) / 2; // in the middle of a higher row
    for (const char *s = l->text;; s++, y += styles[l->style].h + 2)
    {
        int n = (int)strcspn(s, "\n");
        int rest = l->centred || vui_rtl() ? w->w - vui_text_width_as(l->style, s, n) : 0;
        vui_text_as(w->win, l->style, w->x + (l->centred ? rest / 2 : rest), y, s, n,
                    l->colour ? colour_at(l->colour - 1) : vui_theme.fg);
        if (s[n] == '\0')
            break;
        s += n;
    }
}

static void label_destroy(vui_widget *w)
{
    free(((struct label *)w)->text);
}

static const struct vui_ops label_ops = { label_measure, NULL, label_draw, NULL, label_destroy };

vui_widget *vui_label(vui_widget *parent, const char *text)
{
    struct label *l = new_widget(sizeof(*l), parent, &label_ops);
    l->text = xstrdup(text);
    return &l->base;
}

void vui_label_look(vui_widget *label, int style, int colour)
{
    ((struct label *)label)->style = style;
    ((struct label *)label)->colour = colour + 1;
    vui_changed(label);
}

void vui_label_centre(vui_widget *label) { ((struct label *)label)->centred = true; }

void vui_wrap(char *out, size_t size, const char *s, int style, int width)
{
    size_t n = 0, line = 0, space = 0; // where the line begins, and its last space
    for (; *s && n + 1 < size; s++)
    {
        out[n++] = *s;
        if (*s == '\n')
            line = n, space = 0;
        else if (*s == ' ')
            space = n;
        else if (vui_text_width_as(style, out + line, (int)(n - line)) > width && ((unsigned char)s[1] & 0xC0) != 0x80)
        {
            if (space)
                out[space - 1] = '\n', line = space, space = 0;
            else if (n + 1 < size)
                out[n++] = '\n', line = n; // one long word: an address
        }
    }
    out[n] = '\0';
}

// a 1 px line across a vertical box, or a gap in a box
struct line { vui_widget base; int size, colour; }; // colour -1: a gap
static void line_measure(vui_widget *w, int *pw, int *ph) { *pw = *ph = ((struct line *)w)->size; }
static void line_draw(vui_widget *w)
{
    if (((struct line *)w)->colour >= 0)
        vui_fill(w->win, w->x, w->y, w->w, w->h, colour_at(((struct line *)w)->colour));
}
static const struct vui_ops line_ops = { line_measure, NULL, line_draw, NULL, NULL };

vui_widget *vui_line(vui_widget *parent, int colour)
{
    struct line *l = new_widget(sizeof(*l), parent, &line_ops);
    l->size = 1;
    l->colour = colour;
    return &l->base;
}

vui_widget *vui_gap(vui_widget *parent, int size)
{
    struct line *l = new_widget(sizeof(*l), parent, &line_ops);
    l->size = size;
    l->colour = -1;
    return &l->base;
}

void vui_label_set_text(vui_widget *label, const char *text)
{
    struct label *l = (struct label *)label;
    free(l->text);
    l->text = xstrdup(text);
    vui_changed(label);
    if (now_ms() - label->win->key_ms < 3000 && text[strspn(text, " ")]) // an answer to the user, not a clock
        say_widget(READER_THEN, label);
}

// a rectangle with corners of radius r, blended with what is under them (round.h)
static void fill_round(vui_window *win, int x, int y, int w, int h, int r, uint32_t colour)
{
    int x0 = P(win, x), y0 = P(win, y), x1 = P(win, x + w), y1 = P(win, y + h), stride = PW(win);
    r = imin(imin(P(win, r), 128), imin(x1 - x0, y1 - y0) / 2);
    const unsigned char *m = r > 0 ? corner_mask(r) : NULL;
    int cx0 = imax(x0, P(win, win->cx0)), cx1 = imin(x1, P(win, win->cx1)), cy1 = imin(y1, P(win, win->cy1));
    for (int yy = imax(y0, P(win, win->cy0)); yy < cy1; yy++)
    {
        int row = imin(yy - y0, y1 - 1 - yy); // from the nearest edge
        for (int xx = cx0; xx < cx1; xx++)
        {
            int col = imin(xx - x0, x1 - 1 - xx);
            uint32_t *d = &win->px[yy * stride + xx];
            *d = row < r && col < r ? mix(*d, colour, m[row * r + col]) : colour;
        }
    }
}

// fill_round with a 1 px outline when `ring` differs from the face
static void fill_round_ring(vui_window *win, int x, int y, int w, int h, int r, uint32_t face, uint32_t ring)
{
    if (ring == face)
        return fill_round(win, x, y, w, h, r, face);
    fill_round(win, x, y, w, h, r, ring);
    fill_round(win, x + 1, y + 1, w - 2, h - 2, r - 1, face);
}

void vui_fill_round(vui_window *win, int x, int y, int width, int height, int radius, uint32_t colour)
{
    fill_round(win, x, y, width, height, radius, colour);
}

// ---- icons (icons.h) ----

static float line_dist(float x, float y, float x0, float y0, float x1, float y1) // from (x, y) to the line's nearest point
{
    float dx = x1 - x0, dy = y1 - y0, len = dx * dx + dy * dy, t = len > 0 ? ((x - x0) * dx + (y - y0) * dy) / len : 0;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    return hypotf(x - x0 - t * dx, y - y0 - t * dy);
}

// how far (x, y) on the 24 x 24 grid is from the icon's lines (at most 1 is inside a stroke)
static float icon_dist(const char *path, float x, float y)
{
    float best = 99;
    for (const char *p = path; *p;)
    {
        char what = *p++;
        float a[32];
        int n = 0;
        for (char *end; n < 32; p = end)
        {
            a[n] = strtof(p, &end);
            if (end == p)
                break;
            n++;
        }
        p += strspn(p, " ");
        float d = 99;
        if (what == 'L')
            for (int i = 0; i + 3 < n; i += 2)
                d = fminf(d, line_dist(x, y, a[i], a[i + 1], a[i + 2], a[i + 3]));
        else if (what == 'C')
            d = fabsf(hypotf(x - a[0], y - a[1]) - a[2]);
        else if (what == 'D')
            d = hypotf(x - a[0], y - a[1]) - a[2] + 1;
        else if (what == 'R' || what == 'B')
        {
            float qx = fabsf(x - (a[0] + a[2]) / 2) - (a[2] - a[0]) / 2 + a[4], qy = fabsf(y - (a[1] + a[3]) / 2) - (a[3] - a[1]) / 2 + a[4];
            d = hypotf(fmaxf(qx, 0), fmaxf(qy, 0)) + fminf(fmaxf(qx, qy), 0) - a[4];
            d = what == 'B' ? d + 1 : fabsf(d);
        }
        else if (what == 'A')
        {
            int face = (int)a[3];
            float dx = x - a[0], dy = y - a[1], along = face == 0 ? dx : face == 1 ? dy : face == 2 ? -dx : -dy;
            float across = fabsf(face % 2 ? dx : dy);
            d = across <= along ? fabsf(hypotf(dx, dy) - a[2]) : hypotf(across - a[2] * 0.7071f, along - a[2] * 0.7071f);
        }
        best = fminf(best, d);
    }
    return best;
}

uint32_t *vui_thumbnail(const char *file, int size, int *w, int *h) // size 0: the picture as it is
{
    return picture_read(file, size, w, h);
}

static void blend(vui_window *win, int x, int y, const uint32_t *pixels, int w, int h) // at (x, y) of the screen's pixels
{
    for (int yy = imax(0, P(win, win->cy0) - y); yy < imin(h, P(win, imin(win->cy1, win->h)) - y); yy++)
        for (int xx = imax(0, P(win, win->cx0) - x); xx < imin(w, P(win, imin(win->cx1, win->w)) - x); xx++)
        {
            uint32_t s = pixels[yy * w + xx], *d = &win->px[(y + yy) * PW(win) + x + xx];
            *d = mix(*d, s, s >> 24);
        }
}

void vui_blit_alpha(vui_window *win, int x, int y, const uint32_t *pixels, int width, int height)
{
    blend(win, P(win, x), P(win, y), pixels, width, height);
}

// a bundle's icon (M54a): the image its Info names (icon=, a path in the bundle), kept until the bundle changes
static bool bundle_icon(vui_window *win, const char *bundle, int x, int y, int px)
{
    static struct { char path[256]; int px, w, h; time_t changed; uint32_t *pixels; } kept[32];
    static unsigned next;
    char file[600], line[256], icon[128] = "share/icon.png";
    struct stat st;
    int i = 0;
    snprintf(file, sizeof(file), "%s/Info", bundle);
    if (stat(file, &st) < 0)
        return false;
    while (i < 32 && !(kept[i].px == px && kept[i].changed == st.st_mtime && strcmp(kept[i].path, bundle) == 0))
        i++;
    if (i == 32)
    {
        i = next++ % 32;
        free(kept[i].pixels);
        snprintf(kept[i].path, sizeof(kept[i].path), "%s", bundle);
        kept[i].px = px, kept[i].changed = st.st_mtime;
        FILE *f = fopen(file, "re");
        while (f && fgets(line, sizeof(line), f))
            if (strncmp(line, "icon=", 5) == 0)
                snprintf(icon, sizeof(icon), "%.*s", (int)strcspn(line + 5, "\r\n"), line + 5);
        if (f)
            fclose(f);
        snprintf(file, sizeof(file), "%s/%s", bundle, icon);
        kept[i].pixels = strstr(icon, "..") || stat(file, &st) < 0 ? NULL : vui_thumbnail(file, px, &kept[i].w, &kept[i].h);
    }
    if (kept[i].pixels == NULL)
        return false;
    blend(win, P(win, x) + (px - kept[i].w) / 2, P(win, y) + (px - kept[i].h) / 2, kept[i].pixels, kept[i].w, kept[i].h);
    return true;
}

static bool icon_shaded(vui_window *win, const char *name, int x, int y, int size, uint32_t top, uint32_t colour)
{
    if (name[0] == '/')
        return bundle_icon(win, name, x, y, P(win, size));
    static struct glyph drawn[96]; // id: the icon + 1, size: in pixels
    static unsigned next;
    int id = 0, px = P(win, size);
    for (int i = 0; i < (int)(sizeof(vui_icons) / sizeof(vui_icons[0])) && id == 0; i++)
        id = strcmp(vui_icons[i].name, name) == 0 ? i + 1 : 0;
    if (id == 0 || px <= 0)
        return false;
    struct glyph *g = NULL;
    for (int i = 0; i < 96 && g == NULL; i++)
        if (drawn[i].id == id && drawn[i].size == px)
            g = &drawn[i];
    if (g == NULL)
    {
        g = &drawn[next++ % 96];
        free(g->alpha);
        *g = (struct glyph){ .id = id, .size = px, .w = px, .h = px, .alpha = xcalloc((size_t)px * px) };
        float unit = 24.0f / px;
        for (int i = 0; i < px * px; i++)
        {
            float d = icon_dist(vui_icons[id - 1].path, (i % px + 0.5f) * unit, (i / px + 0.5f) * unit);
            float a = (1 - d) / unit + 0.5f; // a stroke is 1 to each side; an edge pixel is covered in part
            g->alpha[i] = a <= 0 ? 0 : a >= 1 ? 255 : (unsigned char)(a * 255);
        }
    }
    blend_glyph(win, P(win, x), P(win, y), g, top, colour);
    return true;
}

bool vui_icon(vui_window *win, const char *name, int x, int y, int size, uint32_t colour) { return icon_shaded(win, name, x, y, size, colour, colour); }

void vui_app_icon(vui_window *win, const char *name, int x, int y, int size)
{
    bool folder = strcmp(name, "folder") == 0;
    if (palette == &vel_theme_contrast)
    {
        if (!vui_icon(win, folder ? "files" : name, x, y, size, palette->icon))
            vui_icon(win, "app", x, y, size, palette->icon);
        return;
    }
    if (folder)
    {
        vui_icon(win, "folder-back", x, y, size, palette->accent_on);
        vui_icon(win, "folder-front", x, y, size, mix(palette->accent_on, 0xFFFFFF, 80));
        return;
    }
    if (name[0] == '/' && vui_icon(win, name, x, y, size, 0)) // a bundle's own picture
        return;
    int i = (int)(sizeof(vui_icons) / sizeof(vui_icons[0])) - 1, glyph = size * 3 / 5;
    while (i > 0 && strcmp(vui_icons[i].name, name) != 0)
        i--; // the first is "app"
    glyph += (size - glyph) % 2; // in the middle
    uint32_t tile = vui_icons[i].tile ? vui_icons[i].tile : 0x5F6B7C;
    vui_icon(win, "tile", x, y, size, mix(tile, 0xFFFFFF, 130)); // a bright edge at its top, where the next one leaves it
    icon_shaded(win, "tile", x, y + 1, size - 1, mix(tile, 0xFFFFFF, 65), mix(tile, 0, 20));
    vui_icon(win, vui_icons[i].name, x + (size - glyph) / 2, y + (size - glyph) / 2, glyph, 0xFFFFFF);
}

// ---- button ----

struct button {
    vui_widget base;
    char *text;
    const char *icon;  // drawn instead of the text, or NULL
    vui_callback on_click;
    void *ctx;
    bool hot, down, is_default, danger; // danger: what it does can't be undone (vui_confirm)
    int key;           // vui_button_key's colour + 1, or 0
    int least_w;
    char **items;      // a choice (vui_choice): its n items, the chosen one, and its menu while that is open
    int n, selected;
    vui_window *menu;
};

#define KEY_D 44

static int key_height(void) // lower where a keypad of nine rows would not fit between the panel and the dock
{
    const char *size = getenv("WM_SCREEN"), *high = size ? strchr(size, 'x') : NULL;
    return high && atoi(high + 1) * 4 / (scale_wanted ? scale_wanted : 4) < 700 ? 30 : KEY_D;
}
static const struct vui_ops button_ops;

static void button_measure(vui_widget *w, int *pw, int *ph)
{
    struct button *b = (struct button *)w;
    int widest = vui_text_width(b->text);
    for (int i = 0; i < b->n; i++)
        widest = imax(widest, vui_text_width(b->items[i]));
    *pw = b->icon ? 15 + 16 : widest + 24 + (b->items ? 19 : 0); // UI.md: 12 px each side (8 beside an icon)
    *pw = imax(*pw, b->least_w);
    *ph = THEME_FIELD_H;
    if (b->key)
        *pw = KEY_D, *ph = key_height();
}

static bool is_tool(const vui_widget *w) { return w->ops == &button_ops && ((const struct button *)w)->icon; }

static uint32_t edge_of(uint32_t face) { return palette == &vel_theme_contrast ? vui_theme.border : face; } // in high contrast faces are as black as the window

static void button_draw(vui_widget *w)
{
    struct button *b = (struct button *)w;
    bool off = w->flags & VUI_DISABLED, flat = b->icon && w->parent == w->win->toolbar;
    bool light = (b->is_default && !b->down) || b->danger || b->key == VUI_ORANGE + 1; // white on a strong colour
    uint32_t face = b->down && !off ? vui_theme.button_down : b->is_default && !off ? vui_theme.accent_on : b->hot && !off ? vui_theme.button_hot
                    : flat ? palette->title_focused : vui_theme.button;
    uint32_t fg = off ? vui_theme.disabled : light ? 0xFFFFFF : flat && !w->win->active ? palette->text_muted : vui_theme.fg;
    if ((b->key || b->danger) && !off && palette != &vel_theme_contrast)
    {
        face = b->danger ? 0xC93C37 : b->key == VUI_ORANGE + 1 ? 0xD9700F : colour_at(b->key - 1);
        face = b->down ? mix(face, 0, 50) : b->hot ? mix(face, 0xFFFFFF, 25) : face;
    }
    if (flat) // its group's face is there (toolbar_draw)
    {
        if (b->down || b->hot || b->is_default || vui_has_focus(w))
            fill_round_ring(w->win, w->x + 1, w->y + 3, w->w - 2, w->h - 6, (w->h - 6) / 2, face, vui_has_focus(w) ? vui_theme.accent : face);
    }
    else
        fill_round_ring(w->win, w->x, w->y, w->w, w->h, b->items ? THEME_RADIUS_FIELD : w->h / 2, face, vui_has_focus(w) ? vui_theme.accent : edge_of(face));
    if (b->key) // a longer name is smaller
    {
        int style = vui_text_width_as(VUI_KEYCAP, b->text, 99) <= w->w - 10 ? VUI_KEYCAP : VUI_NORMAL, n = (int)strlen(b->text);
        vui_text_as(w->win, style, w->x + (w->w - vui_text_width_as(style, b->text, n)) / 2, w->y + (w->h - styles[style].h) / 2, b->text, n, fg);
        return;
    }
    int ty = w->y + (w->h - VUI_FONT_H) / 2;
    if (b->icon)
    {
        int size = flat ? 17 : 15;
        vui_icon(w->win, b->icon, w->x + (w->w - size) / 2, w->y + (w->h - size) / 2, size, fg);
        return;
    }
    if (b->items) // the text at its start and a chevron at its end
    {
        vui_text(w->win, vui_rtl() ? w->x + w->w - 12 - vui_text_width(b->text) : w->x + 12, ty, b->text, fg);
        vui_icon(w->win, "down", vui_rtl() ? w->x + 10 : w->x + w->w - 23, w->y + (w->h - 13) / 2, 13, palette->text_muted);
        return;
    }
    vui_text(w->win, w->x + (w->w - vui_text_width(b->text)) / 2, ty, b->text, fg);
}

static void choice_open(struct button *b);

static void button_press(struct button *b)
{
    if (b->base.flags & VUI_DISABLED)
        return;
    if (b->items)
        choice_open(b);
    else if (b->on_click)
        b->on_click(&b->base, b->ctx);
}

static int button_event(vui_widget *w, const struct vui_event *e)
{
    struct button *b = (struct button *)w;
    bool hot = inside(w, e->x, e->y);
    switch (e->type)
    {
    case VUI_POINTER_DOWN:
        if (e->button != 0)
            return 0;
        b->down = true;
        b->hot = true;
        vui_invalidate(w);
        return 1;
    case VUI_POINTER_MOVE:
        if (b->hot != hot)
        {
            b->hot = hot;
            vui_invalidate(w);
        }
        return 1;
    case VUI_POINTER_LEAVE:
        b->hot = false;
        vui_invalidate(w);
        return 1;
    case VUI_POINTER_UP:
        if (e->button != 0)
            return 0;
        {
            bool click = b->down && hot;
            b->down = false;
            b->hot = hot;
            vui_invalidate(w);
            if (click)
                button_press(b);
        }
        return 1;
    case VUI_KEY:
        if (e->key == VUI_KEY_ENTER || e->key == VUI_KEY_SPACE)
        {
            button_press(b);
            return 1;
        }
        return 0;
    }
    return 0;
}

static void button_destroy(vui_widget *w)
{
    struct button *b = (struct button *)w;
    if (b->menu)
        menu_dismiss(b->menu);
    for (int i = 0; i < b->n; i++)
        free(b->items[i]);
    free(b->items);
    free(b->text);
}

static const struct vui_ops button_ops = { button_measure, NULL, button_draw, button_event, button_destroy };

vui_widget *vui_button(vui_widget *parent, const char *text, vui_callback on_click, void *ctx)
{
    struct button *b = new_widget(sizeof(*b), parent, &button_ops);
    b->text = xstrdup(text);
    b->on_click = on_click;
    b->ctx = ctx;
    b->base.flags = VUI_FOCUSABLE;
    return &b->base;
}

void vui_button_set_text(vui_widget *button, const char *text)
{
    struct button *b = (struct button *)button;
    free(b->text);
    b->text = xstrdup(text);
    if (b->icon)
        vui_tooltip(button, text);
    vui_changed(button);
}

void vui_button_icon(vui_widget *button, const char *icon)
{
    struct button *b = (struct button *)button;
    b->icon = icon;
    vui_tooltip(button, b->text);
    vui_changed(button);
}

vui_widget *vui_tool(vui_widget *parent, const char *text, const char *icon, vui_callback on_click, void *ctx)
{
    vui_widget *w = vui_button(parent, text, on_click, ctx);
    vui_button_icon(w, icon);
    return w;
}

void vui_enable(vui_widget *button, bool on)
{
    unsigned flags = on ? button->flags & ~VUI_DISABLED : button->flags | VUI_DISABLED;
    if (flags == button->flags)
        return;
    button->flags = flags;
    vui_invalidate(button);
}

void vui_button_key(vui_widget *button, int colour)
{
    ((struct button *)button)->key = colour + 1;
    vui_changed(button);
}

void vui_button_set_default(vui_widget *button)
{
    ((struct button *)button)->is_default = true;
    vui_invalidate(button);
}

// ---- checkbox ----

struct checkbox {
    vui_widget base;
    char *text;
    bool checked;
    vui_callback on_toggle;
    void *ctx;
};

#define TOGGLE_W 30 // UI.md's toggle: 30 x 16, a 12 px knob 2 px in
#define TOGGLE_H 16

static void checkbox_measure(vui_widget *w, int *pw, int *ph)
{
    *pw = vui_text_width(((struct checkbox *)w)->text) + 12 + TOGGLE_W;
    *ph = VUI_FONT_H + 4;
}

static void checkbox_draw(vui_widget *w)
{
    struct checkbox *c = (struct checkbox *)w;
    int tx = vui_rtl() ? w->x : w->x + w->w - TOGGLE_W, ty = w->y + (w->h - TOGGLE_H) / 2;
    uint32_t track = c->checked ? vui_theme.accent_on : vui_theme.border;
    fill_round_ring(w->win, tx, ty, TOGGLE_W, TOGGLE_H, TOGGLE_H / 2, track, vui_has_focus(w) ? vui_theme.accent : edge_of(track));
    int kx = c->checked ? tx + TOGGLE_W - 14 : tx + 2;
    if (c->checked)
        fill_round_ring(w->win, kx, ty + 2, 12, 12, 6, vui_theme.knob, vui_theme.knob_ring);
    else
        fill_round(w->win, kx, ty + 2, 12, 12, 6, vui_theme.icon);
    vui_text(w->win, vui_rtl() ? w->x + w->w - vui_text_width(c->text) : w->x, w->y + (w->h - VUI_FONT_H) / 2, c->text, vui_theme.fg);
}

static void checkbox_toggle(vui_widget *w)
{
    struct checkbox *c = (struct checkbox *)w;
    c->checked = !c->checked;
    vui_invalidate(w);
    say_widget(READER_NOW, w);
    if (c->on_toggle)
        c->on_toggle(w, c->ctx);
}

static int checkbox_event(vui_widget *w, const struct vui_event *e)
{
    if ((e->type == VUI_POINTER_DOWN && e->button == 0) || (e->type == VUI_KEY && e->key == VUI_KEY_SPACE))
    {
        checkbox_toggle(w);
        return 1;
    }
    return 0;
}

static void checkbox_destroy(vui_widget *w)
{
    free(((struct checkbox *)w)->text);
}

static const struct vui_ops checkbox_ops = { checkbox_measure, NULL, checkbox_draw, checkbox_event, checkbox_destroy };

vui_widget *vui_checkbox(vui_widget *parent, const char *text, bool checked, vui_callback on_toggle, void *ctx)
{
    struct checkbox *c = new_widget(sizeof(*c), parent, &checkbox_ops);
    c->text = xstrdup(text);
    c->checked = checked;
    c->on_toggle = on_toggle;
    c->ctx = ctx;
    c->base.flags = VUI_FOCUSABLE;
    return &c->base;
}

bool vui_checkbox_checked(vui_widget *checkbox)
{
    return ((struct checkbox *)checkbox)->checked;
}

void vui_checkbox_set(vui_widget *checkbox, bool checked)
{
    struct checkbox *c = (struct checkbox *)checkbox;
    if (c->checked != checked)
    {
        c->checked = checked;
        vui_invalidate(checkbox);
    }
}

// ---- slider (M37a) ----

struct slider {
    vui_widget base;
    int min, max, value;
    vui_callback on_change;
    void *ctx;
    bool drag;
};

#define THUMB 14 // UI.md: a 14 px thumb on a 4 px track

static void slider_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    *pw = 120;
    *ph = THUMB + 2;
}

static int slider_x(vui_widget *w) // the thumb's left edge
{
    struct slider *s = (struct slider *)w;
    return w->x + (s->max > s->min ? (int)((long)(s->value - s->min) * (w->w - THUMB) / (s->max - s->min)) : 0);
}

static void slider_draw(vui_widget *w)
{
    int tx = slider_x(w), ty = w->y + (w->h - THUMB) / 2, cy = w->y + w->h / 2 - 2;
    fill_round(w->win, w->x, cy, w->w, 4, 2, vui_theme.border);
    fill_round(w->win, w->x, cy, tx - w->x + THUMB / 2, 4, 2, vui_theme.accent);
    fill_round_ring(w->win, tx, ty, THUMB, THUMB, THUMB / 2, vui_theme.knob, vui_has_focus(w) ? vui_theme.accent : vui_theme.knob_ring);
}

static void slider_move(vui_widget *w, int value)
{
    struct slider *s = (struct slider *)w;
    value = imax(s->min, imin(s->max, value));
    if (value == s->value)
        return;
    s->value = value;
    vui_invalidate(w);
    say_widget(READER_NOW, w);
    if (s->on_change)
        s->on_change(w, s->ctx);
}

static int slider_event(vui_widget *w, const struct vui_event *e)
{
    struct slider *s = (struct slider *)w;
    int span = s->max - s->min, step = imax(1, span / 20);
    switch (e->type)
    {
    case VUI_POINTER_DOWN:
        if (e->button != 0)
            return 0;
        s->drag = true;
        /* fall through */
    case VUI_POINTER_MOVE:
        if (s->drag && w->w > THUMB)
            slider_move(w, s->min + (int)(((long)imax(e->x - w->x - THUMB / 2, 0) * span + (w->w - THUMB) / 2) / (w->w - THUMB))); // the nearest
        return 1;
    case VUI_POINTER_UP:
        s->drag = false;
        return 1;
    case VUI_KEY:
        if (e->key == VUI_KEY_LEFT || e->key == VUI_KEY_RIGHT)
        {
            slider_move(w, s->value + (e->key == VUI_KEY_LEFT ? -step : step));
            return 1;
        }
        return 0;
    }
    return 0;
}

static const struct vui_ops slider_ops = { slider_measure, NULL, slider_draw, slider_event, NULL };

vui_widget *vui_slider(vui_widget *parent, int min, int max, int value, vui_callback on_change, void *ctx)
{
    struct slider *s = new_widget(sizeof(*s), parent, &slider_ops);
    s->min = min;
    s->max = max > min ? max : min;
    s->value = imax(s->min, imin(s->max, value));
    s->on_change = on_change;
    s->ctx = ctx;
    s->base.flags = VUI_FOCUSABLE;
    return &s->base;
}

int vui_slider_value(vui_widget *slider)
{
    return ((struct slider *)slider)->value;
}

void vui_slider_set(vui_widget *slider, int value)
{
    struct slider *s = (struct slider *)slider;
    s->value = imax(s->min, imin(s->max, value));
    vui_invalidate(slider);
}

// ---- clipboard ----
// A text clipboard shared by the user's programs: the file /tmp/clipboard-<uid>, at most 64 KiB.
// shortcut: no notification when it changes, and anyone who can read the user's files sees it

#define CLIP_MAX 65536

static void clip_path(char *path, size_t n)
{
    snprintf(path, n, "/tmp/clipboard-%d", (int)getuid());
}

void vui_clipboard_set(const char *text)
{
    char path[64];
    clip_path(path, sizeof(path));
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return;
    size_t n = strlen(text);
    if (write(fd, text, n < CLIP_MAX ? n : CLIP_MAX) < 0)
        n = 0;
    close(fd);
}

char *vui_clipboard_get(void)
{
    char path[64];
    clip_path(path, sizeof(path));
    int fd = open(path, O_RDONLY);
    char *text = xcalloc(CLIP_MAX + 1);
    long n = fd >= 0 ? read(fd, text, CLIP_MAX) : 0;
    if (fd >= 0)
        close(fd);
    if (n <= 0)
        text[0] = '\0';
    return text;
}

// ---- textbox ----

#define TB_UNDO 32

struct textbox {
    vui_widget base;
    char *buf;               // len characters, NUL-terminated, cap bytes
    int len, cap, cur, anchor, scroll, columns; // the selection is between anchor and cur
    bool password, dragging;
    vui_callback on_enter, on_change;
    void *enter_ctx, *change_ctx;
    char *placeholder;       // shown while it is empty
    bool search;             // starts with a search icon
    struct tb_step { char *text; int cur; } undo[TB_UNDO], redo[TB_UNDO]; // whole copies: a field is short
    int nundo, nredo;
    int run, run_at;         // typing (1) or erasing (-1) that goes on at run_at is one step
};

#define FIELD_PAD 4
#define TEXT_PAD 8 // UI.md's text field: 8 px each side

// the text's bytes: boundaries between characters (UTF-8; a byte that isn't valid is a character)
static int tb_next(struct textbox *t, int i)
{
    int cp;
    return i >= t->len ? t->len : imin(i + utf8_next(t->buf + i, &cp), t->len);
}

static int tb_prev(struct textbox *t, int i)
{
    if (i > 0)
        i--;
    while (i > 0 && ((unsigned char)t->buf[i] & 0xC0) == 0x80)
        i--;
    return i;
}

// the width of the character at byte i
static int tb_adv(struct textbox *t, int i)
{
    return t->password ? text_width_n("*", 1) : text_width_n(t->buf + i, tb_next(t, i) - i);
}

static int tb_width(struct textbox *t, int from, int to)
{
    int w = 0;
    for (int i = from; i < to; i = tb_next(t, i))
        w += tb_adv(t, i);
    return w;
}

static int tb_lead(const struct textbox *t) { return t->search ? 18 : 0; }

// where the visible text starts, from the box's left: right to left, a text that fits is at the right
static int textbox_start(vui_widget *w)
{
    struct textbox *t = (struct textbox *)w;
    int room = w->w - 2 * TEXT_PAD - 2 - tb_lead(t) - tb_width(t, t->scroll, t->len);
    return TEXT_PAD + (vui_rtl() ? (t->scroll == 0 && room > 0 ? room : 0) : tb_lead(t));
}

static void textbox_scroll(vui_widget *w)
{
    struct textbox *t = (struct textbox *)w;
    if (w->w == 0)
        return; // not laid out yet: layout scrolls
    int inner = w->w - 2 * TEXT_PAD - 2 - tb_lead(t); // room for the cursor
    if (t->cur < t->scroll)
        t->scroll = t->cur;
    while (t->scroll < t->cur && tb_width(t, t->scroll, t->cur) > inner)
        t->scroll = tb_next(t, t->scroll);
}

static void textbox_measure(vui_widget *w, int *pw, int *ph)
{
    *pw = ((struct textbox *)w)->columns * VUI_FONT_W + 2 * TEXT_PAD;
    *ph = THEME_FIELD_H;
}

static void textbox_layout(vui_widget *w)
{
    textbox_scroll(w);
}

static void caret_report(vui_window *win, int x, int y, int h) // M39b: wm puts the input method's candidates under it
{
    int s = win->scale, v[3] = { x * s / 4, y * s / 4, h * s / 4 };
    if (memcmp(v, win->caret_sent, sizeof(v)) == 0)
        return;
    memcpy(win->caret_sent, v, sizeof(v));
    struct wm_request r = { .type = WM_REQ_CARET, .width = (uint32_t)v[0], .height = (uint32_t)v[1], .y0 = (uint32_t)v[2] };
    if (write(win->wm.requests, &r, sizeof(r)) < 0)
        win->caret_sent[2] = -1;
}

static void textbox_draw(vui_widget *w)
{
    struct textbox *t = (struct textbox *)w;
    fill_round_ring(w->win, w->x, w->y, w->w, w->h, THEME_RADIUS_FIELD, vui_theme.field, vui_has_focus(w) ? vui_theme.accent : vui_theme.field);
    int x0 = w->x + textbox_start(w), y = w->y + (w->h - VUI_FONT_H) / 2, x = x0, right = w->x + w->w - TEXT_PAD;
    if (t->search)
        vui_icon(w->win, "search", vui_rtl() ? w->x + w->w - TEXT_PAD - 12 : w->x + TEXT_PAD, w->y + (w->h - 12) / 2, 12, palette->text_muted);
    if (t->len == 0 && t->placeholder && !(vui_has_focus(w) && w->win->preedit[0]))
        vui_text(w->win, vui_rtl() ? x0 - vui_text_width(t->placeholder) : x0, y, t->placeholder, palette->text_muted);
    int lo = imin(t->anchor, t->cur), hi = imax(t->anchor, t->cur);
    // M39a: the visible text is shaped as one line (Arabic joins, right-to-left runs are ordered); a password is stars
    char *shown = t->buf + t->scroll;
    if (t->password)
    {
        int n = 0;
        for (int i = t->scroll; i < t->len; i = tb_next(t, i))
            n++;
        shown = xcalloc(n + 1);
        memset(shown, '*', n);
    }
    (void)x;
    for (int i = lo; i < hi; i = tb_next(t, i)) // the selection, a character at a time: in display order it may not be one piece
    {
        if (i < t->scroll)
            continue;
        int a = t->password ? tb_width(t, t->scroll, i) : vui_text_x(shown, i - t->scroll);
        int b = t->password ? a + tb_adv(t, i) : vui_text_x(shown, tb_next(t, i) - t->scroll);
        vui_fill(w->win, x0 + imin(a, b), y, abs(b - a) ? abs(b - a) : tb_adv(t, i), VUI_FONT_H, mix_text(vui_theme.field, vui_theme.accent, 90)); // text reads on it
    }
    // M39b: the input method's pre-edit text at the caret, underlined, with the caret after it
    const char *pre = vui_has_focus(w) && !t->password ? w->win->preedit : "";
    int at = t->cur - t->scroll, plen = (int)strlen(pre);
    char *drawn = shown;
    if (plen > 0 && at >= 0)
    {
        size_t n = strlen(shown);
        drawn = xcalloc(n + plen + 1);
        memcpy(drawn, shown, at);
        memcpy(drawn + at, pre, plen);
        memcpy(drawn + at + plen, shown + at, n - at + 1);
    }
    int clip = w->win->cx1; // the text stops at the field's padding
    w->win->cx1 = imin(clip, right);
    vui_text(w->win, x0, y, drawn, vui_theme.field_fg);
    if (drawn != shown)
    {
        int a = vui_text_x(drawn, at), b = vui_text_x(drawn, at + plen);
        vui_fill(w->win, x0 + imin(a, b), y + VUI_FONT_H - 1, abs(b - a), 1, vui_theme.field_fg);
    }
    w->win->cx1 = clip;
    if (vui_has_focus(w))
    {
        int cx = x0 + (t->password ? tb_width(t, t->scroll, t->cur) : vui_text_x(drawn, at + (drawn != shown ? plen : 0)));
        vui_fill(w->win, cx, y, 1, VUI_FONT_H, vui_theme.field_fg);
        caret_report(w->win, cx, y, VUI_FONT_H);
    }
    if (drawn != shown)
        free(drawn);
    if (t->password)
        free(shown);
}

static void textbox_edited(vui_widget *w)
{
    struct textbox *t = (struct textbox *)w;
    textbox_scroll(w);
    vui_invalidate(w);
    if (t->on_change)
        t->on_change(w, t->change_ctx);
}

static void textbox_grow(struct textbox *t, int extra)
{
    if (t->len + extra + 1 <= t->cap)
        return;
    int cap = imax(t->cap * 2, t->len + extra + 16);
    char *bigger = realloc(t->buf, cap);
    if (bigger == NULL)
        abort();
    t->buf = bigger;
    t->cap = cap;
}

static void textbox_delete(struct textbox *t, int from, int to) // bytes [from, to)
{
    memmove(t->buf + from, t->buf + to, t->len - to + 1);
    t->len -= to - from;
    t->cur = t->anchor = from;
}

// removes the selection; true if there was one
static bool textbox_cut(struct textbox *t)
{
    int lo = imin(t->anchor, t->cur), hi = imax(t->anchor, t->cur);
    if (lo == hi)
        return false;
    textbox_delete(t, lo, hi);
    return true;
}

static void textbox_insert(struct textbox *t, const char *text, int n)
{
    textbox_grow(t, n);
    memmove(t->buf + t->cur + n, t->buf + t->cur, t->len - t->cur + 1);
    memcpy(t->buf + t->cur, text, n);
    t->cur += n;
    t->anchor = t->cur;
    t->len += n;
}

static int textbox_column(vui_widget *w, int x) // the nearest gap between characters
{
    struct textbox *t = (struct textbox *)w;
    int at = x - w->x - textbox_start(w), acc = 0, i = t->scroll;
    for (; i < t->len; i = tb_next(t, i))
    {
        int adv = tb_adv(t, i);
        if (at < acc + adv / 2)
            break;
        acc += adv;
    }
    return i;
}

static int textbox_input(vui_widget *w, const struct vui_event *e)
{
    struct textbox *t = (struct textbox *)w;
    if (e->type == VUI_POINTER_DOWN && e->button == 0)
    {
        t->cur = textbox_column(w, e->x);
        if (!(e->mods & VUI_SHIFT))
            t->anchor = t->cur;
        t->dragging = e->clicks != 2;
        if (e->clicks == 2) // the word there; all of a password, whose words are nobody's business
        {
            size_t from = 0, to = t->len;
            if (!t->password)
                word_around(t->buf, t->len, t->cur, &from, &to);
            t->anchor = (int)from;
            t->cur = (int)to;
        }
        textbox_scroll(w);
        vui_invalidate(w);
        return 1;
    }
    if (e->type == VUI_POINTER_MOVE && t->dragging)
    {
        t->cur = textbox_column(w, e->x);
        textbox_scroll(w);
        vui_invalidate(w);
        return 1;
    }
    if (e->type == VUI_POINTER_UP)
        t->dragging = false;
    if (e->type != VUI_KEY)
        return 0;
    if ((e->mods & VUI_CTRL) && (e->ch == 'a' || e->ch == 'c' || e->ch == 'x' || e->ch == 'v'))
    {
        if (e->ch == 'a')
        {
            t->anchor = 0;
            t->cur = t->len;
            vui_invalidate(w);
        }
        else if (e->ch == 'v')
        {
            char *clip = vui_clipboard_get();
            char *line = clip;
            for (; *line; line++)
                if (*line == '\n' || *line == '\r') // one line
                    break;
            *line = '\0';
            for (char *c = clip; *c; c++)
                if ((unsigned char)*c < 32 || *c == 127)
                    *c = ' ';
            if (clip[0] || t->anchor != t->cur)
            {
                textbox_cut(t);
                textbox_insert(t, clip, (int)strlen(clip));
                textbox_edited(w);
            }
            free(clip);
        }
        else if (!t->password) // copy or cut: not out of a password box
        {
            int lo = imin(t->anchor, t->cur), hi = imax(t->anchor, t->cur);
            if (lo != hi)
            {
                char *part = xstrdup(t->buf + lo);
                part[hi - lo] = '\0';
                vui_clipboard_set(part);
                free(part);
                if (e->ch == 'x')
                {
                    textbox_cut(t);
                    textbox_edited(w);
                }
            }
        }
        return 1;
    }
    if (e->ch >= 32 && e->ch != 127 && !(e->ch >= 0x80 && e->ch < 0xA0) && !(e->mods & (VUI_CTRL | VUI_ALT)))
    {
        char enc[4];
        int n = e->ch < 0x80 ? 1 : e->ch < 0x800 ? 2 : e->ch < 0x10000 ? 3 : 4;
        if (n == 1)
            enc[0] = (char)e->ch;
        else
        {
            enc[0] = (char)(n == 2 ? 0xC0 | e->ch >> 6 : n == 3 ? 0xE0 | e->ch >> 12 : 0xF0 | e->ch >> 18);
            for (int i = 1; i < n; i++)
                enc[i] = (char)(0x80 | (e->ch >> 6 * (n - 1 - i) & 0x3F));
        }
        textbox_cut(t);
        textbox_insert(t, enc, n);
        textbox_edited(w);
        return 1;
    }
    // with Ctrl, a word at a time (a password is one word)
    bool by_word = e->mods & VUI_CTRL;
    int left = !by_word ? tb_prev(t, t->cur) : t->password ? 0 : (int)word_left(t->buf, t->cur);
    int right = !by_word ? tb_next(t, t->cur) : t->password ? t->len : (int)word_right(t->buf, t->len, t->cur);
    switch (e->key)
    {
    case VUI_KEY_BACKSPACE:
        if (!textbox_cut(t))
        {
            if (t->cur == 0)
                return 1;
            textbox_delete(t, left, t->cur);
        }
        textbox_edited(w);
        return 1;
    case VUI_KEY_DELETE:
        if (!textbox_cut(t))
        {
            if (t->cur >= t->len)
                return 1;
            textbox_delete(t, t->cur, right);
        }
        textbox_edited(w);
        return 1;
    case VUI_KEY_LEFT:
    case VUI_KEY_RIGHT:
    case VUI_KEY_HOME:
    case VUI_KEY_END:
    {
        int lo = imin(t->anchor, t->cur), hi = imax(t->anchor, t->cur);
        int to = e->key == VUI_KEY_LEFT ? left : e->key == VUI_KEY_RIGHT ? right
               : e->key == VUI_KEY_HOME ? 0 : t->len;
        if (!(e->mods & (VUI_SHIFT | VUI_CTRL)) && lo != hi && (e->key == VUI_KEY_LEFT || e->key == VUI_KEY_RIGHT))
            to = e->key == VUI_KEY_LEFT ? lo : hi; // a selection collapses to its edge
        t->cur = to;
        if (!(e->mods & VUI_SHIFT))
            t->anchor = to;
        textbox_scroll(w);
        vui_invalidate(w);
        return 1;
    }
    case VUI_KEY_ENTER:
        if (t->on_enter == NULL)
            return 0;
        t->on_enter(w, t->enter_ctx);
        return 1;
    }
    return 0;
}

static void tb_push(struct tb_step *stack, int *n, char *text, int cur) // takes text
{
    if (*n == TB_UNDO)
    {
        free(stack[0].text);
        memmove(stack, stack + 1, (TB_UNDO - 1) * sizeof(*stack));
        (*n)--;
    }
    stack[(*n)++] = (struct tb_step){ text, cur };
}

static void tb_clear(struct tb_step *stack, int *n)
{
    while (*n > 0)
    {
        char *text = stack[--*n].text;
        memset(text, 0, strlen(text)); // it may have been a password
        free(text);
    }
}

static void tb_forget(struct textbox *t)
{
    tb_clear(t->undo, &t->nundo);
    tb_clear(t->redo, &t->nredo);
    t->run = 0;
}

// Ctrl+Z, and Ctrl+Shift+Z or Ctrl+Y: the last step of one stack, with what was there now on the other
static void tb_back(vui_widget *w, bool again)
{
    struct textbox *t = (struct textbox *)w;
    if ((again ? t->nredo : t->nundo) == 0)
        return;
    struct tb_step s = again ? t->redo[--t->nredo] : t->undo[--t->nundo];
    if (again)
        tb_push(t->undo, &t->nundo, xstrdup(t->buf), t->cur);
    else
        tb_push(t->redo, &t->nredo, xstrdup(t->buf), t->cur);
    int len = (int)strlen(s.text);
    textbox_grow(t, imax(len - t->len, 0));
    memcpy(t->buf, s.text, len + 1);
    t->len = len;
    t->cur = t->anchor = s.cur;
    t->scroll = imin(t->scroll, len);
    t->run = 0;
    free(s.text);
    textbox_edited(w);
    vui_say(t->buf, -1);
}

// the event, and what it did for the reader: the character typed, removed or moved to; of a password only that it was one
static const struct vui_ops path_ops;
static bool path_key(vui_widget *field, const struct vui_event *e);
static void popup_anchor(vui_window *win, int x, int y, int w, int h, char side);

static int textbox_event(vui_widget *w, const struct vui_event *e)
{
    struct textbox *t = (struct textbox *)w;
    if (e->type != VUI_KEY)
        return textbox_input(w, e);
    if (w->parent && w->parent->ops == &path_ops && path_key(w, e))
        return 1;
    int c = e->ch > 0 && e->ch < 128 ? e->ch | 0x20 : 0;
    if ((e->mods & VUI_CTRL) && (c == 'z' || c == 'y') && !t->password)
    {
        tb_back(w, c == 'y' || (e->mods & VUI_SHIFT));
        return 1;
    }
    char *old = xstrdup(t->buf);
    bool one = t->anchor == t->cur; // no selection: a character comes or goes
    int len = t->len, cur = t->cur, used = textbox_input(w, e); // Enter may have closed the window, but w lives on until vui_run frees it
    if (used && e->key != VUI_KEY_ENTER)
    {
        if (t->password)
        {
            if (t->len != len)
                vui_say(_("star"), -1);
        }
        else if (t->len > len && t->cur > cur)
            vui_say(t->buf + cur, t->cur - cur);
        else if (t->len < len)
            vui_say(old + t->cur, len - t->len);
        else if (t->cur != cur)
            vui_say(t->buf + t->cur, t->cur < t->len ? tb_next(t, t->cur) - t->cur : 0);
        if (!t->password && strcmp(old, t->buf) != 0)
        {
            int run = e->mods & (VUI_CTRL | VUI_ALT) ? 0 : e->key == VUI_KEY_BACKSPACE || e->key == VUI_KEY_DELETE ? -1 : 1;
            if (run == 0 || run != t->run || cur != t->run_at || !one)
            {
                tb_push(t->undo, &t->nundo, old, cur);
                old = NULL;
            }
            tb_clear(t->redo, &t->nredo);
            t->run = run;
            t->run_at = t->cur;
        }
    }
    free(old);
    return used;
}

static void textbox_destroy(vui_widget *w)
{
    tb_forget((struct textbox *)w);
    free(((struct textbox *)w)->buf);
    free(((struct textbox *)w)->placeholder);
}

static const struct vui_ops textbox_ops = { textbox_measure, textbox_layout, textbox_draw, textbox_event, textbox_destroy };

vui_widget *vui_textbox(vui_widget *parent, int columns)
{
    struct textbox *t = new_widget(sizeof(*t), parent, &textbox_ops);
    t->columns = columns > 0 ? columns : 20;
    t->cap = 32;
    t->buf = xcalloc(t->cap);
    t->base.flags = VUI_FOCUSABLE;
    t->base.cursor = 1; // the text cursor
    return &t->base;
}

void vui_textbox_set_password(vui_widget *tb, bool password)
{
    ((struct textbox *)tb)->password = password;
    tb_forget((struct textbox *)tb);
    vui_invalidate(tb);
}

void vui_textbox_placeholder(vui_widget *tb, const char *text, bool search)
{
    struct textbox *t = (struct textbox *)tb;
    free(t->placeholder);
    t->placeholder = xstrdup(text);
    t->search = search;
    vui_name(tb, text);
    vui_invalidate(tb);
}

const char *vui_textbox_text(vui_widget *tb)
{
    return ((struct textbox *)tb)->buf;
}

void vui_textbox_set_text(vui_widget *tb, const char *text)
{
    struct textbox *t = (struct textbox *)tb;
    memset(t->buf, 0, t->len + 1); // what was there may have been a password
    tb_forget(t);
    t->len = 0;
    textbox_grow(t, (int)strlen(text));
    t->len = (int)strlen(text);
    memcpy(t->buf, text, t->len + 1);
    t->cur = t->anchor = t->len;
    t->scroll = 0;
    textbox_scroll(tb);
    vui_invalidate(tb);
}

void vui_textbox_on_enter(vui_widget *tb, vui_callback cb, void *ctx)
{
    ((struct textbox *)tb)->on_enter = cb;
    ((struct textbox *)tb)->enter_ctx = ctx;
}

void vui_textbox_on_change(vui_widget *tb, vui_callback cb, void *ctx)
{
    ((struct textbox *)tb)->on_change = cb;
    ((struct textbox *)tb)->change_ctx = ctx;
}

// ---- the path bar: a folder's path in pieces to click, or as a text to type ----

#define CRUMB_PAD 5
#define CRUMB_GAP 13 // the chevron between two pieces
#define CRUMBS 32    // the most it shows
#define SUGGESTED 8  // names under a path that is typed
#define SUGGEST_H 24 // a menu's row, and its edge
#define SUGGEST_PAD 5

struct pathbar {
    vui_widget base;
    vui_widget *field;    // over all of it while a path is typed, else hidden
    char path[PATH_MAX];
    int hover;            // the piece under the pointer, or -1
    bool new_too;
    vui_path_go go;
    void *ctx;
    vui_window *popup;    // the suggestions while there are some, else NULL
    struct found { char *name; bool folder; } found[SUGGESTED];
    int nfound, at;       // at: the one the keys chose, or -1
};

struct crumb { int from, end, x, w; }; // path[from..end) is its name, path[0..end) where it leads; x from where the line starts; from < 0: "…"

static const struct vui_ops path_ops;

// the pieces, last first: as many as there is room for, then "…" for the rest
static int path_crumbs(struct pathbar *p, struct crumb *out)
{
    int room = p->base.w - 2 * CRUMB_PAD, dots = vui_text_width("\u2026") + 2 * CRUMB_PAD, used = 0, n = 0;
    for (int end = (int)strlen(p->path); end > 0;)
    {
        int from = end;
        while (from > 0 && p->path[from - 1] != '/')
            from--;
        bool top = end == 1;
        from = top ? 0 : from;
        int w = vui_text_width_as(VUI_NORMAL, p->path + from, end - from) + 2 * CRUMB_PAD, rest = top ? 0 : CRUMB_GAP + dots;
        if (n > 0 && (n == CRUMBS - 1 || used + CRUMB_GAP + w + rest > room))
        {
            out[n++] = (struct crumb){ -1, end, 0, dots };
            break;
        }
        w = imax(imin(w, room - rest), 0); // the last one is there even if it has to be cut
        used += w + (n ? CRUMB_GAP : 0);
        out[n++] = (struct crumb){ from, end, 0, w };
        end = top ? 0 : from > 1 ? from - 1 : 1;
    }
    for (int i = n - 1, x = CRUMB_PAD; i >= 0; x += out[i--].w + CRUMB_GAP)
        out[i].x = x;
    return n;
}

static int crumb_x(vui_widget *w, const struct crumb *c) { return vui_rtl() ? w->x + w->w - c->x - c->w : w->x + c->x; }

static void path_measure(vui_widget *w, int *pw, int *ph)
{
    vui_measure(((struct pathbar *)w)->field);
    *pw = 200;
    *ph = THEME_FIELD_H;
}

static void path_layout(vui_widget *w)
{
    vui_place(((struct pathbar *)w)->field, w->x, w->y, w->w, w->h);
}

static void path_draw(vui_widget *w)
{
    struct pathbar *p = (struct pathbar *)w;
    struct crumb c[CRUMBS];
    int n = path_crumbs(p, c), y = w->y + (w->h - VUI_FONT_H) / 2;
    uint32_t face = w->parent == w->win->toolbar ? palette->window : vui_theme.field; // there it is the window's title
    fill_round_ring(w->win, w->x, w->y, w->w, w->h, THEME_RADIUS_FIELD, face, vui_has_focus(w) ? vui_theme.accent : face);
    for (int i = 0; i < n; i++)
    {
        int x = crumb_x(w, &c[i]);
        char name[NAME_MAX + 1];
        snprintf(name, sizeof(name), "%.*s", c[i].from < 0 ? 3 : c[i].end - c[i].from, c[i].from < 0 ? "\u2026" : p->path + c[i].from);
        if (p->hover == i)
            fill_round(w->win, x, w->y + 3, c[i].w, w->h - 6, THEME_RADIUS_ITEM, palette->hover);
        vui_text_fit(w->win, VUI_NORMAL, x + CRUMB_PAD, y, name, c[i].w - 2 * CRUMB_PAD, i == 0 ? vui_theme.strong : vui_theme.field_fg);
        if (i < n - 1)
            vui_icon(w->win, vui_rtl() ? "left" : "right", vui_rtl() ? x + c[i].w + 1 : x - CRUMB_GAP + 1, w->y + (w->h - 11) / 2, 11, palette->text_muted);
    }
}

static void suggest_forget(struct pathbar *p)
{
    while (p->nfound)
        free(p->found[--p->nfound].name);
    p->at = -1;
}

static void suggest_end(struct pathbar *p)
{
    vui_window *popup = p->popup;
    p->popup = NULL;
    p->field->flags &= ~VUI_WANTS_TAB;
    suggest_forget(p);
    if (popup && alive(popup))
        vui_window_close(popup);
}

static void path_leave(vui_widget *left) // the keys left this widget: a path bar's field goes, and what was typed with it
{
    if (left->parent == NULL || left->parent->ops != &path_ops)
        return;
    suggest_end((struct pathbar *)left->parent);
    left->flags |= VUI_HIDDEN;
    left->win->need_layout = true;
    vui_invalidate(left->parent);
}

static void path_edit(struct pathbar *p)
{
    struct textbox *t = (struct textbox *)p->field;
    p->field->flags &= ~VUI_HIDDEN;
    p->hover = -1;
    p->base.win->need_layout = true;
    if (p->base.win->focus != p->field)
        vui_textbox_set_text(p->field, p->path);
    t->anchor = 0;
    t->cur = t->len;
    vui_focus(p->field);
    vui_invalidate(&p->base);
}

static void path_stop(struct pathbar *p)
{
    if (p->base.win->focus == p->field)
        vui_focus(&p->base);
}

static void path_open(struct pathbar *p, char *path) // changes path
{
    char dir[PATH_MAX];
    struct stat st;
    const char *name = NULL;
    bool there = stat(path, &st) == 0 || lstat(path, &st) == 0; // a link that leads nowhere is a file too
    bool ok = there || (errno == ENOENT && p->new_too);
    if (ok && !(there && S_ISDIR(st.st_mode))) // a file: its folder, and which one
    {
        char *slash = strrchr(path, '/');
        *slash = '\0';
        name = slash + 1;
        if (name[0] == '\0')
            errno = ENOENT, ok = false;
    }
    if (ok && realpath(path[0] ? path : "/", dir) != NULL && p->go(dir, name, p->ctx))
        path_stop(p);
    else
        vui_message_box(p->base.win->title, strerror(errno)); // what was typed stays, to be put right
}

static void path_escape(vui_widget *field) // the path as it was, and the keys back where opening a folder puts them
{
    struct pathbar *p = (struct pathbar *)field->parent;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s", p->path);
    path_stop(p);
    path_open(p, path);
}

static bool path_full(const struct pathbar *p, char *path) // what is typed, from /; false: it is too long
{
    const char *text = vui_textbox_text(p->field), *home = getenv("HOME");
    bool at_home = home && text[0] == '~' && (text[1] == '\0' || text[1] == '/');
    int n = text[0] == '/' ? snprintf(path, PATH_MAX, "%s", text)
          : snprintf(path, PATH_MAX, "%s%s%s", at_home ? home : p->path, at_home ? "" : "/", text + at_home);
    return n < PATH_MAX;
}

static void path_typed(vui_widget *w, void *ctx)
{
    char path[PATH_MAX];
    if (!path_full(ctx, path))
        vui_message_box(w->win->title, strerror(ENAMETOOLONG));
    else
        path_open(ctx, path);
}

// ---- the names under a path that is typed: a popup that leaves the keys to the field ----
struct suggest { vui_widget base; struct pathbar *bar; int hover; }; // hover: the row under the pointer, or -1

static void suggest_measure(vui_widget *w, int *pw, int *ph)
{
    const struct pathbar *p = ((struct suggest *)w)->bar;
    *pw = p->base.w;
    *ph = p->nfound * SUGGEST_H + 2 * SUGGEST_PAD;
}

static void suggest_draw(vui_widget *w)
{
    const struct suggest *s = (struct suggest *)w;
    const struct pathbar *p = s->bar;
    bool rtl = vui_rtl();
    vui_fill(w->win, w->x, w->y, w->w, w->h, palette->menu);
    for (int i = 0; i < p->nfound; i++)
    {
        int x = w->x + SUGGEST_PAD, y = w->y + SUGGEST_PAD + i * SUGGEST_H, wide = w->w - 2 * SUGGEST_PAD, room = wide - 42;
        if (i == p->at || i == s->hover)
            fill_round(w->win, x, y, wide, SUGGEST_H, THEME_RADIUS_ITEM, palette->hover);
        if (p->found[i].folder)
            vui_app_icon(w->win, "folder", rtl ? x + wide - 26 : x + 8, y + (SUGGEST_H - 18) / 2, 18);
        int tw = imin(vui_text_width(p->found[i].name), room);
        vui_text_fit(w->win, VUI_NORMAL, rtl ? x + wide - 32 - tw : x + 32, y + (SUGGEST_H - VUI_FONT_H) / 2, p->found[i].name, room, palette->text);
    }
}

static void suggest_take(struct pathbar *p, int i) // the last piece of what is typed becomes that name
{
    char text[PATH_MAX + NAME_MAX + 2];
    const char *typed = vui_textbox_text(p->field), *slash = strrchr(typed, '/');
    snprintf(text, sizeof(text), "%.*s%s%s", slash ? (int)(slash + 1 - typed) : 0, typed, p->found[i].name, p->found[i].folder ? "/" : "");
    vui_textbox_set_text(p->field, text);
}

static int suggest_event(vui_widget *w, const struct vui_event *e)
{
    struct suggest *s = (struct suggest *)w;
    struct pathbar *p = s->bar;
    if (p->popup != w->win || e->type == VUI_KEY || e->type == VUI_SCROLL)
        return 0; // it is closing
    int row = e->type == VUI_POINTER_LEAVE || !inside(w, e->x, e->y) || e->y < w->y + SUGGEST_PAD ? -1 : (e->y - w->y - SUGGEST_PAD) / SUGGEST_H;
    row = row < p->nfound ? row : -1;
    if (row != s->hover)
        vui_invalidate(w);
    s->hover = row;
    if (e->type == VUI_POINTER_UP && e->button == 0 && row >= 0)
    {
        suggest_take(p, row);
        p->popup = NULL; // vui_run closes it: this is its own event
        vui_quit(w->win);
        suggest_end(p);
        path_typed(p->field, p);
    }
    return 1;
}

static const struct vui_ops suggest_ops = { suggest_measure, NULL, suggest_draw, suggest_event, NULL };

static void suggest_closed(vui_window *win, void *ctx) // Esc, or a click elsewhere
{
    struct pathbar *p = ctx;
    vui_quit(win);
    if (p->popup != win)
        return;
    p->popup = NULL;
    suggest_end(p);
}

static void suggest_find(struct pathbar *p) // folders first, then by name
{
    char path[PATH_MAX];
    const struct textbox *t = (struct textbox *)p->field;
    suggest_forget(p);
    if (t->len == 0 || t->cur != t->len || strcmp(t->buf, "~") == 0 || !path_full(p, path))
        return;
    char *name = strrchr(path, '/');
    *name++ = '\0';
    DIR *dir = opendir(path[0] ? path : "/"); // shortcut: the folder is read at every key
    size_t len = strlen(name);
    for (struct dirent *e; dir && (e = readdir(dir)) != NULL;)
    {
        const char *n = e->d_name;
        struct stat st;
        if (strncasecmp(n, name, len) != 0 || (n[0] == '.' && name[0] != '.') || strcmp(n, ".") == 0 || strcmp(n, "..") == 0)
            continue;
        bool folder = e->d_type == DT_DIR || ((e->d_type == DT_LNK || e->d_type == DT_UNKNOWN) && fstatat(dirfd(dir), n, &st, 0) == 0 && S_ISDIR(st.st_mode));
        if (!folder && strcmp(n, name) == 0)
            continue; // it is all there
        int at = p->nfound;
        while (at > 0 && (folder != p->found[at - 1].folder ? folder : strcasecmp(n, p->found[at - 1].name) < 0))
            at--;
        if (at == SUGGESTED)
            continue;
        if (p->nfound == SUGGESTED)
            free(p->found[--p->nfound].name);
        memmove(&p->found[at + 1], &p->found[at], (p->nfound++ - at) * sizeof(p->found[0]));
        p->found[at] = (struct found){ xstrdup(n), folder };
    }
    if (dir)
        closedir(dir);
}

static void path_suggest(vui_widget *field, void *ctx) // the text has changed
{
    struct pathbar *p = ctx;
    suggest_find(p);
    if (p->nfound == 0)
        return suggest_end(p);
    if (p->popup == NULL)
    {
        popup_anchor(field->win, p->base.x, p->base.y - 4, p->base.w, p->base.h + 8, 'b');
        vui_window *win = vui_window_new("", 0, 0);
        if (win == NULL)
            return suggest_forget(p);
        wm_window_send(&win->wm, WM_REQ_POPUP, 0, NULL);
        vui_box_set(win->root, 0, 0);
        vui_on_close(win, suggest_closed, p);
        struct suggest *s = new_widget(sizeof(*s), win->root, &suggest_ops);
        s->bar = p;
        win->over = field->win; // a file dialog's gets the pointer too
        p->popup = win;
        field->flags |= VUI_WANTS_TAB;
    }
    ((struct suggest *)p->popup->root->first)->hover = -1;
    vui_window_fit(p->popup);
}

static bool path_key(vui_widget *field, const struct vui_event *e) // the field's keys that are the path bar's; false: the text's
{
    struct pathbar *p = (struct pathbar *)field->parent;
    if (e->key == VUI_KEY_ESC)
        return path_escape(field), true;
    if (p->nfound == 0)
        return false;
    if (e->key == VUI_KEY_TAB && (e->mods & VUI_SHIFT))
        return move_focus(field->win, -1), true;
    if (e->key == VUI_KEY_TAB)
        return suggest_take(p, imax(p->at, 0)), path_suggest(field, p), true;
    if (e->key == VUI_KEY_UP || e->key == VUI_KEY_DOWN)
    {
        p->at = e->key == VUI_KEY_DOWN ? (p->at + 1) % p->nfound : p->at <= 0 ? p->nfound - 1 : p->at - 1;
        vui_say(p->found[p->at].name, -1);
        vui_invalidate(p->popup->root);
        return true;
    }
    if (e->key == VUI_KEY_ENTER)
    {
        if (p->at >= 0)
            suggest_take(p, p->at);
        suggest_end(p); // and the field opens it
    }
    return false;
}

static int path_event(vui_widget *w, const struct vui_event *e)
{
    struct pathbar *p = (struct pathbar *)w;
    if (e->type == VUI_KEY)
        return e->key == VUI_KEY_ENTER ? path_edit(p), 1 : 0;
    struct crumb c[CRUMBS];
    int n = path_crumbs(p, c), at = -1;
    for (int i = 0; i < n; i++)
        if (e->type != VUI_POINTER_LEAVE && inside(w, e->x, e->y) && e->x >= crumb_x(w, &c[i]) && e->x < crumb_x(w, &c[i]) + c[i].w)
            at = i;
    if (e->type == VUI_POINTER_MOVE || e->type == VUI_POINTER_LEAVE)
    {
        if (at != p->hover)
            vui_invalidate(w);
        p->hover = at;
        return 1;
    }
    if (e->type != VUI_POINTER_DOWN || e->button != 0)
        return 0;
    if (at <= 0) // beside them, or the folder that is open: a long path leaves no room beside
        path_edit(p);
    else
    {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%.*s", c[at].end, p->path);
        path_open(p, path);
    }
    return 1;
}

static void path_destroy(vui_widget *w)
{
    struct pathbar *p = (struct pathbar *)w;
    suggest_forget(p); // its field is gone already
    if (p->popup && alive(p->popup))
        vui_window_close(p->popup);
    if (w->win->pathbar == w)
        w->win->pathbar = NULL;
}

static const struct vui_ops path_ops = { path_measure, path_layout, path_draw, path_event, path_destroy };

vui_widget *vui_pathbar(vui_widget *parent, bool new_too, vui_path_go go, void *ctx)
{
    struct pathbar *p = new_widget(sizeof(*p), parent, &path_ops);
    p->base.flags = VUI_FOCUSABLE | VUI_EXPAND;
    p->field = vui_textbox(&p->base, 8);
    p->field->flags |= VUI_HIDDEN;
    vui_name(p->field, _("Path"));
    vui_textbox_on_enter(p->field, path_typed, p);
    vui_textbox_on_change(p->field, path_suggest, p);
    p->at = -1;
    p->hover = -1;
    p->new_too = new_too;
    p->go = go;
    p->ctx = ctx;
    p->base.win->pathbar = &p->base;
    return &p->base;
}

void vui_pathbar_set(vui_widget *bar, const char *path)
{
    struct pathbar *p = (struct pathbar *)bar;
    if (strcmp(p->path, path) == 0)
        return; // the same folder read again: what is being typed stays
    snprintf(p->path, sizeof(p->path), "%s", path);
    vui_name(bar, path);
    p->hover = -1;
    path_stop(p);
    vui_invalidate(bar);
}

vui_window *vui_pathbar_popup(vui_widget *bar) { return ((struct pathbar *)bar)->popup; }

const char *vui_pathbar_suggested(vui_widget *bar, int i)
{
    const struct pathbar *p = (struct pathbar *)bar;
    return i >= 0 && i < p->nfound ? p->found[i].name : NULL;
}

// ---- list ----

struct list {
    vui_widget base;
    char **items;
    const char **icons;         // icons.h's names or NULL
    int n, cap, rows, want_rows, selected, top;
    int row_h;                  // 22, or UI.md's 30 in a sidebar
    bool sidebar;
    const struct vui_column *columns; // or NULL
    int ncolumns, head;         // head: the headings' height, 0 without columns
    vui_callback on_select, on_activate;
    void *ctx, *activate_ctx;
    vui_callback on_context;    // M32b: a right click on a row (which is selected first)
    void *context_ctx;
    vui_list_drag_cb on_drag;   // M32b: the pointer moved with the button down on a row
    void *drag_ctx;
    bool pressed;
    int down_x, down_y;
};

#define ROW_H (VUI_FONT_H + 6)
#define BAR_W 6

static void list_measure(vui_widget *w, int *pw, int *ph)
{
    struct list *l = (struct list *)w;
    int widest = 12 * VUI_FONT_W;
    for (int i = 0; i < l->n && !l->columns; i++)
        widest = imax(widest, vui_text_width(l->items[i]));
    for (int i = 0; i < l->ncolumns; i++)
        widest += l->columns[i].width;
    *pw = widest + 2 * FIELD_PAD + BAR_W;
    if (l->sidebar)
        *pw = 170;
    *ph = l->want_rows * l->row_h + 2 + l->head;
}

static void list_layout(vui_widget *w) // as many rows as there is room for
{
    struct list *l = (struct list *)w;
    l->rows = imax((w->h - 2 - l->head) / l->row_h, 1);
    l->top = imax(imin(l->top, l->n - l->rows), 0);
}

static bool line_icon(vui_window *win, const char *name, int x, int y) // a sidebar's: only its lines, in its tile's colour
{
    uint32_t tile = 0;
    for (size_t i = 0; i < sizeof(vui_icons) / sizeof(vui_icons[0]); i++)
        if (strcmp(vui_icons[i].name, name) == 0)
            tile = vui_icons[i].tile;
    if (palette == &vel_theme_contrast || tile == 0 || tile == 0x2F3742)
        tile = palette->icon;
    else if (!vel_theme_is_light(palette))
        tile = mix(tile, 0xFFFFFF, 95);
    return name[0] != '/' && vui_icon(win, name, x, y, 17, tile);
}

#define COLUMN_GAP 12
// row NULL: the headings; icon: what the row's icon takes of the first column
static void list_cells(const struct list *l, int x0, int x1, int y, const char *row, int icon, uint32_t colour)
{
    int rest = x1 - x0, at = 0;
    for (int i = 0; i < l->ncolumns; i++)
        rest -= l->columns[i].width;
    for (int i = 0; i < l->ncolumns; i++)
    {
        const struct vui_column *c = &l->columns[i];
        char cell[128];
        int n = row ? (int)strcspn(row, "\t") : 0, width = c->width ? c->width : rest;
        snprintf(cell, sizeof(cell), "%.*s", n, row ? row : "");
        const char *text = row ? cell : _(c->title);
        row = row ? row + n + (row[n] == '\t') : NULL;
        int off = i ? 0 : icon, room = width - off - (i < l->ncolumns - 1 ? COLUMN_GAP : 0), wide = imin(vui_text_width(text), room);
        int in = c->numbers ? room - wide : 0;
        if (room > 0)
            vui_text_fit(l->base.win, VUI_NORMAL, vui_rtl() ? x1 - at - off - in - wide : x0 + at + off + in, y, text, room, colour);
        at += width;
    }
}

static const char heading_row[] = ""; // the icon of a heading
static bool is_heading(const struct list *l, int i) { return i >= 0 && i < l->n && l->icons[i] == heading_row; }

static void list_draw(vui_widget *w)
{
    struct list *l = (struct list *)w;
    vui_window *win = w->win;
    bool rtl = vui_rtl(), plain = win->toolbar != NULL && !l->sidebar; // what a window is about has no frame in it
    uint32_t ground = l->sidebar ? palette->title_unfocused : plain ? palette->window : vui_theme.field;
    if (l->sidebar)
        vui_fill(win, w->x, w->y, w->w, w->h, ground);
    else // the keys are shown on a row; only an empty list has them on its outline
        fill_round_ring(win, w->x, w->y, w->w, w->h, THEME_RADIUS_FIELD, ground, vui_has_focus(w) && l->n == 0 ? vui_theme.accent : plain ? edge_of(ground) : vui_theme.border);
    int in = l->sidebar ? 8 : 2, bar = l->n > l->rows ? BAR_W : 0, lead = l->sidebar ? 8 : FIELD_PAD - 2;
    if (l->head)
    {
        list_cells(l, w->x + in + lead + (rtl ? bar : 0), w->x + w->w - in - lead - (rtl ? 0 : bar), w->y + 1 + (l->head - 1 - VUI_FONT_H) / 2, NULL, 0, palette->text_secondary);
        vui_fill(win, w->x + 1, w->y + l->head, w->w - 2, 1, palette->outline);
    }
    for (int r = 0; r < l->rows && l->top + r < l->n; r++)
    {
        int i = l->top + r, y = w->y + 1 + l->head + r * l->row_h, ty = y + (l->row_h - VUI_FONT_H) / 2;
        int x0 = w->x + in + (rtl ? bar : 0), x1 = w->x + w->w - in - (rtl ? 0 : bar);
        bool sel = i == l->selected, keys = vui_has_focus(w) && (sel || (l->selected < 0 && r == is_heading(l, 0))); // where the arrows start from
        uint32_t face = sel ? palette->hover : ground;
        if (sel || keys)
            fill_round_ring(win, x0, y, x1 - x0, l->row_h, THEME_RADIUS_ITEM, face, keys ? vui_theme.accent : face);
        x0 += lead, x1 -= lead;
        if (is_heading(l, i))
        {
            int width = imin(vui_text_width_as(VUI_SMALL, l->items[i], 999), x1 - x0);
            vui_text_fit(win, VUI_SMALL, rtl ? x1 - width : x0, ty + 3, l->items[i], x1 - x0, palette->text_secondary);
            continue;
        }
        if (l->icons[i])
        {
            int ix = rtl ? x1 - 18 : x0, iy = y + (l->row_h - 18) / 2;
            if (!l->sidebar || !line_icon(win, l->icons[i], ix, iy))
                vui_app_icon(win, l->icons[i], ix, iy, 18);
            if (!l->columns)
                x0 += rtl ? 0 : 25, x1 -= rtl ? 25 : 0;
        }
        if (l->columns)
            list_cells(l, x0, x1, ty, l->items[i], l->icons[i] ? 25 : 0, sel ? vui_theme.strong : vui_theme.field_fg);
        else
            vui_text_fit(win, VUI_NORMAL, rtl ? imax(x0, x1 - vui_text_width(l->items[i])) : x0, ty, l->items[i], x1 - x0, sel ? vui_theme.strong : vui_theme.field_fg);
    }
    if (l->n > l->rows) // a scroll bar: where the visible rows are among all of them
    {
        int track = w->h - 8 - l->head, thumb = imax(6, track * l->rows / l->n);
        int at = (track - thumb) * l->top / (l->n - l->rows);
        fill_round(win, rtl ? w->x + 2 : w->x + w->w - 2 - BAR_W, w->y + 4 + l->head + at, BAR_W, thumb, BAR_W / 2, vui_theme.border);
    }
}

static void list_show_selected(struct list *l)
{
    if (l->selected < l->top)
        l->top = l->selected;
    if (l->selected >= l->top + l->rows)
        l->top = l->selected - l->rows + 1;
}

// the user (not the program) picked row i
static void list_pick(vui_widget *w, int i)
{
    struct list *l = (struct list *)w;
    if (is_heading(l, i)) // the keys go over it
        i += i == 0 || i > l->selected ? 1 : -1;
    if (i < 0 || i >= l->n || i == l->selected)
        return;
    l->selected = i;
    list_show_selected(l);
    vui_invalidate(w);
    say_widget(READER_NOW, w);
    if (l->on_select)
        l->on_select(w, l->ctx);
}

static int list_row(const struct list *l, int y) // at a pointer's y, or -1: on the headings
{
    y -= l->base.y + 1 + l->head;
    return y < 0 || is_heading(l, l->top + y / l->row_h) ? -1 : l->top + y / l->row_h;
}

static int list_event(vui_widget *w, const struct vui_event *e)
{
    struct list *l = (struct list *)w;
    if (e->type == VUI_POINTER_DOWN && l->head && list_row(l, e->y) < 0)
        return 1;
    if (e->type == VUI_POINTER_DOWN && e->button == 1 && l->on_context)
    {
        list_pick(w, list_row(l, e->y));
        l->on_context(w, l->context_ctx);
        return 1;
    }
    if (e->type == VUI_POINTER_DOWN && e->button == 0)
    {
        list_pick(w, list_row(l, e->y));
        l->pressed = true;
        l->down_x = e->x;
        l->down_y = e->y;
        if (e->clicks == 2 && l->selected >= 0 && l->on_activate)
            l->on_activate(w, l->activate_ctx);
        return 1;
    }
    if (e->type == VUI_POINTER_UP)
        l->pressed = false;
    if (e->type == VUI_POINTER_MOVE && l->pressed && l->on_drag && (abs(e->x - l->down_x) >= 6 || abs(e->y - l->down_y) >= 6))
    {
        l->pressed = false;
        if (l->selected >= 0)
            l->on_drag(w, l->selected, l->drag_ctx);
        return 1;
    }
    if (e->type == VUI_SCROLL && l->n > l->rows)
    {
        int top = l->top - e->delta * 3;
        top = top < 0 ? 0 : top > l->n - l->rows ? l->n - l->rows : top;
        if (top != l->top)
        {
            vui_glide(w, w->x + 2 + (vui_rtl() ? BAR_W : 0), w->y + 1 + l->head, w->w - 4 - BAR_W, l->rows * l->row_h, (top - l->top) * l->row_h);
            l->top = top;
            vui_invalidate(w);
        }
        return 1;
    }
    if (e->type != VUI_KEY)
        return 0;
    if (e->key == VUI_KEY_ENTER && l->selected >= 0 && l->on_activate)
    {
        l->on_activate(w, l->activate_ctx);
        return 1;
    }
    int at = l->selected < 0 ? 0 : l->selected;
    switch (e->key)
    {
    case VUI_KEY_UP:   list_pick(w, l->selected < 0 ? l->n - 1 : at - 1); return 1;
    case VUI_KEY_DOWN: list_pick(w, l->selected < 0 ? 0 : at + 1); return 1;
    case VUI_KEY_HOME: list_pick(w, 0); return 1;
    case VUI_KEY_END:  list_pick(w, l->n - 1); return 1;
    case 104:          list_pick(w, imax(at - l->rows, 0)); return 1;          // page up
    case 109:          list_pick(w, imin(at + l->rows, l->n - 1)); return 1;   // page down
    }
    return 0;
}

static void list_destroy(vui_widget *w)
{
    struct list *l = (struct list *)w;
    for (int i = 0; i < l->n; i++)
        free(l->items[i]);
    free(l->items);
    free(l->icons);
}

static const struct vui_ops list_ops = { list_measure, list_layout, list_draw, list_event, list_destroy };

vui_widget *vui_list(vui_widget *parent, int rows, vui_callback on_select, void *ctx)
{
    struct list *l = new_widget(sizeof(*l), parent, &list_ops);
    l->rows = l->want_rows = rows > 0 ? rows : 5;
    l->row_h = ROW_H;
    l->selected = -1;
    l->on_select = on_select;
    l->ctx = ctx;
    l->base.flags = VUI_FOCUSABLE;
    return &l->base;
}

int vui_list_add(vui_widget *list, const char *text)
{
    struct list *l = (struct list *)list;
    if (l->n == l->cap)
    {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->items = realloc(l->items, l->cap * sizeof(*l->items));
        l->icons = realloc(l->icons, l->cap * sizeof(*l->icons));
        if (l->items == NULL || l->icons == NULL)
            abort();
    }
    l->items[l->n] = xstrdup(text);
    l->icons[l->n] = NULL;
    vui_changed(list);
    return l->n++;
}

int vui_list_heading(vui_widget *list, const char *text)
{
    int i = vui_list_add(list, text);
    ((struct list *)list)->icons[i] = heading_row;
    return i;
}

void vui_list_sidebar(vui_widget *list)
{
    ((struct list *)list)->sidebar = true;
    ((struct list *)list)->row_h = 30;
    vui_widget *side = list;
    while (side->parent && side->parent->parent && side->parent->parent != list->win->content)
        side = side->parent;
    if (list->win->toolbar)
        list->win->side = side;
    vui_changed(list);
}

void vui_list_columns(vui_widget *list, const struct vui_column *columns, int count)
{
    struct list *l = (struct list *)list;
    l->columns = columns;
    l->ncolumns = count;
    l->head = ROW_H + 3; // its line too
    vui_changed(list);
}

void vui_list_icon(vui_widget *list, int index, const char *icon)
{
    ((struct list *)list)->icons[index] = icon;
    vui_invalidate(list);
}

void vui_list_clear(vui_widget *list)
{
    struct list *l = (struct list *)list;
    for (int i = 0; i < l->n; i++)
        free(l->items[i]);
    l->n = 0;
    l->selected = -1;
    l->top = 0;
    vui_changed(list);
}

void vui_list_on_activate(vui_widget *list, vui_callback cb, void *ctx)
{
    ((struct list *)list)->on_activate = cb;
    ((struct list *)list)->activate_ctx = ctx;
}

int vui_list_count(vui_widget *list) { return ((struct list *)list)->n; }
int vui_list_selected(vui_widget *list) { return ((struct list *)list)->selected; }

const char *vui_list_item(vui_widget *list, int index)
{
    struct list *l = (struct list *)list;
    return index >= 0 && index < l->n ? l->items[index] : NULL;
}

int vui_list_at(vui_widget *list, int y)
{
    const struct list *l = (const struct list *)list;
    int row = list_row(l, y);
    return row < l->top + l->rows && row < l->n ? row : -1;
}

void vui_list_select(vui_widget *list, int index)
{
    struct list *l = (struct list *)list;
    if (index < -1 || index >= l->n)
        return;
    l->selected = index;
    if (index >= 0)
        list_show_selected(l);
    vui_invalidate(list);
}

// ---- canvas ----

struct canvas {
    vui_widget base;
    uint32_t *px;
    int cw, ch;
    vui_canvas_event on_event;
    void *ctx;
};

static void canvas_measure(vui_widget *w, int *pw, int *ph)
{
    *pw = ((struct canvas *)w)->cw;
    *ph = ((struct canvas *)w)->ch;
}

static void canvas_draw(vui_widget *w)
{
    struct canvas *c = (struct canvas *)w;
    vui_blit(w->win, w->x, w->y, c->px, c->cw, c->ch);
}

static int canvas_event(vui_widget *w, const struct vui_event *e)
{
    struct canvas *c = (struct canvas *)w;
    if (c->on_event == NULL)
        return 0;
    struct vui_event rel = *e;
    rel.x -= w->x;
    rel.y -= w->y;
    c->on_event(w, &rel, c->ctx);
    return e->type != VUI_KEY; // keys also go on to the window's vui_on_key
}

static void canvas_destroy(vui_widget *w)
{
    free(((struct canvas *)w)->px);
}

static const struct vui_ops canvas_ops = { canvas_measure, NULL, canvas_draw, canvas_event, canvas_destroy };

vui_widget *vui_canvas(vui_widget *parent, int width, int height, vui_canvas_event on_event, void *ctx)
{
    struct canvas *c = new_widget(sizeof(*c), parent, &canvas_ops);
    c->cw = imax(width, 1);
    c->ch = imax(height, 1);
    c->px = xcalloc((size_t)c->cw * c->ch * 4);
    for (int i = 0; i < c->cw * c->ch; i++)
        c->px[i] = 0xFFFFFF;
    c->on_event = on_event;
    c->ctx = ctx;
    c->base.flags = VUI_FOCUSABLE;
    return &c->base;
}

uint32_t *vui_canvas_pixels(vui_widget *canvas, int *width, int *height)
{
    struct canvas *c = (struct canvas *)canvas;
    *width = c->cw;
    *height = c->ch;
    return c->px;
}

void vui_canvas_invalidate(vui_widget *canvas, int x, int y, int width, int height)
{
    int x0 = imax(x, 0), y0 = imax(y, 0);
    int x1 = imin(x + width, canvas->w), y1 = imin(y + height, canvas->h);
    if (x0 < x1 && y0 < y1)
        dirty_rect(canvas->win, canvas->x + x0, canvas->y + y0, x1 - x0, y1 - y0);
}

// ---- the window ----

static vui_window *windows[MAX_WINDOWS]; // this program's windows
static int nwindows;
static bool first_taken;                 // the descriptors 3-6 are the first window's

// ---- scale (M32c) ----
// HiDPI (M37e): the settings' scale (100, 125, 150 or 200 %) multiplies every size a widget draws at, and glyphs are
// rendered at that size; the pointer is divided by it
static int scale_wanted = 4; // quarters: 4 is 100 % (declared with the text)
static int double_click_ms = 400; // M37d: double-click in the settings
static bool animations = true; // `animations`: scrolling glides

// the scale (and the double-click time) from the settings; true if the wanted scale changed
static bool scale_load(void)
{
    long dc = vel_setting_int("double-click", 400);
    double_click_ms = dc >= 150 && dc <= 1500 ? (int)dc : 400;
    animations = vel_setting_int("animations", 1) != 0;
    long pct = vel_setting_int("scale", 100);
    pct = pct <= 2 ? pct * 100 : pct; // M32c's file said 1 or 2
    int s = pct >= 200 ? 8 : pct >= 150 ? 6 : pct >= 125 ? 5 : 4; // quarters
    bool changed = s != scale_wanted;
    scale_wanted = s;
    return changed;
}

static void scale_apply(vui_window *win, int s)
{
    if (s == win->scale)
        return;
    win->scale = s;
    win->sized = false; // measured again at the new size, which also draws all of it
    win->need_layout = true;
    win->cx0 = win->cy0 = 0;
}

static void scale_check(void)
{
    if (!scale_load())
        return;
    for (int i = 0; i < nwindows; i++)
        scale_apply(windows[i], scale_wanted);
}

int vui_scale(void)
{
    return scale_wanted * 25;
}

static void tell_reload(void) // M37d: wm and every other program read the settings again
{
    if (nwindows > 0)
        wm_window_send(&windows[0]->wm, WM_REQ_RELOAD, 0, NULL);
}

void vui_scale_set(int percent)
{
    char text[12];
    snprintf(text, sizeof(text), "%d", percent <= 2 ? percent * 100 : percent);
    vel_setting_set("scale", text);
    scale_check();
    tell_reload();
}

void vui_first_window_taken(void) { first_taken = true; }

vui_window *vui_window_new(const char *title, int width, int height)
{
    size_t size;
    struct wm_window handle = wm_first();
    if (nwindows == MAX_WINDOWS || width < 0 || height < 0 || (first_taken && wm_open_window(&handle) < 0))
        return NULL;
    uint32_t *px = first_taken ? wm_window_pixels(&handle, &size) : wm_pixels(&size);
    if (!first_taken)
        handle = wm_first();
    if (px == NULL || (width > 0 && height > 0 && (size_t)width * height * 4 > size))
    {
        if (first_taken && px == NULL)
            wm_close_window(&handle);
        return NULL;
    }
    first_taken = true;
    vui_window *win = xcalloc(sizeof(*win));
    win->wm = handle;
    win->px = win->shm = px;
    win->scale = 4;
    win->size = size;
    scale_load();
    scale_apply(win, scale_wanted);
    win->req_w = width;
    win->req_h = height;
    snprintf(win->title, sizeof(win->title), "%s", title);
    win->active = true; // until wm says otherwise
    win->need_layout = true;
    win->next_timer = 1;
    for (int i = 0; i < MAX_WATCHES; i++)
        win->watches[i].fd = -1;
    win->root = xcalloc(sizeof(struct box));
    win->root->ops = &box_ops;
    win->root->win = win;
    ((struct box *)win->root)->padding = 8;
    ((struct box *)win->root)->spacing = 6;
    theme_load(); // the user's theme; WM_RELOAD reads it again (M37d)
    vel_zone_apply();
    windows[nwindows++] = win;
    wm_window_send(&win->wm, WM_REQ_APP, 0, program_invocation_short_name); // M37c: the dock groups windows by program
    return win;
}

void vui_window_screen_width(vui_window *win, int pixels)
{
    win->screen_w = pixels;
    win->sized = false;
    win->need_layout = true;
}

void vui_window_set_title(vui_window *win, const char *title)
{
    snprintf(win->title, sizeof(win->title), "%s", title);
    if (win->toolbar)
        vui_invalidate(win->toolbar);
    if (win->opened)
        wm_window_send(&win->wm, WM_REQ_TITLE, 0, win->title);
}

void vui_on_close(vui_window *win, vui_window_cb cb, void *ctx)
{
    win->on_close = cb;
    win->close_ctx = ctx;
}

void vui_on_key(vui_window *win, vui_key_cb cb, void *ctx)
{
    win->on_key = cb;
    win->key_ctx = ctx;
}

void vui_on_event(vui_window *win, vui_event_cb cb, void *ctx)
{
    win->on_event = cb;
    win->event_ctx = ctx;
}

void vui_window_panel(vui_window *win)
{
    wm_window_send(&win->wm, WM_REQ_PANEL, 0, NULL);
}

void vui_window_dock(vui_window *win, bool autohide)
{
    win->dock = true;
    wm_window_send(&win->wm, WM_REQ_DOCK, autohide, NULL);
}

static void glass_again(void) // the wallpaper, the theme or the screen's size is another
{
    for (int i = 0; i < nwindows; i++)
        if (windows[i]->glass)
            windows[i]->glass_w = 0, vui_invalidate(windows[i]->root);
}

void vui_window_glass(vui_window *win, bool bottom)
{
    const char *size = getenv("WM_SCREEN");
    screen_size[0] = 1024, screen_size[1] = 768;
    if (size)
        sscanf(size, "%dx%d", &screen_size[0], &screen_size[1]);
    wall_settings();
    win->glass = bottom ? GLASS_BOTTOM : GLASS_TOP;
}

void vui_window_card(vui_window *win)
{
    wm_window_send(&win->wm, WM_REQ_POPUP, 4, NULL);
}

void vui_window_banner(vui_window *win)
{
    wm_window_send(&win->wm, WM_REQ_POPUP, 3, NULL);
}

void vui_window_desktop(vui_window *win)
{
    const char *size = getenv("WM_SCREEN"); // "WIDTHxHEIGHT", from wm; it says so if the screen has another size by now
    win->screen_w = 1024, win->desk_h = 768;
    if (size)
        sscanf(size, "%dx%d", &win->screen_w, &win->desk_h);
    wall_settings();
    vui_window_fit(win);
    wm_window_send(&win->wm, WM_REQ_DESKTOP, 0, NULL);
}

void vui_window_minimize(vui_window *win)
{
    wm_window_send(&win->wm, WM_REQ_MINIMIZE, 0, NULL);
}

void vui_window_fit(vui_window *win)
{
    win->sized = false; // measured again: the window takes its content's size
    win->need_layout = true;
}

// where the program's next popup goes: by this rectangle of win (wm.h, WM_REQ_POPUP_AT)
static void popup_anchor(vui_window *win, int x, int y, int w, int h, char side)
{
    struct wm_request r = { .type = WM_REQ_POPUP_AT, .width = (uint32_t)P(win, x), .height = (uint32_t)P(win, y),
                            .y0 = (uint32_t)P(win, w), .y1 = (uint32_t)P(win, h), .text = { side } };
    if (write(win->wm.requests, &r, sizeof(r)) < 0)
        return; // wm is gone: vui_run will see
}

void vui_window_popup(vui_window *win)
{
    wm_window_send(&win->wm, WM_REQ_POPUP, 0, NULL);
}

void vui_window_overlay(vui_window *win)
{
    popup_anchor(win, 0, 0, 0, 0, 'c');
    wm_window_send(&win->wm, WM_REQ_POPUP, 1, NULL);
    vui_box_colour(win->root, VUI_COLOUR(menu));
}

void vui_window_full(vui_window *win)
{
    vui_window_glass(win, false);
    win->glass = GLASS_FULL;
    win->screen_w = screen_size[0], win->desk_h = screen_size[1];
    popup_anchor(win, 0, 0, 0, 0, 'f');
    wm_window_send(&win->wm, WM_REQ_POPUP, 1, NULL);
}

void vui_quit(vui_window *win)
{
    win->quit = true;
}

bool vui_last_present(vui_window *win, int *y0, int *y1)
{
    *y0 = win->last_y0;
    *y1 = win->last_y1;
    return win->presents > 0;
}

int vui_presents(vui_window *win)
{
    return win->presents;
}

// ---- gliding: a scroll shown in steps ----
// The widgets are at their new place at once, for clicks and for the program; only the picture follows, put together from
// what was there and what is now
#define GLIDE_MS 130

static void glide_end(vui_window *win)
{
    if (win->glide.on)
        vui_timer_cancel(win, win->glide.timer);
    win->glide.on = false;
}

static void glide_dirty(vui_window *win)
{
    int s = win->scale, x = win->glide.x * 4 / s, y = win->glide.y * 4 / s;
    dirty_rect(win, x, y, (win->glide.x + win->glide.w) * 4 / s + 1 - x, (win->glide.y + win->glide.h) * 4 / s + 1 - y);
}

static void glide_tick(vui_window *win, void *ctx)
{
    (void)ctx;
    glide_dirty(win);
}

void vui_glide(vui_widget *w, int x, int y, int width, int height, int dy)
{
    vui_window *win = w->win;
    int x0 = P(win, imax(x, 0)), y0 = P(win, imax(y, 0)), x1 = P(win, imin(x + width, win->w)), y1 = P(win, imin(y + height, win->h));
    int shift = P(win, dy), stride = PW(win);
    if (win->glide.on && win->glide.x == x0 && win->glide.y == y0 && win->glide.w == x1 - x0 && win->glide.h == y1 - y0)
        shift += win->glide.left; // on from where the last one is
    else if (win->glide.on)
        glide_dirty(win); // elsewhere: that one is there now
    glide_end(win);
    // more than all of it: nothing to join the two pictures with
    if (!animations || !win->opened || win->need_layout || x1 <= x0 || y1 <= y0 || shift == 0 || abs(shift) >= y1 - y0)
        return;
    uint32_t *old = realloc(win->glide.old, (size_t)(x1 - x0) * (y1 - y0) * 4);
    if (old == NULL)
        return;
    win->glide.old = old;
    if ((win->glide.timer = vui_timer(win, 16, true, glide_tick, NULL)) < 0)
        return;
    for (int r = y0; r < y1; r++)
        memcpy(old + (size_t)(r - y0) * (x1 - x0), win->px + (size_t)r * stride + x0, (size_t)(x1 - x0) * 4);
    win->glide.x = x0, win->glide.y = y0, win->glide.w = x1 - x0, win->glide.h = y1 - y0;
    win->glide.stride = stride, win->glide.scale = win->scale;
    win->glide.shift = win->glide.left = shift;
    win->glide.start = now_ms();
    win->glide.on = true;
}

// the area was just drawn as it will be: moves that to where it is by now, and fills the rest from the old picture
static void glide_draw(vui_window *win)
{
    long long t = now_ms() - win->glide.start;
    if (t >= GLIDE_MS)
        return glide_end(win);
    long long rest = GLIDE_MS - t;
    int left = (int)(win->glide.shift * rest * rest * rest / (GLIDE_MS * GLIDE_MS * GLIDE_MS)); // fast, then slower
    int w = win->glide.w, h = win->glide.h, stride = win->glide.stride;
    uint32_t *px = win->px + (size_t)win->glide.y * stride + win->glide.x;
    for (int i = 0; i < h; i++)
    {
        int r = left > 0 ? h - 1 - i : i, from = r - left; // in an order that reads each row before it is written
        const uint32_t *row = from >= 0 && from < h ? px + (size_t)from * stride : win->glide.old + (size_t)(from + win->glide.shift) * w;
        memmove(px + (size_t)r * stride, row, (size_t)w * 4);
    }
    win->glide.left = left;
}

int vui_update(vui_window *win)
{
    if (win->need_layout)
    {
        vui_measure(win->root);
        if (!win->sized)
        {
            win->w = imax(win->req_w ? win->req_w : win->root->pw, 1);
            if (win->screen_w)
            {
                win->w = win->screen_w * 4 / win->scale;
                win->w += P(win, win->w + 1) <= win->screen_w; // rounded, but never past the edge
            }
            win->h = imax(win->req_h ? win->req_h : win->root->ph, 1);
            if (win->desk_h)
            {
                win->h = win->desk_h * 4 / win->scale;
                win->h += P(win, win->h + 1) <= win->desk_h;
            }
            if ((size_t)PW(win) * P(win, win->h) * 4 > win->size) // the buffer is the screen: a window can't be bigger
                win->h = (int)(win->size / ((size_t)PW(win) * 4)) * 4 / win->scale;
            win->cx1 = win->w;
            win->cy1 = win->h;
            win->sized = true;
        }
        vui_place(win->root, 0, 0, win->w, win->h);
        win->need_layout = false;
        if (win->focus == NULL && collect_focusable(win->root, NULL, 0) > 0)
            move_focus(win, 1);
        dirty_all(win);
    }
    if (win->ndirty == 0 && win->opened)
        return 0;
    if (win->ndirty == 0 || !win->opened) // the first present opens the window, with all of it, also without anything to draw
        dirty_all(win);
    if (win->glide.on && (win->glide.stride != PW(win) || win->glide.scale != win->scale || win->glide.y + win->glide.h > P(win, win->h)))
        glide_end(win); // another size: all of it is drawn anyway
    if (win->glide.on)
        glide_dirty(win); // it is put together from all of the area

    struct wm_request r = { .type = WM_REQ_PRESENT, .width = PW(win), .height = P(win, win->h) };
    struct area areas[WM_AREAS] = { 0 };
    int y0 = win->h, y1 = 0;
    for (int i = 0; i < win->ndirty; i++)
    {
        struct area a = win->dirty[i];
        win->cx0 = a.x0; win->cy0 = a.y0; win->cx1 = a.x1; win->cy1 = a.y1;
        draw_tree(win->root);
        areas[i] = (struct area){ P(win, a.x0), P(win, a.y0), imin(P(win, a.x1), PW(win)), P(win, a.y1) };
        y0 = imin(y0, a.y0);
        y1 = imax(y1, a.y1);
    }
    if (win->glide.on)
        glide_draw(win);
    win->cx0 = win->cy0 = 0;
    win->cx1 = win->w;
    win->cy1 = win->h;
    win->ndirty = 0;

    if (!win->opened)
    {
        wm_window_send(&win->wm, WM_REQ_TITLE, 0, win->title);
        win->opened = true;
    }
    win->last_y0 = y0;
    win->last_y1 = y1;
    win->presents++;
    r.y0 = P(win, y0);
    r.y1 = P(win, y1);
    memcpy(r.text, areas, sizeof(areas));
    char ack;
    return write(win->wm.requests, &r, sizeof(r)) == sizeof(r) && read(win->wm.acks, &ack, 1) == 1 ? 0 : -1;
}

// ---- input ----

// Linux key codes to US characters: each row starts at its first code. Only for events that don't
// come from wm with a layout (WM_KEY's c = 0): a program's or a test's own.
static int key_char(int code, bool shift, bool caps)
{
    static const struct { int first; const char *lower, *upper; } rows[] = {
        { 2, "1234567890-=", "!@#$%^&*()_+" },
        { 16, "qwertyuiop[]", "QWERTYUIOP{}" },
        { 30, "asdfghjkl;'`", "ASDFGHJKL:\"~" },
        { 43, "\\", "|" },
        { 44, "zxcvbnm,./", "ZXCVBNM<>?" },
        { 57, " ", " " },
    };
    for (size_t r = 0; r < sizeof(rows) / sizeof(rows[0]); r++)
    {
        int i = code - rows[r].first;
        if (i >= 0 && i < (int)strlen(rows[r].lower))
        {
            char c = rows[r].lower[i];
            bool letter = c >= 'a' && c <= 'z';
            return (letter ? shift != caps : shift) ? rows[r].upper[i] : c;
        }
    }
    return 0;
}

static long long now_ms(void);

static void set_hover(vui_window *win, vui_widget *w)
{
    // wm sends a pointer at (-1, -1) when the pointer leaves the window: nothing is under it then
    if (win->hover == w)
        return;
    int want = w ? w->cursor : 0;
    if (want != win->cursor)
    {
        win->cursor = want;
        wm_window_send(&win->wm, WM_REQ_CURSOR, want, NULL);
    }
    if (win->hover && win->hover->ops->event)
    {
        struct vui_event leave = { .type = VUI_POINTER_LEAVE, .x = -1, .y = -1 };
        win->hover->ops->event(win->hover, &leave);
    }
    tip_hide(win);
    win->hover = w;
    if (tip_owner(w))
        win->tip_timer = vui_timer(win, 600, false, tip_fire, NULL);
}

static int deliver(vui_widget *w, const struct vui_event *e)
{
    return w && w->ops->event ? w->ops->event(w, e) : 0;
}

static void on_pointer(vui_window *win, int x, int y, int buttons)
{
    vui_widget *under = hit(win->root, x, y);
    vui_widget *target = win->grab ? win->grab : under;
    if (!win->grab)
        set_hover(win, under);
    struct vui_event e = { .type = VUI_POINTER_MOVE, .x = x, .y = y, .mods = win->mods };
    if (x != win->pointer_x || y != win->pointer_y || buttons == win->buttons)
        deliver(target, &e);
    win->pointer_x = x;
    win->pointer_y = y;
    if (buttons)
        tip_hide(win); // a press: not over the menu it opens
    for (int b = 0; b < 3; b++)
    {
        int bit = 1 << b;
        if (!((buttons ^ win->buttons) & bit))
            continue;
        e.button = b;
        if (b == 0 && (buttons & bit) && !win->grab && toolbar_empty_at(win, under, y)) // wm takes the pointer from here
            wm_window_send(&win->wm, WM_REQ_POPUP, TOOLBAR_PRESSED, NULL);
        else if (buttons & bit)
        {
            if (!win->grab)
            {
                win->grab = under;
                for (vui_widget *f = under; f; f = f->parent) // the keys go to what was clicked
                    if (f->flags & VUI_FOCUSABLE)
                    {
                        vui_focus(f);
                        break;
                    }
            }
            e.type = VUI_POINTER_DOWN;
            long long now = now_ms();
            bool again = now - win->last_down_ms < double_click_ms && b == win->last_down_button
                         && abs(x - win->last_down_x) <= 4 && abs(y - win->last_down_y) <= 4;
            e.clicks = again && win->last_down_ms >= 0 ? 2 : 1;
            win->last_down_ms = e.clicks == 2 ? -1 : now; // a third press starts over
            win->last_down_x = x;
            win->last_down_y = y;
            win->last_down_button = b;
            deliver(win->grab, &e);
        }
        else
        {
            e.type = VUI_POINTER_UP;
            deliver(win->grab ? win->grab : target, &e);
        }
    }
    win->buttons = buttons;
    if (buttons == 0 && win->grab)
    {
        win->grab = NULL;
        set_hover(win, hit(win->root, x, y)); // the pointer may have left what it pressed
    }
}

// the first code point of a UTF-8 string, 0 if empty or not valid
static int utf8_first(const char *s)
{
    unsigned char c = (unsigned char)s[0];
    int n = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
    if (n < 0)
        return 0;
    int cp = n == 0 ? c : c & (0x3F >> n);
    for (int i = 1; i <= n; i++)
    {
        if (((unsigned char)s[i] & 0xC0) != 0x80)
            return 0;
        cp = cp << 6 | ((unsigned char)s[i] & 0x3F);
    }
    return cp;
}

static bool alive(vui_window *win);
static vui_window *modal_win;

// M37e, UI.md's dialogs: a key nothing took. Enter presses the default button; Esc presses Cancel or No, or closes a
// message box
// ---- the screen reader (M64) ----
#define MAX_TABS 16
struct tabs // (M32b, below)
{
    struct box box; // a vertical box: the strip with the tabs, then the pages (one shown, the rest VUI_HIDDEN)
    vui_widget *strip;
    int count, selected, hover, hover_x;
    struct tab { vui_widget *page; char *name; } tab[MAX_TABS];
    void (*on_close)(vui_widget *tabs, int index, void *ctx);
    void *close_ctx;
};
static const struct vui_ops strip_ops;

void vui_name(vui_widget *w, const char *name)
{
    free(w->name);
    w->name = xstrdup(name);
}

// the text of the label before w in its box, or before the box
static const char *label_before(vui_widget *w)
{
    for (int up = 0; w->parent && up < 2; up++, w = w->parent)
    {
        const char *text = NULL;
        for (vui_widget *k = w->parent->first; k && k != w; k = k->next)
            if (k->ops == &label_ops && ((struct label *)k)->text[0])
                text = ((struct label *)k)->text;
        if (text)
            return text;
    }
    return "";
}

void vui_describe(vui_widget *w, char *out, size_t n)
{
    const char *name = w->name ? w->name : "", *role = "", *value = "";
    char number[160];
    if (w->ops == &label_ops)
        name = w->name ? name : ((struct label *)w)->text;
    else if (w->ops == &button_ops)
    {
        name = w->name ? name : ((struct button *)w)->text;
        role = _("button");
        if (w->parent && ((struct box *)w->parent)->horizontal && w->parent->ops == &box_ops && w->parent->first != w && w->parent->first->ops == &label_ops)
            value = ((struct label *)w->parent->first)->text; // Settings: "Dark, button, Theme"
        if (w->flags & VUI_DISABLED)
            value = _("unavailable");
    }
    else if (w->ops == &strip_ops)
    {
        struct tabs *t = (struct tabs *)w->parent;
        name = t->count ? t->tab[t->selected].name : "";
        role = _("tab");
    }
    else if (w->ops == &checkbox_ops)
    {
        struct checkbox *c = (struct checkbox *)w;
        name = w->name ? name : c->text[0] ? c->text : label_before(w);
        role = _("switch");
        value = c->checked ? _("On") : _("Off");
    }
    else if (w->ops == &slider_ops)
    {
        name = w->name ? name : label_before(w);
        role = _("slider");
        snprintf(number, sizeof(number), "%d", ((struct slider *)w)->value);
        value = number;
    }
    else if (w->ops == &textbox_ops)
    {
        struct textbox *t = (struct textbox *)w;
        name = w->name ? name : label_before(w);
        role = t->password ? _("password field") : _("text field");
        value = t->password ? "" : t->buf;
    }
    else if (w->ops == &list_ops)
    {
        struct list *l = (struct list *)w;
        name = w->name ? name : label_before(w);
        role = _("list");
        int nth = 0, rows = 0;
        for (int i = 0; i < l->n; i++)
            if (!is_heading(l, i))
                rows++, nth += i <= l->selected;
        snprintf(number, sizeof(number), "%.100s, %d / %d", l->selected >= 0 ? l->items[l->selected] : "", nth, rows);
        for (char *c = number; *c; c++) // a row's cells
            *c = *c == '\t' ? ' ' : *c;
        value = number;
        if (l->selected >= 0) // moving through it: the row first
        {
            snprintf(out, n, "%s, %s%s%s", number, name, name[0] ? ", " : "", role);
            return;
        }
    }
    snprintf(out, n, "%s%s%s%s%s", name, name[0] && role[0] ? ", " : "", role, value[0] ? ", " : "", value);
}

static void say_widget(char how, vui_widget *w)
{
    char text[READER_LINE];
    vui_describe(w, text, sizeof(text));
    if (text[0] && w->win->active)
        reader_send(how, text);
}

void vui_say_more(vui_widget *w, const char *text)
{
    if (w->win->active && w->win->focus == w)
        reader_send(READER_THEN, text);
}

void vui_say(const char *text, int n)
{
    char say[READER_LINE];
    snprintf(say, sizeof(say), "%.*s", n < 0 ? (int)strlen(text) : n, text);
    reader_send(READER_NOW, say[0] == '\0' ? _("empty") : strspn(say, " \t\n") < strlen(say) ? say : say[0] == ' ' ? _("space") : _("new line"));
}

static vui_window *modal_win;

static void say_window(vui_window *win) // it has the keys now: its title, a dialog's texts, and where the focus is
{
    reader_send(READER_NOW, win->title);
    for (vui_widget *k = win->root->first; k && win == modal_win; k = k->next)
        if (k->ops == &label_ops)
            say_widget(READER_THEN, k);
    if (win->focus)
        say_widget(READER_THEN, win->focus);
}

static struct button *find_button(vui_widget *w, const char *text)
{
    if (w->flags & VUI_HIDDEN)
        return NULL;
    if (w->ops == &button_ops)
    {
        struct button *b = (struct button *)w;
        if (text ? strcmp(b->text, text) == 0 : b->is_default)
            return b;
    }
    for (vui_widget *k = w->first; k; k = k->next)
    {
        struct button *b = find_button(k, text);
        if (b)
            return b;
    }
    return NULL;
}

static void dialog_key(vui_window *win, int code)
{
    struct button *b = NULL;
    if (code == VUI_KEY_ENTER)
        b = find_button(win->root, NULL);
    else if (code == VUI_KEY_ESC && !(b = find_button(win->root, _("Cancel"))) && win == modal_win)
    {
        vui_quit(win);
        return;
    }
    if (b && b->on_click)
        b->on_click(&b->base, b->ctx);
}

static void on_key(vui_window *win, int code, bool pressed, const struct wm_event *from)
{
    switch (code)
    {
    case 42: case 54: win->mods = pressed ? win->mods | VUI_SHIFT : win->mods & ~VUI_SHIFT; return;
    case 29: case 97: win->mods = pressed ? win->mods | VUI_CTRL : win->mods & ~VUI_CTRL; return;
    case 56: case 100: win->mods = pressed ? win->mods | VUI_ALT : win->mods & ~VUI_ALT; return;
    case 58: win->caps ^= pressed; return;
    }
    if (!pressed)
        return;
    win->key_ms = now_ms();
    reader_send(READER_STOP, "");
    if (code == 0 && from->c) // M39b: the input method committed text: every character of it, as typed
    {
        for (const char *s = from->text; *s;)
        {
            struct vui_event k = { .type = VUI_KEY };
            s += utf8_next(s, &k.ch);
            if (!deliver(win->focus, &k) && win->on_key)
                win->on_key(win, &k, win->key_ctx);
        }
        return;
    }
    if (code == 96)
        code = VUI_KEY_ENTER; // the keypad's
    if (code == VUI_KEY_TAB && !(win->focus && (win->focus->flags & VUI_WANTS_TAB)))
    {
        move_focus(win, win->mods & VUI_SHIFT ? -1 : 1);
        return;
    }
    struct vui_event e = { .type = VUI_KEY, .key = code, .mods = win->mods };
    e.ch = from->c ? utf8_first(from->text) : key_char(code, win->mods & VUI_SHIFT, win->caps);
    if (deliver(win->focus, &e))
        return;
    if (win->mods == VUI_CTRL && code == 38 && win->pathbar) // Ctrl+L: the path is typed
    {
        path_edit((struct pathbar *)win->pathbar);
        return;
    }
    if (win->mods == VUI_CTRL && (code == 17 || code == 16)) // Ctrl+W closes the window, Ctrl+Q all of the program's
    {
        struct wm_event close = { .type = WM_CLOSE };
        vui_window *all[MAX_WINDOWS];
        int n = nwindows;
        memcpy(all, windows, sizeof(all));
        if (code == 17)
            vui_handle_event(win, &close);
        for (int i = n - 1; i >= 0 && code == 16; i--)
            if (alive(all[i]))
                vui_handle_event(all[i], &close);
        return;
    }
    if (win->on_key)
        win->on_key(win, &e, win->key_ctx);
    else if (code == VUI_KEY_ENTER || code == VUI_KEY_ESC)
        dialog_key(win, code);
}

static vui_window *modal_win; // the newest message box, confirm or file dialog: the program's other windows get no input while it is open
static vui_window *last_menu; // the menu a menu bar opened last
static bool logging_out;      // the last WM_CLOSE was a log out's

bool vui_logging_out(void) { return logging_out; }

void vui_handle_event(vui_window *win, const struct wm_event *wm_e)
{
    struct wm_event scaled = *wm_e; // coordinates and sizes in logical pixels (a pointer that left is -1, -1)
    const struct wm_event *e = &scaled;
    int s = win->scale; // quarters
    if (s != 4)
    {
        if (e->type == WM_POINTER || e->type == WM_DROP)
            scaled.a = scaled.a < 0 ? scaled.a : scaled.a * 4 / s, scaled.b = scaled.b < 0 ? scaled.b : scaled.b * 4 / s;
        else if (e->type == WM_SCROLL)
            scaled.b = scaled.b < 0 ? scaled.b : scaled.b * 4 / s, scaled.c = scaled.c < 0 ? scaled.c : scaled.c * 4 / s;
        else if (e->type == WM_RESIZE)
            scaled.a = scaled.a * 4 / s, scaled.b = scaled.b * 4 / s;
    }
    bool input = e->type == WM_KEY || e->type == WM_POINTER || e->type == WM_SCROLL || e->type == WM_DROP;
    if (input && modal_win && modal_win != win && win->over != modal_win && !modal_win->quit && alive(modal_win))
    {
        // shortcut: the blocked window is not raised over the dialog; it does nothing but move
        if (e->type == WM_POINTER && e->c == 1 && win->buttons == 0 && toolbar_empty_at(win, hit(win->root, e->a, e->b), e->b))
            wm_window_send(&win->wm, WM_REQ_POPUP, TOOLBAR_PRESSED, NULL);
        if (e->type == WM_POINTER && !win->grab)
            win->buttons = e->c & 7;
        return;
    }
    switch (e->type)
    {
    case WM_KEY:
        on_key(win, e->a, e->b != 0, e);
        break;
    case WM_POINTER:
        on_pointer(win, e->a, e->b, e->c & 7);
        break;
    case WM_SCROLL:
    {
        struct vui_event s = { .type = VUI_SCROLL, .x = e->b, .y = e->c, .delta = e->a, .mods = win->mods };
        for (vui_widget *w = hit(win->root, e->b, e->c); w; w = w->parent)
            if (deliver(w, &s))
                break;
        break;
    }
    case WM_DROP:
        if (win->on_drop && e->c == 0)
            win->on_drop(win, e->a, e->b, win->drop_ctx);
        else if (win->on_event && e->c != 0) // the dock: a drag moves over it, or one of its own ended on the desktop
            win->on_event(win, e, win->event_ctx);
        break;
    case WM_RESIZE:
        if (win->desk_h) // the screen's new size
        {
            win->screen_w = wm_e->a, win->desk_h = wm_e->b;
            vui_window_fit(win);
        }
        else if (e->a > 0 && e->b > 0 && (size_t)(e->a * s / 4) * (e->b * s / 4) * 4 <= win->size && (e->a != win->w || e->b != win->h))
        {
            win->w = e->a;
            win->h = e->b;
            win->cx1 = win->w;
            win->cy1 = win->h;
            win->need_layout = true;
        }
        if (win->glass && wm_e->c > 0) // wm says the screen's size with the panel's, or alone: the dock's and a dialog's place follow too
            screen_size[0] = wm_e->a, screen_size[1] = wm_e->c, glass_again();
        break;
    case WM_PREEDIT: // M39b: drawn by the focused textbox; a program with its own text widget gets it too
        // shortcut: Edit's text area does not draw it (only the commit shows there); draw it when someone misses it
        snprintf(win->preedit, sizeof(win->preedit), "%s", e->text);
        if (win->focus)
            vui_invalidate(win->focus);
        if (win->on_event)
            win->on_event(win, e, win->event_ctx);
        break;
    case WM_FOCUS:
        win->caret_sent[2] = -1; // told again when the caret is drawn
        win->active = e->a != 0;
        if (!win->active)
            win->mods = 0; // their releases go to another window: Ctrl+O's dialog
        if (!win->active && win->pathbar)
            suggest_end((struct pathbar *)win->pathbar);
        if (win->focus)
            vui_invalidate(win->focus);
        if (win->toolbar)
            vui_invalidate(win->toolbar);
        if (win->active)
            say_window(win);
        break;
    case WM_MENU:
        if (e->c == 1) // an item picked in the panel
        {
            if (e->a >= 0 && e->a < win->nmenu_items)
                menubar_pick(win->menu_items[e->a].bar_item, win->menu_items[e->a].item);
        }
        else if (win->on_event)
            win->on_event(win, e, win->event_ctx);
        break;
    case WM_RELOAD:
        theme_tick(NULL, NULL);
        if (win->desk_h || win->glass)
            wall_settings(), vui_invalidate(win->root); // the wallpaper may be another
        glass_again();
        if (win->on_event) // the panel reads its own settings too
            win->on_event(win, e, win->event_ctx);
        break;
    case WM_CLOSE:
        logging_out = e->a == 1;
        if (win->on_close)
            win->on_close(win, win->close_ctx);
        else if (!win->desk_h || win->glass) // Ctrl+W and Ctrl+Q leave the desktop
            win->quit = true;
        break;
    default:
        if (win->on_event)
            win->on_event(win, e, win->event_ctx);
        break;
    }
}

// ---- timers, descriptors and the loop ----

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int vui_timer(vui_window *win, int ms, bool repeat, vui_window_cb cb, void *ctx)
{
    for (int i = 0; i < MAX_TIMERS; i++)
        if (win->timers[i].id == 0)
        {
            win->timers[i] = (struct timer){ win->next_timer++, now_ms() + ms, ms > 0 ? ms : 1, repeat, cb, ctx };
            return win->timers[i].id;
        }
    return -1;
}

void vui_timer_cancel(vui_window *win, int id)
{
    for (int i = 0; i < MAX_TIMERS; i++)
        if (win->timers[i].id == id)
            win->timers[i].id = 0;
}

int vui_watch_fd(vui_window *win, int fd, void (*cb)(vui_window *win, int fd, void *ctx), void *ctx)
{
    for (int i = 0; i < MAX_WATCHES; i++)
        if (win->watches[i].fd < 0)
        {
            win->watches[i] = (struct watch){ fd, cb, ctx };
            return 0;
        }
    return -1;
}

void vui_unwatch_fd(vui_window *win, int fd)
{
    for (int i = 0; i < MAX_WATCHES; i++)
        if (win->watches[i].fd == fd)
            win->watches[i].fd = -1;
}

// everything wm has sent; -1 if it went away
static int read_events(vui_window *win)
{
    struct wm_event e;
    for (;;)
    {
        long n = read(win->wm.events, &e, sizeof(e));
        if (n == 0)
            return -1;
        if (n != (long)sizeof(e))
            return 0; // nothing waiting (EAGAIN)
        vui_handle_event(win, &e);
    }
}

static void popup_closed(vui_window *win)
{
    vui_window_cb cb = win->on_closed;
    win->on_closed = NULL;
    if (cb)
        cb(win, win->closed_ctx);
}

// closes a window of this program (not for the program's first, whose descriptors the program owns)
void vui_window_close(vui_window *win)
{
    popup_closed(win);
    tip_hide(win);
    for (int i = 0; i < nwindows; i++)
        if (windows[i] == win)
        {
            windows[i] = windows[--nwindows];
            break;
        }
    for (int i = 0; i < nwindows; i++)
        if (windows[i]->over == win)
            windows[i]->over = win->over;
    if (modal_win == win)
        modal_win = win->over; // a file dialog that asked or complained
    if (last_menu == win)
        last_menu = NULL;
    if (win->px != win->shm)
        free(win->px);
    free(win->glide.old);
    free(win->glass_px);
    munmap(win->shm, win->size);
    wm_close_window(&win->wm);
    struct vui_widget *root = win->root;
    win->root = NULL;
    free_tree(root);
    free(win);
}

static bool alive(vui_window *win)
{
    for (int i = 0; i < nwindows; i++)
        if (windows[i] == win)
            return true;
    return false;
}

int vui_run(vui_window *main)
{
    while (!main->quit)
    {
        // draw what changed; a window that asked to quit (its close box) is closed, unless it is the one we run for
        for (int i = 0; i < nwindows; i++)
        {
            vui_window *w = windows[i];
            if (w->quit && w != main)
            {
                vui_window_close(w);
                i--;
            }
            else if (vui_update(w) < 0)
                return -1;
        }
        if (main->quit)
            break;

        struct pollfd fds[MAX_WINDOWS * (1 + MAX_WATCHES)];
        struct { vui_window *win; int watch; } who[MAX_WINDOWS * (1 + MAX_WATCHES)]; // watch -1: wm's events
        int n = 0;
        long long next = -1, now = now_ms();
        for (int i = 0; i < nwindows; i++)
        {
            vui_window *w = windows[i];
            who[n] = (typeof(who[0])){ w, -1 };
            fds[n++] = (struct pollfd){ .fd = w->wm.events, .events = POLLIN };
            for (int k = 0; k < MAX_WATCHES; k++)
                if (w->watches[k].fd >= 0)
                {
                    who[n] = (typeof(who[0])){ w, k };
                    fds[n++] = (struct pollfd){ .fd = w->watches[k].fd, .events = POLLIN };
                }
            for (int k = 0; k < MAX_TIMERS; k++)
                if (w->timers[k].id && (next < 0 || w->timers[k].due < next))
                    next = w->timers[k].due;
        }
        int timeout = next < 0 ? -1 : next <= now ? 0 : (int)(next - now);
        if (poll(fds, n, timeout) < 0 && errno != EINTR)
            return -1;

        for (int k = 0; k < n; k++)
        {
            vui_window *w = who[k].win;
            if (!(fds[k].revents & (POLLIN | POLLHUP | POLLERR)) || !alive(w))
                continue;
            if (who[k].watch < 0)
            {
                if (read_events(w) < 0)
                    return -1;
            }
            else
            {
                struct watch wt = w->watches[who[k].watch];
                if (wt.fd == fds[k].fd) // a callback may have dropped it
                    wt.cb(w, wt.fd, wt.ctx);
            }
        }
        now = now_ms();
        vui_window *snapshot[MAX_WINDOWS];
        int count = nwindows;
        memcpy(snapshot, windows, sizeof(snapshot));
        for (int j = 0; j < count; j++)
            for (int i = 0; i < MAX_TIMERS && alive(snapshot[j]); i++)
            {
                struct timer t = snapshot[j]->timers[i];
                if (t.id == 0 || t.due > now)
                    continue;
                if (t.repeat)
                    snapshot[j]->timers[i].due = now + t.interval;
                else
                    snapshot[j]->timers[i].id = 0;
                t.cb(snapshot[j], t.ctx);
            }
    }
    return 0;
}

// ---- desktop integration (M32b) ----

// The image clipboard: /tmp/clipboard-image-<uid>, two ints (width, height) and the pixels.
// shortcut: separate from the text clipboard (copying one doesn't clear the other), at most 16 Mpixels
void vui_clipboard_set_image(const uint32_t *pixels, int width, int height)
{
    char path[64];
    snprintf(path, sizeof(path), "/tmp/clipboard-image-%d", (int)getuid());
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return;
    int size[2] = { width, height };
    if (write(fd, size, sizeof(size)) != sizeof(size))
        width = 0;
    for (size_t done = 0, n = (size_t)width * height * 4; done < n;)
    {
        long w = write(fd, (const char *)pixels + done, n - done);
        if (w <= 0)
            break;
        done += w;
    }
    close(fd);
}

uint32_t *vui_clipboard_get_image(int *width, int *height)
{
    char path[64];
    snprintf(path, sizeof(path), "/tmp/clipboard-image-%d", (int)getuid());
    int fd = open(path, O_RDONLY), size[2];
    if (fd < 0)
        return NULL;
    uint32_t *px = NULL;
    if (read(fd, size, sizeof(size)) == sizeof(size) && size[0] > 0 && size[1] > 0 && (long)size[0] * size[1] <= 16L << 20)
    {
        size_t n = (size_t)size[0] * size[1] * 4, done = 0;
        px = xcalloc(n);
        while (done < n)
        {
            long r = read(fd, (char *)px + done, n - done);
            if (r <= 0)
                break;
            done += r;
        }
        if (done < n)
        {
            free(px);
            px = NULL;
        }
        *width = size[0];
        *height = size[1];
    }
    close(fd);
    return px;
}

// Any other kind of data on the clipboard, by MIME type ("text/html", "application/x-foo"): one file each in
// /tmp/clipboard-<uid>-<type with / as _>. shortcut: nothing clears the others, no limit on size, and the text and
// image calls above keep their own files
static bool clip_data_path(const char *mime, char *path, size_t size)
{
    char type[48];
    if (mime[0] == '\0' || strlen(mime) >= sizeof(type) || strstr(mime, ".."))
        return false;
    size_t i = 0;
    for (; mime[i]; i++)
        type[i] = mime[i] == '/' ? '_' : mime[i];
    type[i] = '\0';
    return snprintf(path, size, "/tmp/clipboard-%d-%s", (int)getuid(), type) < (int)size;
}

void vui_clipboard_set_data(const char *mime, const void *data, size_t len)
{
    char path[96];
    if (!clip_data_path(mime, path, sizeof(path)))
        return;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return;
    for (size_t done = 0; done < len;)
    {
        long w = write(fd, (const char *)data + done, len - done);
        if (w <= 0)
            break;
        done += w;
    }
    close(fd);
}

void *vui_clipboard_get_data(const char *mime, size_t *len)
{
    char path[96];
    struct stat st;
    if (!clip_data_path(mime, path, sizeof(path)) || stat(path, &st) != 0 || st.st_size < 0 || st.st_size > (64L << 20))
        return NULL;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    char *buf = xcalloc((size_t)st.st_size + 1);
    size_t done = 0;
    while (done < (size_t)st.st_size)
    {
        long r = read(fd, buf + done, (size_t)st.st_size - done);
        if (r <= 0)
            break;
        done += r;
    }
    close(fd);
    *len = done;
    return buf;
}

// the program for a file: the line "extension program" of /usr/share/associations that matches its extension, else edit
static void read_bundles_in(const char *dir, struct vui_bundle *out, int max, int *n)
{
    DIR *d = opendir(dir);
    for (struct dirent *e; d != NULL && *n < max && (e = readdir(d)) != NULL;)
    {
        size_t len = strlen(e->d_name);
        if (e->d_name[0] == '.' || len < 5 || strcmp(e->d_name + len - 4, ".app") != 0)
            continue;
        struct vui_bundle *b = &out[*n];
        memset(b, 0, sizeof(*b));
        snprintf(b->path, sizeof(b->path), "%s/%s", dir, e->d_name);
        char info[300], line[256], exec[128] = "";
        snprintf(info, sizeof(info), "%s/Info", b->path);
        FILE *f = fopen(info, "r");
        while (f && fgets(line, sizeof(line), f))
        {
            line[strcspn(line, "\n")] = '\0';
            if (strncmp(line, "id=", 3) == 0)
                snprintf(b->id, sizeof(b->id), "%s", line + 3);
            else if (strncmp(line, "name=", 5) == 0)
                snprintf(b->name, sizeof(b->name), "%s", line + 5);
            else if (strncmp(line, "exec=", 5) == 0)
                snprintf(exec, sizeof(exec), "%s", line + 5);
            else if (strncmp(line, "types=", 6) == 0)
                snprintf(b->types, sizeof(b->types), "%s", line + 6);
            else if (strncmp(line, "version=", 8) == 0)
                snprintf(b->version, sizeof(b->version), "%s", line + 8);
            else if (strncmp(line, "feed=", 5) == 0)
                snprintf(b->feed, sizeof(b->feed), "%s", line + 5);
            else if (strncmp(line, "permissions=", 12) == 0)
                snprintf(b->permissions, sizeof(b->permissions), "%s", line + 12);
        }
        if (f)
            fclose(f);
        if (exec[0] == '\0' || exec[0] == '/' || strstr(exec, "..")) // the program is inside the bundle
            continue;
        snprintf(b->exec, sizeof(b->exec), "%s/%s", b->path, exec);
        if (b->name[0] == '\0')
            snprintf(b->name, sizeof(b->name), "%.*s", (int)(len - 4), e->d_name);
        (*n)++;
    }
    if (d)
        closedir(d);
}

int vui_bundles(struct vui_bundle *out, int max)
{
    int n = 0;
    char mine[256];
    read_bundles_in("/Applications", out, max, &n);
    if (getenv("HOME"))
    {
        snprintf(mine, sizeof(mine), "%s/Applications", getenv("HOME"));
        read_bundles_in(mine, out, max, &n);
    }
    return n;
}

const char *vui_association(const char *path)
{
    static char program[sizeof(((struct vui_bundle *)0)->path) * 2 + 8];
    const char *ext = strrchr(path, '.');
    strcpy(program, "edit");
    FILE *f = ext && !strchr(ext, '/') ? fopen("/usr/share/associations", "r") : NULL;
    char line[128], name[64], prog[64];
    bool found = false;
    while (f && fgets(line, sizeof(line), f))
        if (line[0] != '#' && sscanf(line, "%63s %63s", name, prog) == 2 && strcasecmp(name, ext + 1) == 0)
        {
            strcpy(program, prog);
            found = true;
            break;
        }
    if (f)
        fclose(f);
    static struct vui_bundle bundles[32];
    int n = found || ext == NULL || strchr(ext, '/') ? 0 : vui_bundles(bundles, 32);
    for (int i = 0; i < n && !found; i++)
        for (char *t = bundles[i].types, *end; *t && !found; t = *end ? end + 1 : end)
        {
            end = t + strcspn(t, " ");
            if ((size_t)(end - t) == strlen(ext + 1) && strncasecmp(t, ext + 1, end - t) == 0)
                strcpy(program, "velrun "), wm_quote(program + 7, sizeof(program) - 7, bundles[i].path), found = true; // M54c: its permissions
        }
    return program;
}

int vui_open_file(const char *path)
{
    char word[2 * PATH_MAX], cmd[sizeof(word) + 512];
    struct stat st;
    bool folder = stat(path, &st) == 0 && S_ISDIR(st.st_mode);
    snprintf(cmd, sizeof(cmd), "%s %s", folder ? "files" : vui_association(path), wm_quote(word, sizeof(word), path));
    return wm_spawn(cmd);
}

static void message_ok(vui_widget *w, void *ctx)
{
    (void)w;
    vui_quit(ctx);
}

int vui_cut_off(vui_widget *w)
{
    int n = 0;
    if (w->flags & VUI_HIDDEN)
        return 0;
    if (w->ops == &label_ops || w->ops == &button_ops || w->ops == &checkbox_ops)
        n = w->w < w->pw;
    for (vui_widget *k = w->first; k; k = k->next)
        n += vui_cut_off(k) + (w->win && w->w && !(k->flags & VUI_HIDDEN) && !(w->flags & VUI_CLIP) && (k->x < w->x || k->x + k->w > w->x + w->w));
    return n;
}

#define DIALOG_ASKS 0x100 // a flag of the picture: vui_confirm's

// a dialog's picture, its question (or its title) and the rest of its text, in the middle of a window without a bar
static void dialog_icon_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = *ph = 48; }

static void dialog_icon_draw(vui_widget *w)
{
    const char *app = program_invocation_short_name;
    int x = w->x + (w->w - 48) / 2;
    if (strcmp(app, "panel") == 0 || strcmp(app, "greeter") == 0) // no apps; they ask before the session or the computer ends
        vui_icon(w->win, w->flags & DIALOG_ASKS ? "power" : "about", x + 2, w->y + 2, 44, palette->text_strong);
    else
        vui_app_icon(w->win, app, x, w->y, 48);
}

static void dialog_text(vui_window *win, const char *title, const char *text, unsigned flags)
{
    static const struct vui_ops ops = { dialog_icon_measure, NULL, dialog_icon_draw, NULL, NULL };
    vui_widget *root = vui_root(win);
    size_t size = 2 * strlen(text) + 1;
    char *lines = xcalloc(size), head[200];
    const char *asks = strstr(text, "? "), *rest = asks ? asks + 2 : text;
    bool all = asks == NULL && text[0] && text[strlen(text) - 1] == '?';
    vui_window_card(win);
    vui_window_glass(win, false);
    win->glass = GLASS_CARD;
    vui_box_set(root, 20, 10);
    vui_widget *icon = new_widget(sizeof(vui_widget), root, &ops);
    icon->flags |= flags;
    if (asks || all)
    {
        snprintf(lines, size, "%.*s", asks ? (int)(asks + 1 - text) : (int)strlen(text), text);
    }
    vui_wrap(head, sizeof(head), asks || all ? lines : title, VUI_TITLE, 300);
    vui_widget *l = vui_label(root, head);
    vui_label_look(l, VUI_TITLE, VUI_COLOUR(text_strong));
    vui_label_centre(l);
    if (!all)
    {
        bool list = strchr(rest, '\n') != NULL; // its lines are as they are
        vui_wrap(lines, size, rest, VUI_NORMAL, list ? 560 : 300);
        l = vui_label(root, lines);
        if (!list)
            vui_label_centre(l);
    }
    vui_gap(root, 4);
    free(lines);
}

vui_window *vui_message_box(const char *title, const char *text)
{
    vui_window *win = vui_window_new(title, 0, 0);
    if (win)
    {
        dialog_text(win, title, text, 0);
        vui_button_set_default(vui_button(vui_root(win), _("OK"), message_ok, win));
        win->over = vui_modal_window();
        modal_win = win;
    }
    return win;
}

// A question with Yes and No; yes(ctx) runs on Yes. Modal like the message box.
struct confirm
{
    vui_window *win;
    void (*yes)(void *ctx);
    void *ctx;
};

static void confirm_yes(vui_widget *w, void *ctx)
{
    (void)w;
    struct confirm *c = ctx;
    vui_quit(c->win);
    c->yes(c->ctx);
}

static void confirm_no(vui_widget *w, void *ctx)
{
    (void)w;
    vui_quit(((struct confirm *)ctx)->win);
}

vui_window *vui_confirm(const char *title, const char *text, const char *action, void (*yes)(void *ctx), void *ctx)
{
    vui_window *win = vui_window_new(title, 0, 0);
    if (win == NULL)
        return NULL;
    struct confirm *c = xcalloc(sizeof(*c)); // shortcut: not freed (a few bytes per question)
    c->win = win, c->yes = yes, c->ctx = ctx;
    dialog_text(win, title, text, DIALOG_ASKS);
    vui_widget *row = vui_hbox(vui_root(win)), *no, *yes_button;
    vui_box_set(row, 0, 10);
    no = vui_button(row, _("Cancel"), confirm_no, c); // first, so it has the focus too: Enter alone never loses anything
    yes_button = vui_button(row, action, confirm_yes, c);
    ((struct button *)yes_button)->danger = true;
    ((struct button *)no)->least_w = ((struct button *)yes_button)->least_w = imax(115, imax(vui_text_width(action), vui_text_width(_("Cancel"))) + 24);
    vui_expand(no), vui_expand(yes_button);
    win->over = vui_modal_window();
    modal_win = win;
    return win;
}

// M43: where to print. The printer's URI, from $PRINTER or /etc/printer to start with; Print calls cb with it
struct print_dialog
{
    vui_window *win;
    vui_widget *uri, *found;  // found: the network's printers (lpfind)
    char uris[16][160], lines[4096];
    int nuris;
    size_t have;
    pid_t finder;
    vui_path_cb cb;
    void *ctx;
};

static void print_go(vui_widget *w, void *ctx)
{
    (void)w;
    struct print_dialog *p = ctx;
    char uri[256];
    snprintf(uri, sizeof(uri), "%s", vui_textbox_text(p->uri));
    vui_quit(p->win);
    if (uri[0])
        p->cb(uri, p->ctx);
}

static void print_choose(vui_widget *w, void *ctx)
{
    struct print_dialog *p = ctx;
    int i = vui_list_selected(w);
    if (i >= 0 && i < p->nuris)
        vui_textbox_set_text(p->uri, p->uris[i]);
}

static void print_found(vui_window *win, int fd, void *ctx) // lpfind's lines, all of them at its end
{
    struct print_dialog *p = ctx;
    ssize_t n = read(fd, p->lines + p->have, sizeof(p->lines) - 1 - p->have);
    if (n > 0)
    {
        p->have += (size_t)n;
        return;
    }
    vui_unwatch_fd(win, fd);
    close(fd);
    waitpid(p->finder, NULL, 0);
    vui_list_clear(p->found);
    char *rest = p->lines;
    for (char *line; p->nuris < 16 && (line = strsep(&rest, "\n")) != NULL;)
    {
        char *tab = strchr(line, '\t');
        if (tab == NULL)
            continue;
        *tab = '\0';
        snprintf(p->uris[p->nuris++], sizeof(p->uris[0]), "%s", line);
        vui_list_add(p->found, tab + 1);
    }
    if (p->nuris == 0)
        vui_list_add(p->found, _("No printer was found; type its address"));
    else if (vui_textbox_text(p->uri)[0] == '\0')
        vui_list_select(p->found, 0), vui_textbox_set_text(p->uri, p->uris[0]);
}

static void print_find(struct print_dialog *p)
{
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0)
        return;
    if ((p->finder = fork()) == 0)
    {
        dup2(fds[1], 1);
        execl("/bin/lpfind", "lpfind", (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    vui_watch_fd(p->win, fds[0], print_found, p);
}

static void print_cancel(vui_widget *w, void *ctx)
{
    (void)w;
    vui_quit(((struct print_dialog *)ctx)->win);
}

vui_window *vui_print_dialog(const char *title, vui_path_cb cb, void *ctx)
{
    vui_window *win = vui_window_new(title, 0, 0);
    if (win == NULL)
        return NULL;
    struct print_dialog *p = xcalloc(sizeof(*p)); // shortcut: not freed (a few bytes per print)
    p->win = win, p->cb = cb, p->ctx = ctx;
    char uri[256] = "";
    const char *env = getenv("PRINTER");
    FILE *f = env && env[0] ? NULL : fopen("/etc/printer", "r");
    if (env && env[0])
        snprintf(uri, sizeof(uri), "%s", env);
    else if (f && fgets(uri, sizeof(uri), f))
        uri[strcspn(uri, "\r\n")] = '\0';
    if (f)
        fclose(f);
    vui_label(vui_root(win), _("Printers on this network:"));
    p->found = vui_list(vui_root(win), 4, print_choose, p);
    vui_list_add(p->found, _("Looking\u2026"));
    vui_label(vui_root(win), _("Printer (ipp://host/path):"));
    p->uri = vui_textbox(vui_root(win), 36);
    vui_textbox_set_text(p->uri, uri);
    vui_textbox_on_enter(p->uri, print_go, p);
    vui_widget *row = vui_hbox(vui_root(win));
    vui_button_set_default(vui_button(row, _("Print"), print_go, p));
    vui_button(row, _("Cancel"), print_cancel, p);
    vui_focus(p->uri);
    modal_win = win;
    print_find(p);
    return win;
}

#define DIALOG_PICTURE 168
struct dialog
{
    vui_window *win;
    vui_widget *list, *path, *name, *up, *eye, *ok, *places, *picture, *about;
    char dir[PATH_MAX];
    bool save, hidden; // hidden: names that start with a dot too
    char filter[64];   // suffixes, space separated (".png .jpg"), or empty: all files; folders always show
    int ndirs;         // the list's first rows are folders
    struct paths shown; // the places' rows
    uint32_t *px;      // the selected file's picture, px_w x px_h pixels of the screen, or NULL
    int px_w, px_h, later; // later: the timer that makes it
    const char *icon;  // shown when there is no picture, or NULL
    vui_path_cb cb;
    void *ctx;
};

static int dialog_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

// does `name` end in one of the space separated suffixes (case-insensitively)? An empty list matches all
bool vui_filter_match(const char *filter, const char *name)
{
    if (filter == NULL || filter[0] == '\0')
        return true;
    size_t len = strlen(name);
    for (const char *p = filter; *p;)
    {
        size_t n = strcspn(p, " ");
        if (n > 0 && n <= len && strncasecmp(name + len - n, p, n) == 0)
            return true;
        p += n + (p[n] == ' ');
    }
    return false;
}

static void dialog_full(const struct dialog *d, const char *name, char *out, size_t size)
{
    snprintf(out, size, "%s/%s", strcmp(d->dir, "/") == 0 ? "" : d->dir, name);
}

static void dialog_ready(vui_widget *w, void *ctx) // can the button do anything?
{
    (void)w;
    struct dialog *d = ctx;
    vui_enable(d->ok, vui_textbox_text(d->name)[0] != '\0' || vui_list_selected(d->list) >= 0);
}

static void dialog_set_name(struct dialog *d, const char *name)
{
    vui_textbox_set_text(d->name, name);
    dialog_ready(NULL, d);
}

static const char *dialog_icon(const char *name)
{
    const char *with = vui_association(name);
    return strcmp(with, "view") == 0 ? "image" : strcmp(with, "archive") == 0 ? "archive" : "logs";
}

// ---- its preview: the picture, or a big icon, and the name and size of the selected file ----
struct preview { vui_widget base; struct dialog *d; };
static void preview_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = *ph = DIALOG_PICTURE; }

static void preview_draw(vui_widget *w)
{
    struct dialog *d = ((struct preview *)w)->d;
    fill_round(w->win, w->x, w->y, w->w, w->h, THEME_RADIUS_FIELD, vui_theme.field);
    if (d->px)
        blend(w->win, P(w->win, w->x) + (P(w->win, w->w) - d->px_w) / 2, P(w->win, w->y) + (P(w->win, w->h) - d->px_h) / 2, d->px, d->px_w, d->px_h);
    else if (d->icon)
        vui_app_icon(w->win, d->icon, w->x + (w->w - 64) / 2, w->y + (w->h - 64) / 2, 64);
}

static void preview_destroy(vui_widget *w)
{
    struct dialog *d = ((struct preview *)w)->d;
    free(d->px), d->px = NULL;
    paths_free(&d->shown);
}

static const struct vui_ops preview_ops = { .measure = preview_measure, .draw = preview_draw, .destroy = preview_destroy };

static void dialog_preview(vui_window *win, void *ctx) // a moment after the selection moved: a picture takes a while to decode
{
    (void)win;
    struct dialog *d = ctx;
    int i = vui_list_selected(d->list);
    d->later = 0;
    free(d->px), d->px = NULL;
    d->icon = i < 0 ? NULL : i < d->ndirs ? "folder" : dialog_icon(vui_list_item(d->list, i));
    char text[400] = " ", path[PATH_MAX + 260], size[32];
    struct stat st;
    if (i >= 0)
    {
        dialog_full(d, vui_list_item(d->list, i), path, sizeof(path));
        if (i >= d->ndirs && strcmp(d->icon, "image") == 0)
            d->px = vui_thumbnail(path, P(d->win, DIALOG_PICTURE), &d->px_w, &d->px_h);
        if (i >= d->ndirs && stat(path, &st) == 0)
        {
            double n = (double)st.st_size;
            int unit = 0;
            for (; n >= 1024 && unit < 3; unit++)
                n /= 1024;
            snprintf(size, sizeof(size), unit ? "%.1f %s" : "%.0f %s", n, (const char *[]){ "B", "KB", "MB", "GB" }[unit]);
            snprintf(text, sizeof(text), "%s", size);
        }
    }
    vui_label_set_text(d->about, text);
    vui_invalidate(d->picture);
}

static void dialog_preview_soon(struct dialog *d)
{
    if (d->later)
        vui_timer_cancel(d->win, d->later);
    d->later = vui_timer(d->win, 120, false, dialog_preview, d);
}

static void dialog_show(struct dialog *d)
{
    vui_pathbar_set(d->path, d->dir);
    vui_enable(d->up, strcmp(d->dir, "/") != 0);
    vui_list_clear(d->list);
    int at = -1;
    for (int i = 0; i < d->shown.n; i++)
        if (strcmp(d->shown.path[i], d->dir) == 0)
            at = i;
    vui_list_select(d->places, at);
    char *names[1024], **dirs = names + 512; // shortcut: the first 512 folders and files
    int n = 0, ndirs = 0;
    DIR *dir = opendir(d->dir);
    for (struct dirent *e; dir && (e = readdir(dir)) && n < 512 && ndirs < 512;)
    {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0 || (e->d_name[0] == '.' && !d->hidden))
            continue;
        char full[PATH_MAX + 260];
        struct stat st;
        dialog_full(d, e->d_name, full, sizeof(full));
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode))
            dirs[ndirs++] = xstrdup(e->d_name);
        else if (vui_filter_match(d->filter, e->d_name))
            names[n++] = xstrdup(e->d_name);
    }
    if (dir)
        closedir(dir);
    qsort(dirs, ndirs, sizeof(dirs[0]), dialog_cmp);
    qsort(names, n, sizeof(names[0]), dialog_cmp);
    d->ndirs = ndirs;
    for (int i = 0; i < ndirs + n; i++)
    {
        char *name = i < ndirs ? dirs[i] : names[i - ndirs];
        vui_list_icon(d->list, vui_list_add(d->list, name), i < ndirs ? "folder" : dialog_icon(name));
        free(name);
    }
    dialog_ready(NULL, d);
    dialog_preview_soon(d);
}

static void dialog_pick(struct dialog *d, const char *path)
{
    d->cb(path, d->ctx);
    vui_quit(d->win);
}

struct overwrite
{
    struct dialog *d;
    char path[PATH_MAX + 260];
};

static void dialog_overwrite(void *ctx)
{
    struct overwrite *o = ctx;
    dialog_pick(o->d, o->path);
    free(o);
}

static bool dialog_go(const char *dir, const char *name, void *ctx) // a path typed or clicked: that folder, and the file goes to the name box
{
    struct dialog *d = ctx;
    if (access(dir, R_OK | X_OK) != 0)
        return false;
    snprintf(d->dir, sizeof(d->dir), "%s", dir);
    dialog_show(d);
    if (name)
        dialog_set_name(d, name);
    vui_focus(d->name);
    return true;
}

static void dialog_activate(vui_widget *w, void *ctx);

static void dialog_choose(vui_widget *w, void *ctx)
{
    (void)w;
    struct dialog *d = ctx;
    const char *name = vui_textbox_text(d->name);
    if (name[0] == '\0' && vui_list_selected(d->list) >= 0)
        dialog_activate(d->list, d);
    if (name[0] == '\0')
        return;
    char path[PATH_MAX + 260];
    if (name[0] == '/')
        snprintf(path, sizeof(path), "%s", name);
    else
        dialog_full(d, name, path, sizeof(path));
    struct stat st;
    char dir[PATH_MAX];
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) // a folder is gone into, not opened or replaced
    {
        if (realpath(path, dir) != NULL && dialog_go(dir, "", d))
            return;
        vui_message_box(d->win->title, strerror(errno));
        return;
    }
    if (d->save && stat(path, &st) == 0) // asks before overwriting
    {
        struct overwrite *o = xcalloc(sizeof(*o));
        o->d = d;
        snprintf(o->path, sizeof(o->path), "%s", path);
        if (vui_confirm(_("Save As"), _("That file exists. Replace it?"), _("Replace"), dialog_overwrite, o))
            return;
        free(o);
    }
    dialog_pick(d, path);
}

static void dialog_cancel(vui_widget *w, void *ctx)
{
    (void)w;
    vui_quit(((struct dialog *)ctx)->win);
}

static void dialog_select(vui_widget *w, void *ctx)
{
    struct dialog *d = ctx;
    int i = vui_list_selected(w);
    if (i >= d->ndirs)
        vui_textbox_set_text(d->name, vui_list_item(w, i));
    dialog_ready(NULL, d);
    dialog_preview_soon(d);
}

static void dialog_up(vui_widget *w, void *ctx)
{
    (void)w;
    struct dialog *d = ctx;
    char up[PATH_MAX];
    snprintf(up, sizeof(up), "%s", d->dir);
    *strrchr(up, '/') = '\0';
    dialog_go(up[0] ? up : "/", NULL, d);
}

static void dialog_place(vui_widget *w, void *ctx)
{
    struct dialog *d = ctx;
    int i = vui_list_selected(w);
    if (i >= 0 && !dialog_go(d->shown.path[i], NULL, d))
        dialog_show(d); // the row of the folder that is open
}

static void dialog_hidden(vui_widget *w, void *ctx)
{
    struct dialog *d = ctx;
    d->hidden = !d->hidden;
    vui_button_set_text(w, d->hidden ? _("Don't show hidden files") : _("Show hidden files"));
    dialog_show(d);
}

static void dialog_activate(vui_widget *w, void *ctx)
{
    struct dialog *d = ctx;
    int i = vui_list_selected(w);
    if (i < 0)
        return;
    const char *item = vui_list_item(w, i);
    if (i >= d->ndirs)
    {
        vui_textbox_set_text(d->name, item);
        dialog_choose(w, d);
        return;
    }
    char next[PATH_MAX + 260], resolved[PATH_MAX];
    dialog_full(d, item, next, sizeof(next));
    if (realpath(next, resolved))
    {
        snprintf(d->dir, sizeof(d->dir), "%s", resolved);
        dialog_show(d);
    }
}

// ---- the same dialog, shown from outside a confined app (M54c, files.h) ----

static vui_window outside; // what vui_file_dialog returns then: there is no window here
static struct outside_ask { struct files_ask ask; vui_path_cb cb; void *ctx; bool sent; struct outside_ask *next; } *asks;

static void outside_answer(vui_window *win, int fd, void *ctx)
{
    (void)ctx;
    struct files_answer a = { 0 };
    struct iovec iov = { .iov_base = &a, .iov_len = sizeof(a) };
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
    ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    struct outside_ask *q = asks;
    if (n != sizeof(a) || q == NULL)
    {
        vui_unwatch_fd(win, fd);
        return;
    }
    asks = q->next;
    struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
    if (a.ok && h != NULL && h->cmsg_type == SCM_RIGHTS)
    {
        int file;
        memcpy(&file, CMSG_DATA(h), sizeof(file));
        RAW1(SYS_PATHS_ADD, file); // from here on the path works
        close(file);
        a.path[sizeof(a.path) - 1] = '\0';
        q->cb(a.path, q->ctx);
    }
    free(q);
}

static void outside_send(vui_window *win, void *ctx) // a moment later: the name (vui_file_dialog_name) has come by now
{
    static bool watched;
    int fd = atoi((const char *)ctx);
    if (!watched)
        watched = vui_watch_fd(win, fd, outside_answer, NULL) == 0;
    for (struct outside_ask *q = asks; q != NULL; q = q->next)
        if (!q->sent)
            q->sent = write(fd, &q->ask, sizeof(q->ask)) == sizeof(q->ask);
}

static vui_window *outside_dialog(const char *fd, const char *title, bool save, const char *dir, const char *filter, vui_path_cb cb, void *ctx)
{
    struct outside_ask *q = xcalloc(sizeof(*q)), **p = &asks;
    *q = (struct outside_ask){ .ask = { .save = save }, .cb = cb, .ctx = ctx };
    snprintf(q->ask.title, sizeof(q->ask.title), "%s", title);
    snprintf(q->ask.dir, sizeof(q->ask.dir), "%s", dir ? dir : "");
    snprintf(q->ask.filter, sizeof(q->ask.filter), "%s", filter ? filter : "");
    while (*p)
        p = &(*p)->next;
    *p = q;
    vui_timer(windows[0], 1, false, outside_send, (void *)fd);
    return &outside;
}

// shortcut: the state is not freed when the dialog closes (a few hundred bytes), and it is not modal:
// the window it was opened from still takes input
vui_window *vui_file_dialog(const char *title, bool save, const char *dir, const char *filter, vui_path_cb cb, void *ctx)
{
    const char *files = getenv("VEL_FILES");
    if (files != NULL && nwindows > 0)
        return outside_dialog(files, title, save, dir, filter, cb, ctx);
    struct dialog *d = xcalloc(sizeof(*d));
    d->win = vui_window_new(title, 660, 0);
    if (d->win == NULL)
    {
        free(d);
        return NULL;
    }
    d->save = save;
    snprintf(d->filter, sizeof(d->filter), "%s", filter ? filter : "");
    d->cb = cb;
    d->ctx = ctx;
    if (!dir || !realpath(dir, d->dir))
        strcpy(d->dir, "/");
    vui_widget *root = vui_root(d->win);
    vui_widget *row = vui_hbox(root);
    vui_box_set(row, 0, 6);
    d->up = vui_tool(row, _("Up"), "up", dialog_up, d);
    d->path = vui_pathbar(row, save, dialog_go, d);
    d->eye = vui_tool(row, _("Show hidden files"), "eye", dialog_hidden, d);
    vui_widget *body = vui_hbox(root);
    vui_box_set(body, 0, 8);
    vui_expand(body);
    d->places = vui_list(body, 11, dialog_place, d);
    vui_list_sidebar(d->places);
    vui_name(d->places, _("Places"));
    bool own;
    d->shown = favorites_read(&own);
    for (int i = 0; i < d->shown.n; i++)
    {
        const char *at = d->shown.path[i], *label = place_label(at), *icon = place_icon(label);
        if (!is_folder(at) || strcmp(at, APPS) == 0 || strcmp(icon, "trash") == 0) // nothing to open or save there
            paths_drop(&d->shown, i--);
        else
            vui_list_icon(d->places, vui_list_add(d->places, label), icon);
    }
    d->list = vui_list(body, 11, dialog_select, d);
    vui_expand(d->list);
    vui_name(d->list, _("Files"));
    vui_list_on_activate(d->list, dialog_activate, d);
    vui_widget *side = vui_vbox(body);
    vui_box_set(side, 0, 6);
    d->picture = new_widget(sizeof(struct preview), side, &preview_ops);
    ((struct preview *)d->picture)->d = d;
    d->about = vui_label(side, " ");
    row = vui_hbox(root);
    vui_box_set(row, 0, 6);
    d->name = vui_textbox(row, 24);
    vui_name(d->name, _("Name"));
    vui_expand(d->name);
    vui_textbox_on_enter(d->name, dialog_choose, d);
    vui_textbox_on_change(d->name, dialog_ready, d);
    vui_button(row, _("Cancel"), dialog_cancel, d);
    d->ok = vui_button(row, save ? _("Save") : _("Open"), dialog_choose, d);
    vui_button_set_default(d->ok);
    dialog_show(d);
    vui_focus(d->name);
    modal_win = d->win;
    return d->win;
}

void vui_file_dialog_name(vui_window *dialog, const char *name)
{
    struct outside_ask *q = asks;
    while (dialog == &outside && q != NULL && q->next != NULL)
        q = q->next;
    if (dialog == &outside)
    {
        if (q != NULL)
            snprintf(q->ask.name, sizeof(q->ask.name), "%s", name);
        return;
    }
    vui_textbox_set_text(dialog->focus, name); // the name's box has the focus when the dialog opens
    struct button *ok = find_button(dialog->root, NULL);
    if (ok && name[0])
        vui_enable(&ok->base, true);
}

// ---- themes (M32c) ----
// The theme is `theme` in the settings (<velos/settings.h>), "light" or "dark" (the default). A program that changes a
// setting sends WM_REQ_RELOAD; every window gets WM_RELOAD and the program draws its windows again (M37d).

// the widgets' colours from the desktop's palette (M37a, theme.h)
static struct vui_theme from_palette(const struct vel_theme *t)
{
    return (struct vui_theme){ .bg = t->window, .fg = t->text, .button = t->tile, .button_hot = t->hover,
                               .button_down = t->tile_pressed, .border = t->control_off, .field = t->chrome,
                               .field_fg = t->text, .accent = t->accent, .accent_fg = t->content_dark,
                               .disabled = t->text_faint, .strong = t->text_strong, .accent_on = t->accent_on,
                               // UI.md: in light mode the knobs are white with a 1 px OUTLINE ring
                               .knob = vel_theme_is_light(t) ? 0xFFFFFF : t->text_strong,
                               .knob_ring = vel_theme_is_light(t) ? t->outline : t->text_strong, .icon = t->icon };
}

static const struct vel_theme *palette = &vel_theme_dark;
const struct vel_theme *vui_palette(void) { return palette; }

// the theme in the settings now; false if it is the one already in use
static bool theme_load(void)
{
    char word[16];
    vel_setting("theme", word, sizeof(word), "dark");
    palette = vel_look(vel_theme_named(word));
    struct vui_theme t = from_palette(palette);
    bool changed = memcmp(&t, &vui_theme, sizeof(t)) != 0;
    vui_theme = t;
    return changed;
}

// WM_RELOAD: the scale, double-click time, time zone and theme again
static void theme_tick(vui_window *win, void *ctx)
{
    (void)win, (void)ctx;
    scale_check();
    bool zone = vel_zone_apply();
    if (!theme_load() && !zone)
        return;
    for (int i = 0; i < nwindows; i++)
        vui_invalidate(windows[i]->root);
}

void vui_theme_set(const char *name)
{
    vel_setting_set("theme", strcmp(name, "light") == 0 || strcmp(name, "contrast") == 0 ? name : "dark");
    theme_tick(NULL, NULL);
    tell_reload();
}

// ---- menus (M32b) ----
// A menu is a popup window (wm: WM_REQ_POPUP) with one widget that draws UI.md's menu; a submenu is another, opened from it.

struct menu
{
    vui_widget base;
    struct vui_menu_item *items;
    int n, at;                   // the highlighted item, or -1
    int sub_at;                  // the item whose submenu is open
    struct menu *parent, *child;
    bool icons, closed;
    int timer;                   // opens the submenu under the pointer, or closes another's
    int first_x, first_y;        // where the pointer first was: releasing the button that opened the menu picks nothing
    long long opened_ms;
    vui_menu_cb cb;
    void *ctx;
    struct menu_button *button;  // that opened it, or NULL
};

#define MENU_PAD 5

static bool menu_can_pick(const struct vui_menu_item *i) { return i->text && !(i->flags & (VUI_MENU_SECTION | VUI_MENU_DISABLED)); }
static int menu_item_h(const struct vui_menu_item *i) { return i->text == NULL ? 9 : i->flags & VUI_MENU_SECTION ? 22 : 24; }

static struct vui_menu_item *menu_copy(const struct vui_menu_item *items, int n)
{
    struct vui_menu_item *c = xcalloc((n + 1) * sizeof(*c));
    for (int i = 0; i < n; i++)
    {
        c[i] = items[i];
        c[i].text = items[i].text ? xstrdup(items[i].text) : NULL;
        c[i].keys = items[i].keys ? xstrdup(items[i].keys) : NULL;
        c[i].badge = items[i].badge ? xstrdup(items[i].badge) : NULL;
        c[i].sub = items[i].sub ? menu_copy(items[i].sub, items[i].nsub) : NULL;
    }
    return c;
}

static void menu_free(struct vui_menu_item *items, int n)
{
    for (int i = 0; i < n; i++)
    {
        free((char *)items[i].text);
        free((char *)items[i].keys);
        free((char *)items[i].badge);
        if (items[i].sub)
            menu_free((struct vui_menu_item *)items[i].sub, items[i].nsub);
    }
    free(items);
}

static void menu_measure(vui_widget *w, int *pw, int *ph)
{
    struct menu *m = (struct menu *)w;
    *pw = 180;
    *ph = 2 * MENU_PAD;
    for (int i = 0; i < m->n; i++)
    {
        const struct vui_menu_item *it = &m->items[i];
        *ph += menu_item_h(it);
        if (it->text)
            *pw = imax(*pw, 2 * (MENU_PAD + 10) + (m->icons ? 22 : 0) + vui_text_width(it->text) + (it->keys ? 24 + vui_text_width(it->keys) : 0)
                       + (it->badge ? 28 + vui_text_width_as(VUI_SMALL, it->badge, 99) : 0) + (it->sub ? 21 : 0));
    }
}

static void menu_draw(vui_widget *w)
{
    struct menu *m = (struct menu *)w;
    vui_window *win = w->win;
    bool rtl = vui_rtl();
    vui_fill(win, w->x, w->y, w->w, w->h, palette->menu);
    int y = w->y + MENU_PAD, left = w->x + MENU_PAD, width = w->w - 2 * MENU_PAD;
#define AT(from_start, wide) (rtl ? left + width - (from_start) - (wide) : left + (from_start)) // mirrored right to left
    for (int i = 0; i < m->n; y += menu_item_h(&m->items[i++]))
    {
        const struct vui_menu_item *it = &m->items[i];
        int h = menu_item_h(it), ty = y + (h - VUI_FONT_H) / 2, start = 10 + (m->icons ? 22 : 0), tw = it->text ? vui_text_width(it->text) : 0;
        if (it->text == NULL)
        {
            vui_fill(win, w->x + 6, y + 4, w->w - 12, 1, palette->separator);
            continue;
        }
        if (it->flags & VUI_MENU_SECTION)
        {
            tw = vui_text_width_as(VUI_SMALL, it->text, 99);
            vui_text_as(win, VUI_SMALL, AT(10, tw), ty, it->text, 99, palette->text_muted);
            continue;
        }
        if (i == m->at || (m->child && i == m->sub_at))
            fill_round(win, left, y, width, h, THEME_RADIUS_ITEM, palette->hover);
        if (it->flags & VUI_MENU_CHECKED)
            vui_icon(win, "check", AT(10, 13), y + 5, 13, palette->text);
        else if (it->icon)
            vui_icon(win, it->icon, AT(10, 14), y + 5, 14, palette->text);
        vui_text(win, AT(start, tw), ty, it->text, it->flags & VUI_MENU_DISABLED ? palette->text_faint : it->flags & VUI_MENU_MUTED ? palette->text_muted : palette->text);
        if (it->keys)
            vui_text(win, AT(width - 10 - vui_text_width(it->keys), vui_text_width(it->keys)), ty, it->keys, palette->text_muted);
        if (it->badge)
        {
            int bw = vui_text_width_as(VUI_SMALL, it->badge, 99) + 12, bx = AT(width - 10 - bw, bw);
            fill_round(win, bx, y + 4, bw, 16, 7, i == m->at ? palette->tile_pressed : palette->hover);
            vui_text_as(win, VUI_SMALL, bx + 6, ty, it->badge, 99, palette->icon);
        }
        if (it->sub)
            vui_icon(win, rtl ? "left" : "right", AT(width - 10 - 13, 13), y + 5, 13, palette->text_muted);
    }
#undef AT
}

static const struct vui_ops menu_ops;

static void menu_close_tree(struct menu *m) // it and its submenus
{
    if (m->child)
        menu_close_tree(m->child);
    if (m->parent)
        m->parent->child = NULL;
    m->parent = NULL;
    vui_quit(m->base.win); // vui_run closes the window
    m->closed = true;
    popup_closed(m->base.win);
}

static void menu_dismiss(vui_window *win) // or a popup of another kind
{
    if (!alive(win))
        return;
    if (win->root->first && win->root->first->ops == &menu_ops)
        return menu_close_tree((struct menu *)win->root->first);
    vui_quit(win);
    popup_closed(win);
}

static void menu_on_close(vui_window *win, void *ctx) { (void)ctx; menu_dismiss(win); }

static struct menu *menu_new(vui_window *from, int x, int y, int w, int h, char side, const struct vui_menu_item *items, int count);

static void menu_open_sub(struct menu *m, int i, bool by_key)
{
    if (m->child && m->sub_at == i)
        return;
    if (m->child)
        menu_close_tree(m->child);
    int y = MENU_PAD;
    for (int k = 0; k < i; k++)
        y += menu_item_h(&m->items[k]);
    m->sub_at = i;
    m->child = menu_new(m->base.win, 0, y - MENU_PAD, m->base.w, 24, vui_rtl() ? 'l' : 'r', m->items[i].sub, m->items[i].nsub);
    if (m->child)
    {
        m->child->parent = m;
        for (int k = 0; by_key && k < m->child->n && m->child->at < 0; k++)
            m->child->at = menu_can_pick(&m->child->items[k]) ? k : -1;
    }
    vui_invalidate(&m->base);
}

static void menu_timer(vui_window *win, void *ctx)
{
    (void)win;
    struct menu *m = ctx;
    m->timer = 0;
    if (m->at >= 0 && m->items[m->at].sub)
        menu_open_sub(m, m->at, false);
    else if (m->child && m->at >= 0)
        menu_close_tree(m->child);
}

static void menu_highlight(struct menu *m, int i)
{
    if (i == m->at)
        return;
    m->at = i;
    if (m->timer)
        vui_timer_cancel(m->base.win, m->timer);
    m->timer = i >= 0 && (m->items[i].sub || m->child) ? vui_timer(m->base.win, 200, false, menu_timer, m) : 0;
    vui_invalidate(&m->base);
    if (i >= 0)
        vui_say(m->items[i].text, -1);
}

static void menu_pick(struct menu *m, int i, bool by_key)
{
    if (m->items[i].sub)
        return menu_open_sub(m, i, by_key);
    int id = m->items[i].id;
    while (m->parent)
        m = m->parent;
    vui_menu_cb cb = m->cb;
    void *ctx = m->ctx;
    menu_close_tree(m);
    if (cb)
        cb(id, ctx);
}

static void menu_button_step(struct menu_button *b, int dir);

static int menu_event(vui_widget *w, const struct vui_event *e)
{
    struct menu *m = (struct menu *)w;
    if (m->closed)
        return 1;
    int over = -1, y = MENU_PAD;
    for (int i = 0; i < m->n && e->type != VUI_KEY; y += menu_item_h(&m->items[i++]))
        if (e->x >= MENU_PAD && e->x < w->w - MENU_PAD && e->y >= y && e->y < y + menu_item_h(&m->items[i]) && menu_can_pick(&m->items[i]))
            over = i;
    switch (e->type)
    {
    case VUI_POINTER_MOVE:
        if (m->first_x < 0)
            m->first_x = e->x, m->first_y = e->y;
        menu_highlight(m, over);
        return 1;
    case VUI_POINTER_LEAVE:
        menu_highlight(m, m->child ? m->sub_at : -1);
        return 1;
    case VUI_POINTER_DOWN:
        if (over >= 0 && m->items[over].sub)
            menu_open_sub(m, over, false);
        return 1;
    case VUI_POINTER_UP:
        if (over >= 0 && (now_ms() - m->opened_ms > 300 || abs(e->x - m->first_x) + abs(e->y - m->first_y) > 3))
            menu_pick(m, over, false);
        return 1;
    case VUI_KEY:
    {
        bool rtl = vui_rtl();
        int key = e->key == VUI_KEY_LEFT && rtl ? VUI_KEY_RIGHT : e->key == VUI_KEY_RIGHT && rtl ? VUI_KEY_LEFT : e->key;
        int dir = key == VUI_KEY_DOWN ? 1 : key == VUI_KEY_UP ? -1 : 0;
        if (dir)
            for (int k = 0, i = m->at < 0 && dir < 0 ? m->n : m->at; k < m->n; k++)
            {
                i = (i + dir + m->n) % m->n;
                if (menu_can_pick(&m->items[i]))
                {
                    menu_highlight(m, i);
                    break;
                }
            }
        else if ((key == VUI_KEY_ENTER || key == VUI_KEY_SPACE) && m->at >= 0)
            menu_pick(m, m->at, true);
        else if (key == VUI_KEY_RIGHT && m->at >= 0 && m->items[m->at].sub)
            menu_open_sub(m, m->at, true);
        else if (key == VUI_KEY_ESC || (key == VUI_KEY_LEFT && m->parent))
            menu_close_tree(m);
        else if (key == VUI_KEY_LEFT || key == VUI_KEY_RIGHT) // the menu beside it
        {
            while (m->parent)
                m = m->parent;
            if (m->button)
                menu_button_step(m->button, key == VUI_KEY_RIGHT ? 1 : -1);
        }
        return 1;
    }
    }
    return 0;
}

static void menu_destroy(vui_widget *w)
{
    struct menu *m = (struct menu *)w;
    menu_close_tree(m);
    menu_free(m->items, m->n);
}

static const struct vui_ops menu_ops = { menu_measure, NULL, menu_draw, menu_event, menu_destroy };

static struct menu *menu_new(vui_window *from, int x, int y, int w, int h, char side, const struct vui_menu_item *items, int count)
{
    if (from)
        popup_anchor(from, x, y, w, h, side);
    vui_window *win = vui_window_new("menu", 0, 0);
    if (win == NULL)
        return NULL;
    wm_window_send(&win->wm, WM_REQ_POPUP, 1, NULL); // before the first present
    vui_box_set(win->root, 0, 0);
    struct menu *m = new_widget(sizeof(*m), win->root, &menu_ops);
    m->base.flags = VUI_FOCUSABLE | VUI_WANTS_TAB;
    m->items = menu_copy(items, count);
    m->n = count;
    m->at = m->sub_at = m->first_x = -1;
    m->opened_ms = now_ms();
    for (int i = 0; i < count; i++)
        m->icons |= items[i].icon || (items[i].flags & VUI_MENU_CHECKED);
    vui_on_close(win, menu_on_close, NULL);
    return m;
}

vui_window *vui_menu_open(vui_window *from, int x, int y, int w, int h, char side, const struct vui_menu_item *items, int count,
                          vui_menu_cb cb, void *ctx)
{
    if (side == 'b' && vui_rtl())
        side = 'B';
    struct menu *m = menu_new(from, x, y, w, h, side, items, count);
    if (m == NULL)
        return NULL;
    m->cb = cb;
    m->ctx = ctx;
    return m->base.win;
}

void vui_menu_on_close(vui_window *menu, vui_window_cb cb, void *ctx)
{
    menu->on_closed = cb;
    menu->closed_ctx = ctx;
}

int vui_menu_items(const char *const *texts, int count, struct vui_menu_item *out)
{
    static char kept[32][96];
    int n = 0;
    for (int i = 0; i < count && i < 32; i++)
    {
        const char *s = texts[i];
        if (*s == '-' && s[1])
        {
            s++;
            out[n++] = (struct vui_menu_item){ 0 };
        }
        const char *tab = strchr(s, '\t');
        snprintf(kept[i], sizeof(kept[i]), "%.*s", tab ? (int)(tab - s) : 95, s);
        const char *text = _(kept[i]); // a program marks its own with N_()
        out[n++] = (struct vui_menu_item){ .text = text, .id = i, .keys = tab ? tab + 1 : NULL };
    }
    return n;
}

vui_window *vui_menu(const char *title, const char *const *items, int count, vui_menu_cb cb, void *ctx)
{
    (void)title;
    struct vui_menu_item list[64];
    return vui_menu_open(NULL, 0, 0, 0, 0, 0, list, vui_menu_items(items, count, list), cb, ctx);
}

// ---- choices: a button that shows one of its items and opens a menu of them ----

static void choice_closed(vui_window *win, void *ctx) { (void)win; ((struct button *)ctx)->menu = NULL; }

static void choice_picked(int id, void *ctx)
{
    struct button *b = ctx;
    if (id == b->selected)
        return;
    b->selected = id;
    vui_button_set_text(&b->base, b->items[id]);
    say_widget(READER_NOW, &b->base);
    if (b->on_click)
        b->on_click(&b->base, b->ctx);
}

static void choice_open(struct button *b)
{
    struct vui_menu_item items[64] = { { 0 } };
    for (int i = 0; i < b->n; i++)
        items[i] = (struct vui_menu_item){ .text = b->items[i], .id = i, .flags = i == b->selected ? VUI_MENU_CHECKED : 0 };
    vui_widget *w = &b->base;
    b->menu = vui_menu_open(w->win, w->x, w->y - 4, w->w, w->h + 8, 'b', items, b->n, choice_picked, b);
    if (b->menu)
        vui_menu_on_close(b->menu, choice_closed, b);
}

vui_widget *vui_choice(vui_widget *parent, const char *const *items, int n, int selected, vui_callback on_change, void *ctx)
{
    n = imin(n, 64);
    struct button *b = (struct button *)vui_button(parent, selected >= 0 && selected < n ? _(items[selected]) : "", on_change, ctx);
    b->items = xcalloc((n + 1) * sizeof(char *));
    for (b->n = 0; b->n < n; b->n++)
        b->items[b->n] = xstrdup(_(items[b->n]));
    b->selected = selected;
    return &b->base;
}

int vui_choice_selected(vui_widget *choice) { return ((struct button *)choice)->selected; }

// ---- drag and drop (M32b) ----
// The payload of a drag is a string in the file /tmp/drag-<uid> (the label wm shows is only a short name for it).
// shortcut: strings only (a file's path, some text), at most 4 KiB, and anyone who can read the user's files sees it

static void drag_path(char *path, size_t n)
{
    snprintf(path, n, "/tmp/drag-%d", (int)getuid());
}

void vui_drag_start(vui_window *win, const char *label, const char *payload)
{
    char path[64];
    drag_path(path, sizeof(path));
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return;
    size_t n = strlen(payload);
    if (write(fd, payload, n < 4096 ? n : 4096) < 0)
        n = 0;
    close(fd);
    if (n > 0)
        wm_window_send(&win->wm, WM_REQ_DRAG, 0, label);
}

char *vui_drop_payload(void)
{
    char path[64];
    drag_path(path, sizeof(path));
    char *text = xcalloc(4097);
    int fd = open(path, O_RDONLY);
    long n = fd >= 0 ? read(fd, text, 4096) : 0;
    if (fd >= 0)
        close(fd);
    text[n > 0 ? n : 0] = '\0';
    return text;
}

void vui_on_drop(vui_window *win, vui_drop_cb cb, void *ctx)
{
    win->on_drop = cb;
    win->drop_ctx = ctx;
}

void vui_list_on_drag(vui_widget *list, vui_list_drag_cb cb, void *ctx)
{
    ((struct list *)list)->on_drag = cb;
    ((struct list *)list)->drag_ctx = ctx;
}

// ---- tabs, scroll areas and tooltips (M32b) ----

static void tabs_destroy(vui_widget *w)
{
    struct tabs *t = (struct tabs *)w;
    for (int i = 0; i < t->count; i++)
        free(t->tab[i].name);
}

static const struct vui_ops tabs_ops = { box_measure, box_layout, box_draw, NULL, tabs_destroy };

#define TAB_H 28
int vui_tab_width(const char *name) { return vui_text_width(name) + 12 + 10 + 11 + 9; }

// UI.md's tab: its name, and a × (or a dot, for unsaved work, until the pointer is on it)
void vui_tab_draw(vui_window *win, int x, int y, const char *name, int state)
{
    int w = vui_tab_width(name), cx = vui_rtl() ? x + 10 : x + w - 9 - 11, tx = vui_rtl() ? x + 9 + 11 + 10 : x + 12;
    vui_fill(win, x, y, w, TAB_H, state & VUI_TAB_SHOWN ? palette->content_dark : palette->title_unfocused);
    vui_fill(win, vui_rtl() ? x : x + w - 1, y, 1, TAB_H, palette->outline);
    if (!(state & VUI_TAB_SHOWN))
        vui_fill(win, x, y + TAB_H - 1, w, 1, palette->outline);
    vui_text(win, tx, y + (TAB_H - VUI_FONT_H) / 2, name, state & VUI_TAB_SHOWN ? palette->text_strong : palette->text_muted);
    if ((state & VUI_TAB_UNSAVED) && !(state & VUI_TAB_CLOSE_HOT))
        fill_round(win, cx + 3, y + TAB_H / 2 - 3, 6, 6, 3, palette->dot);
    else if (state & VUI_TAB_CLOSES)
        vui_icon(win, "close", cx, y + (TAB_H - 11) / 2, 11, state & VUI_TAB_CLOSE_HOT ? palette->text_strong : palette->text_muted);
}

bool vui_tab_close_at(const char *name, int dx) // dx: from the tab's left
{
    int w = vui_tab_width(name);
    return vui_rtl() ? dx < 24 : dx >= w - 24;
}

static void strip_measure(vui_widget *w, int *pw, int *ph)
{
    struct tabs *t = (struct tabs *)w->parent;
    *pw = 0;
    *ph = TAB_H;
    for (int i = 0; i < t->count; i++)
        *pw += vui_tab_width(t->tab[i].name);
}

static int strip_x(vui_widget *w, int i) // tab i's left edge
{
    struct tabs *t = (struct tabs *)w->parent;
    int x = 0;
    for (int k = 0; k < i; k++)
        x += vui_tab_width(t->tab[k].name);
    return vui_rtl() ? w->x + w->w - x - vui_tab_width(t->tab[i].name) : w->x + x;
}

static void strip_draw(vui_widget *w)
{
    struct tabs *t = (struct tabs *)w->parent;
    vui_fill(w->win, w->x, w->y, w->w, w->h, palette->title_unfocused);
    vui_fill(w->win, w->x, w->y + w->h - 1, w->w, 1, palette->outline);
    for (int i = 0; i < t->count; i++)
    {
        int x = strip_x(w, i);
        bool hot = t->on_close && t->hover == i && vui_tab_close_at(t->tab[i].name, t->hover_x - x);
        vui_tab_draw(w->win, x, w->y, t->tab[i].name, (i == t->selected ? VUI_TAB_SHOWN : 0) | (t->on_close ? VUI_TAB_CLOSES : 0)
                     | (hot ? VUI_TAB_CLOSE_HOT : 0));
    }
    if (vui_has_focus(w) && t->count)
        vui_frame(w->win, strip_x(w, t->selected), w->y, vui_tab_width(t->tab[t->selected].name), w->h, vui_theme.accent);
}

static int strip_event(vui_widget *w, const struct vui_event *e)
{
    struct tabs *t = (struct tabs *)w->parent;
    int at = -1;
    for (int i = 0; i < t->count && e->type != VUI_KEY; i++)
        if (inside(w, e->x, e->y) && e->x >= strip_x(w, i) && e->x < strip_x(w, i) + vui_tab_width(t->tab[i].name))
            at = i;
    if (e->type == VUI_POINTER_MOVE || e->type == VUI_POINTER_LEAVE)
    {
        t->hover = at;
        t->hover_x = e->x;
        vui_invalidate(w);
        return 1;
    }
    if (e->type == VUI_POINTER_DOWN && e->button == 0 && at >= 0)
    {
        if (t->on_close && vui_tab_close_at(t->tab[at].name, e->x - strip_x(w, at)))
            t->on_close(&t->box.base, at, t->close_ctx);
        else
            vui_tabs_select(&t->box.base, at);
        return 1;
    }
    if (e->type == VUI_KEY && (e->key == VUI_KEY_LEFT || e->key == VUI_KEY_RIGHT))
    {
        vui_tabs_select(&t->box.base, t->selected + ((e->key == VUI_KEY_RIGHT) != vui_rtl() ? 1 : -1));
        say_widget(READER_NOW, w);
        return 1;
    }
    return 0;
}

static const struct vui_ops strip_ops = { strip_measure, NULL, strip_draw, strip_event, NULL };

vui_widget *vui_tabs(vui_widget *parent)
{
    struct tabs *t = new_widget(sizeof(*t), parent, &tabs_ops);
    t->strip = new_widget(sizeof(vui_widget), &t->box.base, &strip_ops);
    t->strip->flags = VUI_FOCUSABLE;
    t->hover = -1;
    return &t->box.base;
}

// a page (a vertical box) to fill; the first page added is shown. NULL after MAX_TABS (16) pages.
vui_widget *vui_tabs_add(vui_widget *tabs, const char *name)
{
    struct tabs *t = (struct tabs *)tabs;
    if (t->count == MAX_TABS)
        return NULL;
    struct tab *tab = &t->tab[t->count++];
    tab->name = xstrdup(name);
    tab->page = vui_vbox(tabs);
    tab->page->flags |= VUI_EXPAND;
    vui_tabs_select(tabs, t->selected); // hides the new one, unless it is the first
    return tab->page;
}

int vui_tabs_selected(vui_widget *tabs)
{
    return ((struct tabs *)tabs)->selected;
}

void vui_tabs_on_close(vui_widget *tabs, void (*cb)(vui_widget *tabs, int index, void *ctx), void *ctx)
{
    ((struct tabs *)tabs)->on_close = cb;
    ((struct tabs *)tabs)->close_ctx = ctx;
}

void vui_tabs_select(vui_widget *tabs, int index)
{
    struct tabs *t = (struct tabs *)tabs;
    if (index < 0 || index >= t->count)
        return;
    t->selected = index;
    for (int i = 0; i < t->count; i++)
        if (i == index)
            t->tab[i].page->flags &= ~VUI_HIDDEN;
        else
            t->tab[i].page->flags |= VUI_HIDDEN;
    tabs->win->need_layout = true;
    vui_invalidate(tabs);
}

// A scroll area: a box of the given height that shows part of a taller one.
struct scroll
{
    vui_widget base;
    vui_widget *content;
    int view_h, offset;
};

static void scroll_measure(vui_widget *w, int *pw, int *ph)
{
    struct scroll *s = (struct scroll *)w;
    vui_measure(s->content);
    *pw = s->content->pw + BAR_W + 2;
    *ph = s->view_h;
}

static void scroll_layout(vui_widget *w)
{
    struct scroll *s = (struct scroll *)w;
    int most = imax(s->content->ph - w->h, 0);
    s->offset = imax(imin(s->offset, most), 0);
    vui_place(s->content, w->x, w->y - s->offset, w->w - BAR_W - 2, imax(s->content->ph, w->h));
}

static void scroll_draw(vui_widget *w)
{
    struct scroll *s = (struct scroll *)w;
    if (s->content->ph > w->h) // the thumb; what is behind it is the box's the area is in
    {
        int thumb = imax(w->h * w->h / s->content->ph, 12);
        int at = (w->h - thumb) * s->offset / (s->content->ph - w->h);
        vui_fill(w->win, vui_rtl() ? w->x : w->x + w->w - BAR_W, w->y + at, BAR_W, thumb, vui_theme.border);
    }
}

static int scroll_event(vui_widget *w, const struct vui_event *e)
{
    struct scroll *s = (struct scroll *)w;
    if (e->type != VUI_SCROLL || s->content->ph <= w->h)
        return 0;
    int offset = imax(imin(s->offset - e->delta * 3 * ROW_H, s->content->ph - w->h), 0);
    if (offset != s->offset)
    {
        vui_glide(w, w->x + (vui_rtl() ? BAR_W + 2 : 0), w->y, w->w - BAR_W - 2, w->h, offset - s->offset);
        s->offset = offset;
        w->win->need_layout = true; // shortcut: the whole window is laid out and drawn again, not just the area
        vui_invalidate(w);
    }
    return 1;
}

static const struct vui_ops scroll_ops = { scroll_measure, scroll_layout, scroll_draw, scroll_event, NULL };

// returns the area's content: a vertical box to put the widgets in (the area is its parent)
vui_widget *vui_scroll(vui_widget *parent, int height)
{
    struct scroll *s = new_widget(sizeof(*s), parent, &scroll_ops);
    s->view_h = height;
    s->base.flags = VUI_CLIP;
    s->content = vui_vbox(&s->base);
    return s->content;
}

// the pixels the content is scrolled up by
int vui_scroll_offset(vui_widget *content)
{
    return ((struct scroll *)content->parent)->offset;
}

// Tooltips: a line of text over a widget that has one (or what is in it) after the pointer rests on it for 600 ms, in a
// popup of its own (WM_REQ_POPUP 2). shortcut: one line
static vui_widget *tip_owner(vui_widget *w)
{
    while (w && !w->tip)
        w = w->parent;
    return w;
}

static void tip_hide(vui_window *win)
{
    if (win->tip_timer)
        vui_timer_cancel(win, win->tip_timer);
    win->tip_timer = 0;
    win->tip_text = NULL;
    vui_window *tip = win->tip_win;
    win->tip_win = NULL;
    if (tip && alive(tip))
        vui_window_close(tip);
}

static void tip_fire(vui_window *win, void *ctx)
{
    (void)ctx;
    win->tip_timer = 0;
    vui_widget *owner = tip_owner(win->hover);
    if (!owner)
        return;
    win->tip_text = owner->tip;
    int gap = win->dock ? 8 + owner->y + 2 : 8; // 8 px over the dock, not its tile; the outlines are wm's
    popup_anchor(win, owner->x, owner->y - gap, owner->w, owner->h + 2 * gap, 'a');
    vui_window *t = win->tip_win = vui_window_new("", 0, 0);
    if (t == NULL)
        return;
    wm_window_send(&t->wm, WM_REQ_POPUP, 2, NULL);
    vui_box_colour(t->root, VUI_COLOUR(menu));
    vui_box_set(t->root, 5, 0);
    vui_label(t->root, win->tip_text);
}

void vui_tooltip(vui_widget *w, const char *text)
{
    tip_hide(w->win);
    free(w->tip);
    w->tip = xstrdup(text);
}

const char *vui_tooltip_shown(vui_window *win)
{
    return win->tip_text;
}

void vui_list_on_context(vui_widget *list, vui_callback cb, void *ctx)
{
    ((struct list *)list)->on_context = cb;
    ((struct list *)list)->context_ctx = ctx;
}

vui_window *vui_modal_window(void)
{
    return modal_win && !modal_win->quit && alive(modal_win) ? modal_win : NULL;
}

// ---- menu bars (M32b) ----

// UI.md's panel item: a text or an icon with a HOVER rectangle behind it while its menu is open
struct menu_button
{
    vui_widget base;
    char *text, *lead; // lead: NULL or a text before it
    const char *icon;
    int style;
    vui_menu_opener open;
    void *ctx;
    vui_window *menu; // while it is open
    long long closed_ms;
};
static struct menu_button *menu_owner; // the one whose menu is open

static int lead_width(const struct menu_button *b) { return b->lead ? vui_text_width(b->lead) + 16 : 0; } // with the gap after it

static void menu_button_measure(vui_widget *w, int *pw, int *ph)
{
    struct menu_button *b = (struct menu_button *)w;
    *pw = lead_width(b) + (b->icon ? 15 : vui_text_width_as(b->style, b->text, 999)) + 16;
    *ph = VUI_FONT_H + 4;
}

static void menu_button_draw(vui_widget *w)
{
    struct menu_button *b = (struct menu_button *)w;
    int h = VUI_FONT_H + 4, y = w->y + (w->h - h) / 2;
    uint32_t secondary = w->win->glass ? palette->text : palette->text_secondary; // glass is not as dark (or light) as a window
    uint32_t colour = b->style == VUI_STRONG ? palette->text_strong : secondary;
    if (b->menu)
        fill_round(w->win, w->x, y, w->w, h, THEME_RADIUS_ITEM, palette->hover);
    int x = w->x + 8 + (vui_rtl() ? 0 : lead_width(b));
    if (b->lead)
        vui_text(w->win, vui_rtl() ? w->x + w->w - 8 - vui_text_width(b->lead) : w->x + 8, y + 2, b->lead, secondary);
    if (b->icon)
        vui_icon(w->win, b->icon, x, w->y + (w->h - 15) / 2, 15, colour);
    else
        vui_text_as(w->win, b->style, x, y + 2, b->text, 999, colour);
}

static void menu_button_closed(vui_window *menu, void *ctx)
{
    (void)menu;
    struct menu_button *b = ctx;
    b->menu = NULL;
    b->closed_ms = now_ms();
    if (menu_owner == b)
        menu_owner = NULL;
    vui_invalidate(&b->base);
}

static void menu_button_open(struct menu_button *b)
{
    if (menu_owner)
        menu_dismiss(menu_owner->menu);
    vui_window *menu = b->open(&b->base, b->ctx);
    if (menu == NULL)
        return;
    last_menu = b->menu = menu;
    menu_owner = b;
    if (menu->root->first && menu->root->first->ops == &menu_ops) // not a popup of another kind (the calendar)
        ((struct menu *)menu->root->first)->button = b;
    vui_menu_on_close(menu, menu_button_closed, b);
    vui_invalidate(&b->base);
}

void vui_menu_button_press(vui_widget *w)
{
    struct menu_button *b = (struct menu_button *)w;
    if (b->menu)
        menu_dismiss(b->menu);
    else if (now_ms() - b->closed_ms > 200) // wm closed it for this same press
        menu_button_open(b);
}

static int menu_button_event(vui_widget *w, const struct vui_event *e)
{
    if (e->type == VUI_POINTER_DOWN && e->button == 0)
    {
        vui_menu_button_press(w);
        return 1;
    }
    if (e->type == VUI_POINTER_MOVE && menu_owner && menu_owner->base.win == w->win)
    {
        vui_widget *u = hit(w->win->root, e->x, e->y); // w may be the one that was pressed
        if (u && u->ops == w->ops && u != &menu_owner->base)
            menu_button_open((struct menu_button *)u);
        return 1;
    }
    return 0;
}

static void menu_button_destroy(vui_widget *w)
{
    struct menu_button *b = (struct menu_button *)w;
    if (b->menu)
        menu_dismiss(b->menu);
    free(b->text);
    free(b->lead);
}

static const struct vui_ops menu_button_ops = { menu_button_measure, NULL, menu_button_draw, menu_button_event, menu_button_destroy };

static int menu_buttons(vui_widget *w, struct menu_button **out, int n) // the window's, in order
{
    if (w->flags & VUI_HIDDEN)
        return n;
    if (w->ops == &menu_button_ops && n < 32)
        out[n++] = (struct menu_button *)w;
    for (vui_widget *c = w->first; c; c = c->next)
        n = menu_buttons(c, out, n);
    return n;
}

static void menu_button_step(struct menu_button *b, int dir)
{
    struct menu_button *all[32];
    int n = menu_buttons(b->base.win->root, all, 0);
    for (int i = 0; i < n; i++)
        if (all[i] == b)
            return menu_button_open(all[(i + dir + n) % n]);
}

vui_widget *vui_menu_button(vui_widget *parent, int style, const char *text, const char *icon, vui_menu_opener open, void *ctx)
{
    struct menu_button *b = new_widget(sizeof(*b), parent, &menu_button_ops);
    b->style = style;
    b->text = xstrdup(text);
    b->icon = icon;
    b->open = open;
    b->ctx = ctx;
    b->closed_ms = -1000;
    return &b->base;
}

void vui_menu_button_set(vui_widget *button, const char *text, const char *icon)
{
    struct menu_button *b = (struct menu_button *)button;
    if (strcmp(b->text, text) == 0 && b->icon == icon)
        return;
    free(b->text);
    b->text = xstrdup(text);
    b->icon = icon;
    vui_changed(button);
}

void vui_menu_button_lead(vui_widget *button, const char *lead)
{
    struct menu_button *b = (struct menu_button *)button;
    if (strcmp(b->lead ? b->lead : "", lead) == 0)
        return;
    free(b->lead);
    b->lead = lead[0] ? xstrdup(lead) : NULL;
    vui_changed(button);
}

vui_window *vui_menu_under(vui_widget *w, const struct vui_menu_item *items, int count, vui_menu_cb cb, void *ctx)
{
    int foot = w->parent ? w->parent->y + w->parent->h : w->y + w->h; // 4 px below the bar
    return vui_menu_open(w->win, w->x, w->y, w->w, foot - w->y + 6, 'b', items, count, cb, ctx);
}

vui_window *vui_popup_under(vui_widget *w)
{
    int foot = w->parent ? w->parent->y + w->parent->h : w->y + w->h;
    popup_anchor(w->win, w->x, w->y, w->w, foot - w->y + 6, vui_rtl() ? 'B' : 'b');
    vui_window *win = vui_window_new("popup", 0, 0);
    if (win == NULL)
        return NULL;
    wm_window_send(&win->wm, WM_REQ_POPUP, 1, NULL);
    vui_box_colour(win->root, VUI_COLOUR(menu));
    vui_box_set(win->root, 12, 6);
    return win;
}

struct menubar_item
{
    const char *const *items;
    int count;
    vui_menu_cb cb;
    void *ctx;
};

static vui_window *menubar_open(vui_widget *w, void *ctx)
{
    struct menubar_item *m = ctx;
    struct vui_menu_item list[64];
    return vui_menu_under(w, list, vui_menu_items(m->items, m->count, list), m->cb, m->ctx);
}

vui_widget *vui_menubar(vui_widget *parent)
{
    vui_widget *bar = vui_hbox(parent);
    vui_box_set(bar, 0, 0);
    if (getenv("WM_PANEL")) // the panel shows them
        bar->flags |= VUI_HIDDEN;
    return bar;
}

static void menubar_pick(void *item, int index)
{
    struct menubar_item *m = item;
    m->cb(index, m->ctx);
}

// `items` must stay valid (a static array). shortcut: the item is not freed, and only the first 32 go to the panel
// M37b: the items also go to wm, which shows them in the panel while the window has the keys
vui_widget *vui_menubar_add(vui_widget *bar, const char *label, const char *const *items, int count, vui_menu_cb cb, void *ctx)
{
    struct menubar_item *m = xcalloc(sizeof(*m));
    label = _(label);
    *m = (struct menubar_item){ items, count, cb, ctx };
    vui_window *win = bar->win;
    struct vui_menu_item list[64];
    int n = vui_menu_items(items, count, list);
    for (int i = 0; i < n && win->nmenu_items < 32; i++)
    {
        if (list[i].text == NULL)
            continue;
        struct wm_request r = { .type = WM_REQ_MENU, .height = win->nmenu_items, .y0 = win->nmenu_items == 0 };
        snprintf(r.text, sizeof(r.text), "%s\t%s%s%s%s", label, i > 0 && list[i - 1].text == NULL ? "-" : "", list[i].text,
                 list[i].keys ? "\t" : "", list[i].keys ? list[i].keys : "");
        if (write(win->wm.requests, &r, sizeof(r)) != sizeof(r))
            break;
        win->menu_items[win->nmenu_items].bar_item = m;
        win->menu_items[win->nmenu_items++].item = list[i].id;
    }
    return vui_menu_button(bar, VUI_NORMAL, label, NULL, menubar_open, m);
}

vui_window *vui_menubar_menu(void) // the menu window opened last (it may be closed by now), or NULL
{
    return last_menu;
}
