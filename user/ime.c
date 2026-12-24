// ime (M39b): the input method. While it is on (Ctrl+Space, or the panel's indicator) wm sends it the keys; it shows
// what is being typed as pre-edit text in the focused window and the candidates under the caret, and commits the one
// picked. Pinyin from /usr/share/ime/pinyin (lines "key cand cand ..."; when no key matches exactly, the first that
// starts with what was typed), and a character by its code: u, hex digits, Space (u4e2d is 中).
// Space or 1-9 picks, Enter types the letters as they are, Escape drops them, Backspace takes one back; a key that
// starts nothing goes on to the window.
// shortcut: a small table of common syllables and words, not a dictionary; nine candidates, no paging and no clicks
// on them. A full open table (libpinyin's or Unihan's readings) when someone types Chinese every day
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <velos/vui.h>
#include <velos/wm.h>

#define TABLE "/usr/share/ime/pinyin"
#define MAXC 9

static vui_window *win;
static vui_widget *label;
static char typed[21];
static int ntyped;
static char cands[MAXC][24];
static int ncands;
static char *table;

static void utf8(char *out, int cp) // out: 5 bytes
{
    unsigned char *o = (unsigned char *)out;
    if (cp < 0x80)
        *o++ = cp;
    else if (cp < 0x800)
        *o++ = 0xC0 | cp >> 6, *o++ = 0x80 | (cp & 0x3F);
    else if (cp < 0x10000)
        *o++ = 0xE0 | cp >> 12, *o++ = 0x80 | (cp >> 6 & 0x3F), *o++ = 0x80 | (cp & 0x3F);
    else
        *o++ = 0xF0 | cp >> 18, *o++ = 0x80 | (cp >> 12 & 0x3F), *o++ = 0x80 | (cp >> 6 & 0x3F), *o++ = 0x80 | (cp & 0x3F);
    *o = 0;
}

static void lookup(void)
{
    ncands = 0;
    if (typed[0] == 'u' && ntyped > 1) // a character by its code
    {
        long cp = strtol(typed + 1, NULL, 16);
        if (cp >= 0x20 && cp <= 0x10FFFF && !(cp >= 0xD800 && cp < 0xE000))
            utf8(cands[ncands++], (int)cp);
        return;
    }
    const char *exact = NULL, *prefix = NULL;
    for (const char *l = table; l && *l && !exact; l += strcspn(l, "\n") + (l[strcspn(l, "\n")] == '\n'))
    {
        size_t k = strcspn(l, " \n");
        if (k == (size_t)ntyped && memcmp(l, typed, k) == 0)
            exact = l;
        else if (!prefix && k > (size_t)ntyped && memcmp(l, typed, ntyped) == 0)
            prefix = l;
    }
    const char *p = exact ? exact : prefix;
    if (p == NULL)
        return;
    p += strcspn(p, " \n");
    while (*p == ' ' && ncands < MAXC)
    {
        size_t n = strcspn(++p, " \n");
        if (n > 0 && n < sizeof(cands[0]))
        {
            memcpy(cands[ncands], p, n);
            cands[ncands++][n] = 0;
        }
        p += n;
    }
}

static void show(void)
{
    char text[320];
    int n = snprintf(text, sizeof(text), "%s", typed);
    for (int i = 0; i < ncands && n < (int)sizeof(text); i++)
        n += snprintf(text + n, sizeof(text) - n, "%s%d %s", i ? "  " : "\n", i + 1, cands[i]);
    vui_label_set_text(label, text);
    vui_window_fit(win);
    wm_send(WM_REQ_IME_PREEDIT, 0, typed);
    wm_send(WM_REQ_IME, ntyped > 0, NULL);
}

static void reset(void)
{
    typed[0] = 0;
    ntyped = ncands = 0;
    show();
}

static void commit(const char *text)
{
    wm_send(WM_REQ_IME_PREEDIT, 0, "");
    wm_send(WM_REQ_IME_COMMIT, 0, text);
    reset();
}

static void on_key(vui_window *w, const struct vui_event *e, void *ctx)
{
    (void)w;
    (void)ctx;
    bool letter = e->ch >= 'a' && e->ch <= 'z';
    if (ntyped == 0 && !letter) // not ours: it goes on as it came
    {
        char text[5] = "";
        if (e->ch)
            utf8(text, e->ch);
        wm_send(WM_REQ_IME_KEY, e->key, text);
        return;
    }
    if ((letter || (typed[0] == 'u' && isxdigit(e->ch))) && ntyped < (int)sizeof(typed) - 1)
    {
        typed[ntyped++] = (char)e->ch;
        typed[ntyped] = 0;
    }
    else if (e->key == VUI_KEY_BACKSPACE)
        typed[--ntyped] = 0;
    else if (e->key == VUI_KEY_ESC)
        typed[ntyped = 0] = 0;
    else if (e->key == VUI_KEY_ENTER)
    {
        commit(typed);
        return;
    }
    else if (e->key == VUI_KEY_SPACE || (e->ch >= '1' && e->ch <= '9'))
    {
        int i = e->key == VUI_KEY_SPACE ? 0 : e->ch - '1';
        if (i < ncands)
            commit(cands[i]);
        return;
    }
    else
        return;
    lookup();
    show();
}

static void on_event(vui_window *w, const struct wm_event *e, void *ctx)
{
    (void)w;
    (void)ctx;
    if (e->type == WM_IME && e->a == 0 && ntyped > 0) // turned off: what was being typed is dropped
        reset();
}

int main(void)
{
    FILE *f = fopen(TABLE, "r");
    if (f)
    {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        rewind(f);
        table = calloc(1, n + 1);
        if (table && fread(table, 1, n, f) != (size_t)n)
            table[0] = 0;
        fclose(f);
    }
    win = vui_window_new(_("Input method"), 0, 0);
    if (win == NULL)
    {
        fprintf(stderr, "ime: run me from wm\n");
        return 1;
    }
    wm_send(WM_REQ_IME, 0, NULL); // before the first present: this window is the input method's
    vui_box_set(vui_root(win), 4, 2);
    label = vui_label(vui_root(win), " ");
    vui_on_key(win, on_key, NULL);
    vui_on_event(win, on_event, NULL);
    vui_run(win);
    return 0;
}
