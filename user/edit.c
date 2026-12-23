// Editor (M37d): edit [FILE...]. Files in tabs (a dot marks unsaved changes), line numbers, the current line, syntax
// colours for C, shell and Lua, a selection (Shift with the arrows, Ctrl A), cut, copy and paste, undo and redo, a find
// bar (Ctrl F), go to line (Ctrl G), and a status bar whose indent, line ending and language a click changes. Closing
// a tab or the window with unsaved changes asks first. edit --selftest FILE... (run by make test under wm) checks
// itself on the files it opened.
// shortcut: lines do not wrap, the whole text is one buffer per file, undo keeps whole copies (64 steps), and the font is
// the proportional UI font, so indentation lines up only roughly
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <velos/theme.h>
#include <velos/vui.h>
#include "ipp.h"
#include "pdf.h"

#define ROW 18
#define PAD 4
#define TABS_H 28
#define STATUS_H 22
#define MAX_DOCS 16
#define MAX_UNDO 64

enum { LANG_PLAIN, LANG_C, LANG_SHELL, LANG_LUA, NLANGS };
static const char *const lang_names[NLANGS] = { N_("Plain text"), "C", "Shell", "Lua" };
enum { CL_TEXT, CL_KEYWORD, CL_STRING, CL_COMMENT, CL_NUMBER };

struct snap { char *buf; size_t len, cur; };

struct doc {
    char path[256];
    char *buf;
    size_t len, cap, cur, anchor; // anchor != cur: the selection between them
    int top;                      // the first line shown
    bool unsaved, crlf;
    int indent;                   // spaces a Tab inserts, 0: a tab character
    int lang;
    struct snap undo[MAX_UNDO], redo[MAX_UNDO];
    int nundo, nredo;
    int last_op;                  // typing coalesces into one undo step while it goes on at the same place
    size_t last_at;
};

static struct doc *docs[MAX_DOCS];
static int ndocs, current;
static vui_window *win;
static vui_widget *tabs_w, *area_w, *status_w, *bars, *find_box;
static bool line_numbers = true;
static int bar_mode; // the bar shown: 0 none, 1 find, 2 go to line
#define D (docs[current])

static const struct vel_theme *pal(void) { return vui_palette(); }

static bool cont(char c) { return ((unsigned char)c & 0xC0) == 0x80; }

static size_t line_start(struct doc *d, size_t i)
{
    while (i > 0 && d->buf[i - 1] != '\n')
        i--;
    return i;
}

static size_t line_end(struct doc *d, size_t i)
{
    while (i < d->len && d->buf[i] != '\n')
        i++;
    return i;
}

static int line_of(struct doc *d, size_t i)
{
    int n = 0;
    for (size_t k = 0; k < i; k++)
        n += d->buf[k] == '\n';
    return n;
}

static size_t start_of_line(struct doc *d, int line)
{
    size_t i = 0;
    for (; line > 0 && i < d->len; i++)
        line -= d->buf[i] == '\n';
    return i;
}

static int text_w(const char *s, size_t n) // pixels
{
    char tmp[512];
    n = n < sizeof(tmp) - 1 ? n : sizeof(tmp) - 1;
    memcpy(tmp, s, n);
    tmp[n] = '\0';
    return vui_text_width(tmp);
}

static size_t at_x(struct doc *d, size_t start, int x) // the byte of the line nearest x
{
    size_t end = line_end(d, start), i = start;
    while (i < end)
    {
        size_t next = i + 1;
        while (next < end && cont(d->buf[next]))
            next++;
        if (text_w(d->buf + start, next - start) > x)
            break;
        i = next;
    }
    return i;
}

static int x_of(struct doc *d, size_t i)
{
    size_t s = line_start(d, i);
    return text_w(d->buf + s, i - s);
}

// ---- syntax colours ----

static int lang_of(const char *path, const char *text)
{
    const char *dot = strrchr(path, '.');
    if (dot && (strcmp(dot, ".c") == 0 || strcmp(dot, ".h") == 0))
        return LANG_C;
    if (dot && strcmp(dot, ".lua") == 0)
        return LANG_LUA;
    if ((dot && strcmp(dot, ".sh") == 0) || strncmp(text, "#!/bin/sh", 9) == 0 || strncmp(text, "#!/bin/dash", 11) == 0)
        return LANG_SHELL;
    return LANG_PLAIN;
}

static bool is_keyword(int lang, const char *s, size_t n)
{
    static const char *const c[] = { "int", "char", "void", "return", "if", "else", "for", "while", "do", "switch", "case",
        "break", "continue", "struct", "static", "const", "unsigned", "long", "short", "sizeof", "typedef", "enum", "union",
        "extern", "float", "double", "bool", "true", "false", "NULL", "goto", "default", "signed", "volatile", "inline",
        "include", "define", "ifdef", "ifndef", "endif", "pragma", "size_t", NULL };
    static const char *const sh[] = { "if", "then", "else", "elif", "fi", "for", "while", "do", "done", "case", "esac", "in",
        "function", "return", "export", "local", "exit", "set", "shift", "unset", "until", "break", "continue", NULL };
    static const char *const lua[] = { "and", "break", "do", "else", "elseif", "end", "false", "for", "function", "if", "in",
        "local", "nil", "not", "or", "repeat", "return", "then", "true", "until", "while", "goto", NULL };
    const char *const *k = lang == LANG_C ? c : lang == LANG_SHELL ? sh : lang == LANG_LUA ? lua : NULL;
    for (; k && *k; k++)
        if (strlen(*k) == n && memcmp(*k, s, n) == 0)
            return true;
    return false;
}

static bool word_char(char c) { return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }

// the class of each byte of a line; *in_comment carries a C block comment from line to line
static void colour_line(int lang, const char *s, size_t n, bool *in_comment, unsigned char *cls)
{
    memset(cls, CL_TEXT, n);
    if (lang == LANG_PLAIN)
        return;
    size_t i = 0;
    while (i < n)
    {
        if (*in_comment)
        {
            size_t j = i;
            while (j < n && !(s[j] == '*' && j + 1 < n && s[j + 1] == '/'))
                j++;
            if (j < n)
                j += 2, *in_comment = false;
            memset(cls + i, CL_COMMENT, j - i);
            i = j;
            continue;
        }
        bool line_comment = (lang == LANG_C && s[i] == '/' && i + 1 < n && s[i + 1] == '/') || (lang == LANG_SHELL && s[i] == '#')
                            || (lang == LANG_LUA && s[i] == '-' && i + 1 < n && s[i + 1] == '-');
        if (line_comment)
        {
            memset(cls + i, CL_COMMENT, n - i);
            return;
        }
        if (lang == LANG_C && s[i] == '/' && i + 1 < n && s[i + 1] == '*')
        {
            *in_comment = true;
            cls[i] = cls[i + 1] = CL_COMMENT;
            i += 2;
            continue;
        }
        if (s[i] == '"' || s[i] == '\'')
        {
            size_t j = i + 1;
            while (j < n && s[j] != s[i])
                j += s[j] == '\\' ? 2 : 1;
            j = j < n ? j + 1 : n;
            memset(cls + i, CL_STRING, j - i);
            i = j;
            continue;
        }
        if (word_char(s[i]) && (i == 0 || !word_char(s[i - 1])))
        {
            size_t j = i;
            while (j < n && word_char(s[j]))
                j++;
            int c = s[i] >= '0' && s[i] <= '9' ? CL_NUMBER : is_keyword(lang, s + i, j - i) ? CL_KEYWORD : CL_TEXT;
            memset(cls + i, c, j - i);
            i = j;
            continue;
        }
        i++;
    }
}

// ---- editing, with undo ----

enum { OP_TYPE = 1, OP_ERASE, OP_OTHER };

static void snap_free(struct snap *s) { free(s->buf); s->buf = NULL; }

static void push(struct snap *stack, int *n, struct doc *d)
{
    if (*n == MAX_UNDO)
    {
        snap_free(&stack[0]);
        memmove(stack, stack + 1, (MAX_UNDO - 1) * sizeof(*stack));
        (*n)--;
    }
    struct snap *s = &stack[(*n)++];
    s->buf = malloc(d->len + 1);
    memcpy(s->buf, d->buf, d->len);
    s->len = d->len;
    s->cur = d->cur;
}

static void remember(struct doc *d, int op) // a step undo goes back to, unless typing goes on where it was
{
    if (op != OP_OTHER && op == d->last_op && d->cur == d->last_at)
        return;
    push(d->undo, &d->nundo, d);
    while (d->nredo > 0)
        snap_free(&d->redo[--d->nredo]);
}

static void restore(struct doc *d, struct snap *s)
{
    if (s->len + 1 > d->cap)
        d->buf = realloc(d->buf, d->cap = s->len + 1);
    memcpy(d->buf, s->buf, s->len);
    d->len = s->len;
    d->cur = d->anchor = s->cur;
    snap_free(s);
    d->unsaved = true;
    d->last_op = 0;
}

static void undo(struct doc *d)
{
    if (d->nundo == 0)
        return;
    push(d->redo, &d->nredo, d);
    restore(d, &d->undo[--d->nundo]);
}

static void redo(struct doc *d)
{
    if (d->nredo == 0)
        return;
    push(d->undo, &d->nundo, d);
    restore(d, &d->redo[--d->nredo]);
}

static void raw_erase(struct doc *d, size_t from, size_t to)
{
    memmove(d->buf + from, d->buf + to, d->len - to);
    d->len -= to - from;
    d->cur = d->anchor = from;
    d->unsaved = true;
}

static bool erase_selection(struct doc *d)
{
    if (d->anchor == d->cur)
        return false;
    remember(d, OP_OTHER);
    size_t lo = d->anchor < d->cur ? d->anchor : d->cur, hi = d->anchor < d->cur ? d->cur : d->anchor;
    raw_erase(d, lo, hi);
    d->last_op = OP_OTHER;
    return true;
}

static void insert(struct doc *d, const char *s, size_t n, int op)
{
    if (erase_selection(d))
        op = OP_OTHER;
    remember(d, op);
    if (d->len + n + 1 > d->cap)
        d->buf = realloc(d->buf, d->cap = (d->len + n + 1) * 2);
    memmove(d->buf + d->cur + n, d->buf + d->cur, d->len - d->cur);
    memcpy(d->buf + d->cur, s, n);
    d->len += n;
    d->cur += n;
    d->anchor = d->cur;
    d->unsaved = true;
    d->last_op = op;
    d->last_at = d->cur;
}

static void erase(struct doc *d, size_t from, size_t to)
{
    if (erase_selection(d))
        return;
    remember(d, OP_ERASE);
    raw_erase(d, from, to);
    d->last_op = OP_ERASE;
    d->last_at = d->cur;
}

static char *selection(struct doc *d) // malloc'd, or NULL when nothing is selected
{
    if (d->anchor == d->cur)
        return NULL;
    size_t lo = d->anchor < d->cur ? d->anchor : d->cur, hi = d->anchor < d->cur ? d->cur : d->anchor;
    char *s = malloc(hi - lo + 1);
    memcpy(s, d->buf + lo, hi - lo);
    s[hi - lo] = '\0';
    return s;
}

static void copy(struct doc *d)
{
    char *s = selection(d);
    if (s)
        vui_clipboard_set(s), free(s);
}

static void paste(struct doc *d)
{
    char *s = vui_clipboard_get();
    if (s && s[0])
        insert(d, s, strlen(s), OP_OTHER);
    free(s);
}

// the first match of text after the cursor, from the start again if none; selects it
static bool find_next(struct doc *d, const char *text)
{
    size_t n = strlen(text);
    if (n == 0 || n > d->len)
        return false;
    for (size_t pass = 0, from = d->cur; pass < 2; pass++, from = 0)
        for (size_t i = from; i + n <= d->len; i++)
            if (memcmp(d->buf + i, text, n) == 0)
            {
                d->anchor = i;
                d->cur = i + n;
                return true;
            }
    return false;
}

// ---- files ----

static struct doc *new_doc(const char *path)
{
    if (ndocs == MAX_DOCS)
        return NULL;
    struct doc *d = calloc(1, sizeof(*d));
    snprintf(d->path, sizeof(d->path), "%s", path ? path : "");
    d->cap = 4096;
    d->buf = malloc(d->cap);
    d->indent = 4;
    docs[ndocs++] = d;
    return d;
}

static int load(struct doc *d, const char *path)
{
    FILE *f = fopen(path, "rb");
    struct stat st;
    if (f == NULL || fstat(fileno(f), &st) < 0)
        return f ? fclose(f), -1 : -1;
    if ((size_t)st.st_size + 1 > d->cap)
        d->buf = realloc(d->buf, d->cap = st.st_size + 1);
    d->len = fread(d->buf, 1, st.st_size, f);
    fclose(f);
    size_t w = 0; // CRLF files are edited as LF and saved back as CRLF
    for (size_t r = 0; r < d->len; r++)
    {
        if (d->buf[r] == '\r' && r + 1 < d->len && d->buf[r + 1] == '\n')
        {
            d->crlf = true;
            continue;
        }
        d->buf[w++] = d->buf[r];
    }
    d->len = w;
    d->buf[d->len] = '\0';
    snprintf(d->path, sizeof(d->path), "%s", path);
    d->lang = lang_of(path, d->buf);
    d->cur = d->anchor = 0;
    d->top = 0;
    d->unsaved = false;
    return 0;
}

static int save_to(struct doc *d, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL)
        return -1;
    bool ok = true;
    for (size_t i = 0; i < d->len && ok; i++)
        ok = (d->crlf && d->buf[i] == '\n' ? fputc('\r', f) != EOF : true) && fputc(d->buf[i], f) != EOF;
    if (fclose(f) != 0 || !ok)
        return -1;
    snprintf(d->path, sizeof(d->path), "%s", path);
    if (d->lang == LANG_PLAIN)
        d->lang = lang_of(path, d->buf);
    d->unsaved = false;
    return 0;
}

static void refresh(void)
{
    vui_invalidate(tabs_w);
    vui_invalidate(area_w);
    vui_invalidate(status_w);
    char title[300];
    const char *name = D->path[0] ? (strrchr(D->path, '/') ? strrchr(D->path, '/') + 1 : D->path) : _("Untitled");
    snprintf(title, sizeof(title), _("%s - Editor"), name);
    vui_window_set_title(win, title);
}

static void saved_as(const char *path, void *ctx)
{
    struct doc *d = ctx;
    if (save_to(d, path) < 0)
        vui_message_box(_("Save"), _("Cannot write that file."));
    refresh();
}

static bool save(struct doc *d) // false when a Save As dialog had to be opened, or writing failed
{
    if (d->path[0] == '\0')
    {
        vui_file_dialog(_("Save As"), true, ".", NULL, saved_as, d);
        return false;
    }
    if (save_to(d, d->path) < 0)
    {
        vui_message_box(_("Save"), _("Cannot write that file."));
        return false;
    }
    refresh();
    return true;
}

static void opened(const char *path, void *ctx)
{
    (void)ctx;
    struct doc *d = D->path[0] == '\0' && !D->unsaved && D->len == 0 ? D : new_doc(NULL); // an empty Untitled is reused
    if (d == NULL || load(d, path) < 0)
    {
        if (d && d != D)
            free(d->buf), free(d), ndocs--;
        vui_message_box(_("Open"), _("Cannot open that file."));
        return;
    }
    for (int i = 0; i < ndocs; i++)
        if (docs[i] == d)
            current = i;
    refresh();
}

static void close_doc(int i)
{
    struct doc *d = docs[i];
    while (d->nundo)
        snap_free(&d->undo[--d->nundo]);
    while (d->nredo)
        snap_free(&d->redo[--d->nredo]);
    free(d->buf);
    free(d);
    memmove(docs + i, docs + i + 1, (size_t)(--ndocs - i) * sizeof(docs[0]));
    if (ndocs == 0)
        new_doc(NULL);
    if (current >= ndocs)
        current = ndocs - 1;
    refresh();
}

// "Save changes to ...?": Save, Don't save, Cancel
static vui_window *ask_win;
static int ask_doc; // a tab's index, or -1: the window is closing

static void ask_done(void)
{
    vui_window_close(ask_win);
    ask_win = NULL;
}

static void close_window_now(void)
{
    vui_quit(win);
}

static void on_ask_save(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    ask_done();
    if (ask_doc >= 0)
    {
        if (save(docs[ask_doc]))
            close_doc(ask_doc);
        return;
    }
    bool all = true;
    for (int i = 0; i < ndocs; i++)
        if (docs[i]->unsaved)
            all = save(docs[i]) && all;
    if (all)
        close_window_now();
}

static void on_ask_discard(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    ask_done();
    if (ask_doc >= 0)
        close_doc(ask_doc);
    else
        close_window_now();
}

static void on_ask_cancel(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    ask_done();
}

static void ask_save(int doc, const char *text)
{
    if (ask_win)
        return;
    ask_doc = doc;
    ask_win = vui_window_new(_("Unsaved changes"), 0, 0);
    if (ask_win == NULL)
        return;
    vui_widget *root = vui_root(ask_win);
    vui_label(root, text);
    vui_widget *row = vui_hbox(root);
    vui_button_set_default(vui_button(row, _("Save"), on_ask_save, NULL));
    vui_button(row, _("Don't save"), on_ask_discard, NULL);
    vui_button(row, _("Cancel"), on_ask_cancel, NULL);
}

static void close_tab(int i)
{
    if (!docs[i]->unsaved)
    {
        close_doc(i);
        return;
    }
    char text[320];
    snprintf(text, sizeof(text), _("Save changes to %s?"), docs[i]->path[0] ? docs[i]->path : _("Untitled"));
    ask_save(i, text);
}

static void on_close(vui_window *w, void *ctx) // the close box, or wm closing every window for a log out
{
    (void)w, (void)ctx;
    int n = 0, which = 0;
    for (int i = 0; i < ndocs; i++)
        if (docs[i]->unsaved)
            n++, which = i;
    if (n == 0)
    {
        close_window_now();
        return;
    }
    char text[320];
    if (n == 1)
        snprintf(text, sizeof(text), _("Save changes to %s?"), docs[which]->path[0] ? docs[which]->path : _("Untitled"));
    else
        snprintf(text, sizeof(text), vui_trn("Save changes to %d file?", "Save changes to %d files?", n), n);
    ask_save(-1, text);
}

// ---- the tab strip ----

static int tab_w(int i)
{
    const char *name = docs[i]->path[0] ? (strrchr(docs[i]->path, '/') ? strrchr(docs[i]->path, '/') + 1 : docs[i]->path) : _("Untitled");
    return vui_text_width(name) + 40;
}

static void tabs_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = 200; *ph = TABS_H; }

static void tabs_draw(vui_widget *w)
{
    const struct vel_theme *t = pal();
    vui_fill(w->win, w->x, w->y, w->w, w->h, t->title_unfocused);
    vui_fill(w->win, w->x, w->y + w->h - 1, w->w, 1, t->outline);
    int x = w->x;
    for (int i = 0; i < ndocs; i++)
    {
        int tw = tab_w(i);
        const char *name = docs[i]->path[0] ? (strrchr(docs[i]->path, '/') ? strrchr(docs[i]->path, '/') + 1 : docs[i]->path) : _("Untitled");
        if (i == current)
            vui_fill(w->win, x, w->y, tw, w->h, t->content_dark);
        vui_text(w->win, x + 12, w->y + (w->h - VUI_FONT_H) / 2, name, i == current ? t->text_strong : t->text_muted);
        int cx = x + tw - 18, cy = w->y + w->h / 2;
        if (docs[i]->unsaved) // UI.md: a 6 px DOT where the x would be
            vui_fill_round(w->win, cx + 2, cy - 3, 6, 6, 3, t->dot);
        else
            vui_text(w->win, cx, w->y + (w->h - VUI_FONT_H) / 2, "×", t->text_muted);
        vui_fill(w->win, x + tw, w->y, 1, w->h, t->outline);
        x += tw + 1;
    }
}

static int tabs_event(vui_widget *w, const struct vui_event *e)
{
    if (e->type != VUI_POINTER_DOWN || e->button != 0)
        return 0;
    int x = w->x;
    for (int i = 0; i < ndocs; i++)
    {
        int tw = tab_w(i);
        if (e->x >= x && e->x < x + tw)
        {
            if (e->x >= x + tw - 22)
                close_tab(i);
            else
                current = i, refresh();
            return 1;
        }
        x += tw + 1;
    }
    return 1;
}

static const struct vui_ops tabs_ops = { tabs_measure, NULL, tabs_draw, tabs_event, NULL };

// ---- the text ----

static int gutter(void) { return line_numbers ? vui_text_width("00000") + 8 : 0; }
static int rows(void) { return (area_w->h - 2 * PAD) / ROW; }

static void show_cursor(void)
{
    int line = line_of(D, D->cur);
    if (line < D->top)
        D->top = line;
    if (line >= D->top + rows())
        D->top = line - rows() + 1;
    vui_invalidate(area_w);
    vui_invalidate(status_w);
    vui_invalidate(tabs_w);
}

static void area_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = 64 * VUI_FONT_W; *ph = 24 * ROW; }

static void area_draw(vui_widget *w)
{
    const struct vel_theme *t = pal();
    struct doc *d = D;
    vui_fill(w->win, w->x, w->y, w->w, w->h, t->content_dark);
    int gx = gutter(), x0 = w->x + gx + PAD;
    bool in_comment = false;
    unsigned char cls[1024];
    size_t i = 0;
    for (int line = 0; line < d->top && i <= d->len; line++) // the comment state at the first line shown
    {
        size_t end = line_end(d, i), n = end - i < sizeof(cls) ? end - i : sizeof(cls);
        colour_line(d->lang, d->buf + i, n, &in_comment, cls);
        i = end + 1;
    }
    int cur_line = line_of(d, d->cur);
    size_t lo = d->anchor < d->cur ? d->anchor : d->cur, hi = d->anchor < d->cur ? d->cur : d->anchor;
    const uint32_t colours[] = { t->text, t->accent, t->sage, t->text_muted, t->sand };
    for (int r = 0; r < rows() + 1 && i <= d->len; r++)
    {
        int y = w->y + PAD + r * ROW, line = d->top + r;
        size_t end = line_end(d, i), n = end - i < sizeof(cls) ? end - i : sizeof(cls);
        if (line == cur_line)
            vui_fill(w->win, w->x + gx, y - 1, w->w - gx, ROW, t->current_line);
        if (line_numbers)
        {
            char num[16];
            snprintf(num, sizeof(num), "%d", line + 1);
            vui_text(w->win, w->x + gx - 6 - vui_text_width(num), y, num, line == cur_line ? t->text_secondary : t->text_faint);
        }
        if (hi > lo && hi > i && lo <= end) // the selected part of this line
        {
            size_t a = lo > i ? lo : i, b = hi < end ? hi : end;
            vui_fill(w->win, x0 + text_w(d->buf + i, a - i), y - 1, text_w(d->buf + a, b - a) + (hi > end ? 4 : 0), ROW, t->hover);
        }
        colour_line(d->lang, d->buf + i, n, &in_comment, cls);
        for (size_t k = 0; k < n;) // a run of one colour at a time
        {
            size_t j = k;
            while (j < n && cls[j] == cls[k])
                j++;
            vui_text_n(w->win, x0 + text_w(d->buf + i, k), y, d->buf + i + k, (int)(j - k), colours[cls[k]]);
            k = j;
        }
        if (d->cur >= i && d->cur <= end && vui_has_focus(w))
            vui_fill(w->win, x0 + text_w(d->buf + i, d->cur - i), y, 1, ROW - 2, t->text_strong);
        i = end + 1;
    }
}

static int utf8(char *u, int ch)
{
    if (ch < 0x80)
        return u[0] = ch, 1;
    if (ch < 0x800)
        return u[0] = 0xC0 | ch >> 6, u[1] = 0x80 | (ch & 63), 2;
    if (ch < 0x10000)
        return u[0] = 0xE0 | ch >> 12, u[1] = 0x80 | (ch >> 6 & 63), u[2] = 0x80 | (ch & 63), 3;
    return u[0] = 0xF0 | ch >> 18, u[1] = 0x80 | (ch >> 12 & 63), u[2] = 0x80 | (ch >> 6 & 63), u[3] = 0x80 | (ch & 63), 4;
}

static void show_bar(int mode);
static void command(int item);

static int area_event_input(vui_widget *w, const struct vui_event *e)
{
    struct doc *d = D;
    if (e->type == VUI_SCROLL)
    {
        d->top -= e->delta * 3;
        int last = line_of(d, d->len);
        d->top = d->top < 0 ? 0 : d->top > last ? last : d->top;
        vui_invalidate(w);
        return 1;
    }
    static bool dragging; // the left button is down: moving selects
    if (e->type == VUI_POINTER_UP && e->button == 0)
    {
        dragging = false;
        return 1;
    }
    if ((e->type == VUI_POINTER_DOWN && e->button == 0) || (e->type == VUI_POINTER_MOVE && dragging))
    {
        bool extend = e->type == VUI_POINTER_MOVE || (e->mods & VUI_SHIFT);
        dragging = true;
        vui_focus(w);
        int line = d->top + (e->y - w->y - PAD) / ROW;
        size_t s = start_of_line(d, line < 0 ? 0 : line);
        d->cur = at_x(d, s, e->x - w->x - gutter() - PAD);
        if (!extend)
            d->anchor = d->cur;
        d->last_op = 0;
        show_cursor();
        return 1;
    }
    if (e->type != VUI_KEY)
        return 0;
    if (e->mods & VUI_CTRL) // the shortcuts of the menus
    {
        static const char keys[] = "nosw zyxcvafg";
        const char *k = e->ch > 0 && e->ch < 128 ? strchr(keys, e->ch | 0x20) : NULL;
        if (k == NULL || *k == ' ')
            return 0;
        command((int)(k - keys));
        return 1;
    }
    bool shift = e->mods & VUI_SHIFT, moved = true;
    switch (e->key)
    {
    case VUI_KEY_LEFT:
        if (d->cur > 0)
            while (d->cur > 0 && cont(d->buf[--d->cur]))
                ;
        break;
    case VUI_KEY_RIGHT:
        if (d->cur < d->len)
            while (++d->cur < d->len && cont(d->buf[d->cur]))
                ;
        break;
    case VUI_KEY_HOME: d->cur = line_start(d, d->cur); break;
    case VUI_KEY_END: d->cur = line_end(d, d->cur); break;
    case VUI_KEY_UP:
    case VUI_KEY_DOWN:
    {
        size_t s = line_start(d, d->cur), t;
        int x = x_of(d, d->cur);
        if (e->key == VUI_KEY_UP)
        {
            if (s == 0)
                break;
            t = line_start(d, s - 1);
        }
        else
        {
            t = line_end(d, d->cur) + 1;
            if (t > d->len)
                break;
        }
        d->cur = at_x(d, t, x);
        break;
    }
    default:
        moved = false;
    }
    if (moved)
    {
        if (!shift)
            d->anchor = d->cur;
        d->last_op = 0;
        show_cursor();
        return 1;
    }
    switch (e->key)
    {
    case VUI_KEY_BACKSPACE:
        if (d->cur > 0 || d->anchor != d->cur)
        {
            size_t from = d->cur;
            while (from > 0 && cont(d->buf[--from]))
                ;
            erase(d, from, d->cur);
        }
        break;
    case VUI_KEY_DELETE:
        if (d->cur < d->len || d->anchor != d->cur)
        {
            size_t to = d->cur < d->len ? d->cur + 1 : d->cur;
            while (to < d->len && cont(d->buf[to]))
                to++;
            erase(d, d->cur, to);
        }
        break;
    case VUI_KEY_ENTER:
    {
        size_t s = line_start(d, d->cur), n = 0; // the new line keeps this one's indentation
        while (s + n < d->cur && (d->buf[s + n] == ' ' || d->buf[s + n] == '\t'))
            n++;
        char ind[128] = "\n";
        n = n < sizeof(ind) - 1 ? n : sizeof(ind) - 1;
        memcpy(ind + 1, d->buf + s, n);
        insert(d, ind, n + 1, OP_TYPE);
        break;
    }
    case VUI_KEY_TAB:
        insert(d, d->indent ? "        " : "\t", d->indent ? (size_t)d->indent : 1, OP_TYPE);
        break;
    case VUI_KEY_ESC:
        show_bar(0);
        break;
    default:
    {
        if (e->ch < 32 || (e->mods & VUI_ALT))
            return 0;
        char u[4];
        insert(d, u, utf8(u, e->ch), OP_TYPE);
    }
    }
    show_cursor();
    return 1;
}

// the event, and for the screen reader (M64) the line or the character it moved to, or the one typed
static int area_event(vui_widget *w, const struct vui_event *e)
{
    struct doc *d = D;
    size_t cur = d->cur, len = d->len;
    int used = area_event_input(w, e);
    if (!used || e->type != VUI_KEY || (e->mods & VUI_CTRL) || d != D)
        return used;
    if (e->key == VUI_KEY_UP || e->key == VUI_KEY_DOWN || e->key == VUI_KEY_ENTER)
    {
        size_t s = line_start(d, d->cur);
        vui_say(d->buf + s, (int)(line_end(d, d->cur) - s));
    }
    else if (d->len > len && d->cur > cur)
        vui_say(d->buf + cur, (int)(d->cur - cur));
    else if (d->cur != cur || d->len != len)
    {
        size_t to = d->cur;
        while (to < d->len && (to == d->cur || cont(d->buf[to])))
            to++;
        vui_say(d->buf + d->cur, (int)(to - d->cur));
    }
    return used;
}

static const struct vui_ops area_ops = { area_measure, NULL, area_draw, area_event, NULL };

// ---- the status bar: a click on the indent, the line ending or the language changes it ----

static int seg_x[6];

static void status_text(int seg, char *out, size_t n)
{
    struct doc *d = D;
    if (seg == 0)
        snprintf(out, n, _("Ln %d, Col %d"), line_of(d, d->cur) + 1, (int)(d->cur - line_start(d, d->cur)) + 1);
    else if (seg == 1)
        snprintf(out, n, d->indent ? _("Spaces: %d") : _("Tabs"), d->indent);
    else if (seg == 2)
        snprintf(out, n, "UTF-8");
    else if (seg == 3)
        snprintf(out, n, d->crlf ? "CRLF" : "LF");
    else
        snprintf(out, n, "%s", _(lang_names[d->lang]));
}

static void status_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = 200; *ph = STATUS_H; }

static void status_draw(vui_widget *w)
{
    const struct vel_theme *t = pal();
    vui_fill(w->win, w->x, w->y, w->w, w->h, t->title_unfocused);
    vui_fill(w->win, w->x, w->y, w->w, 1, t->outline);
    int x = w->x + 12;
    for (int s = 0; s < 5; s++)
    {
        char text[48];
        status_text(s, text, sizeof(text));
        seg_x[s] = x;
        vui_text(w->win, x, w->y + (w->h - VUI_FONT_H) / 2 + 1, text, t->text_muted);
        x += vui_text_width(text) + 16;
    }
    seg_x[5] = x;
}

static int status_event(vui_widget *w, const struct vui_event *e)
{
    (void)w;
    if (e->type != VUI_POINTER_DOWN || e->button != 0)
        return 0;
    struct doc *d = D;
    int s = 0;
    while (s < 5 && e->x >= seg_x[s + 1])
        s++;
    if (s == 0)
        show_bar(2);
    else if (s == 1)
        d->indent = d->indent == 4 ? 2 : d->indent == 2 ? 0 : 4;
    else if (s == 3)
        d->crlf = !d->crlf, d->unsaved = true;
    else if (s == 4)
        d->lang = (d->lang + 1) % NLANGS;
    refresh();
    return 1;
}

static const struct vui_ops status_ops = { status_measure, NULL, status_draw, status_event, NULL };

// ---- the find and go-to-line bar ----

static void on_bar_enter(vui_widget *w, void *ctx)
{
    (void)ctx;
    const char *text = vui_textbox_text(w);
    if (bar_mode == 1)
    {
        if (!find_next(D, text))
            vui_message_box(_("Find"), _("Not found."));
    }
    else
    {
        int line = atoi(text);
        if (line > 0)
            D->cur = D->anchor = start_of_line(D, line - 1);
        show_bar(0);
    }
    show_cursor();
}

static void on_bar_close(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    show_bar(0);
}

static void show_bar(int mode)
{
    while (bars->first)
        vui_destroy(bars->first);
    bar_mode = mode;
    find_box = NULL;
    if (mode)
    {
        vui_widget *row = vui_hbox(bars);
        vui_label(row, mode == 1 ? _("Find:") : _("Go to line:"));
        find_box = vui_textbox(row, mode == 1 ? 24 : 6);
        vui_textbox_on_enter(find_box, on_bar_enter, NULL);
        vui_button(row, _("Done"), on_bar_close, NULL);
        vui_focus(find_box);
    }
    else
        vui_focus(area_w);
    vui_changed(bars);
}

// ---- menus ----

enum { CMD_NEW, CMD_OPEN, CMD_SAVE, CMD_CLOSE_TAB, CMD_NONE, CMD_UNDO, CMD_REDO, CMD_CUT, CMD_COPY, CMD_PASTE,
       CMD_ALL, CMD_FIND, CMD_GOTO, CMD_SAVE_AS, CMD_NUMBERS, CMD_PRINT };

// M43: the document's text as a PDF (pdf.h) to the printer at uri (ipp.h); the job's id, or -1
static int print_doc(struct doc *d, const char *uri)
{
    char *text = malloc(d->len + 1);
    if (text == NULL)
        return -1;
    memcpy(text, d->buf, d->len);
    text[d->len] = '\0';
    size_t n = 0;
    char *pdf = pdf_text(text, &n);
    free(text);
    const char *name = d->path[0] ? (strrchr(d->path, '/') ? strrchr(d->path, '/') + 1 : d->path) : _("Untitled");
    int job = pdf ? ipp_print(uri, name, pdf, n) : -1;
    free(pdf);
    return job;
}

static void printed(const char *uri, void *ctx)
{
    (void)ctx;
    char text[80];
    int job = print_doc(D, uri);
    if (job < 0)
        snprintf(text, sizeof(text), "%s", _("The printer did not take it."));
    else
        snprintf(text, sizeof(text), _("Sent to the printer (job %d)."), job);
    vui_message_box(_("Print"), text);
}

static void command(int item)
{
    struct doc *d = D;
    switch (item)
    {
    case CMD_NEW:
        if (new_doc(NULL))
            current = ndocs - 1;
        break;
    case CMD_OPEN: vui_file_dialog(_("Open"), false, ".", NULL, opened, NULL); break;
    case CMD_SAVE: save(d); break;
    case CMD_SAVE_AS: vui_file_dialog(_("Save As"), true, ".", NULL, saved_as, d); break;
    case CMD_PRINT: vui_print_dialog(_("Print"), printed, NULL); break;
    case CMD_CLOSE_TAB: close_tab(current); return;
    case CMD_UNDO: undo(d); break;
    case CMD_REDO: redo(d); break;
    case CMD_CUT: copy(d); erase_selection(d); break;
    case CMD_COPY: copy(d); break;
    case CMD_PASTE: paste(d); break;
    case CMD_ALL: d->anchor = 0; d->cur = d->len; break;
    case CMD_FIND: show_bar(1); break;
    case CMD_GOTO: show_bar(2); break;
    case CMD_NUMBERS: line_numbers = !line_numbers; break;
    }
    refresh();
    show_cursor();
}

static void on_file(int item, void *ctx)
{
    (void)ctx;
    static const int map[] = { CMD_NEW, CMD_OPEN, CMD_SAVE, CMD_SAVE_AS, CMD_PRINT, CMD_CLOSE_TAB };
    command(map[item]);
}

static void on_edit(int item, void *ctx)
{
    (void)ctx;
    static const int map[] = { CMD_UNDO, CMD_REDO, CMD_CUT, CMD_COPY, CMD_PASTE, CMD_ALL, CMD_FIND, CMD_GOTO };
    command(map[item]);
}

static void on_view(int item, void *ctx)
{
    (void)ctx, (void)item;
    command(CMD_NUMBERS);
}

// a file dragged here from the file manager opens in a tab (M32b)
static void on_drop(vui_window *w, int x, int y, void *ctx)
{
    (void)w, (void)x, (void)y, (void)ctx;
    char *path = vui_drop_payload();
    if (path[0])
        opened(path, NULL);
    free(path);
}

// ---- edit --selftest FILE FILE hello.c: what make test checks (M37d) ----

static int selftest(void)
{
    int bad = 0;
#define ECHECK(c) do { if (!(c)) { printf("edit-selftest: %s (line %d)\n", #c, __LINE__); bad++; } } while (0)
    ECHECK(ndocs == 3);
    current = 2;
    struct doc *d = D;
    ECHECK(d->lang == LANG_C);
    unsigned char cls[256];
    bool in_comment = false;
    const char *line = "int main(void) { return printf(\"hi\") + 0; } // done";
    colour_line(LANG_C, line, strlen(line), &in_comment, cls);
    ECHECK(cls[0] == CL_KEYWORD && cls[17] == CL_KEYWORD && cls[32] == CL_STRING && cls[39] == CL_NUMBER && cls[strlen(line) - 1] == CL_COMMENT
           && cls[4] == CL_TEXT);
    char *before = malloc(d->len + 1);
    memcpy(before, d->buf, d->len);
    size_t before_len = d->len;
    ECHECK(find_next(d, "printf") && d->cur - d->anchor == 6 && memcmp(d->buf + d->anchor, "printf", 6) == 0);
    d->cur = d->anchor = 0;
    vui_clipboard_set("PASTED\n");
    insert(d, "x", 1, OP_TYPE);
    insert(d, "y", 1, OP_TYPE); // typing: one step
    paste(d);
    ECHECK(d->len == before_len + 9 && memcmp(d->buf, "xyPASTED\n", 9) == 0 && d->unsaved);
    undo(d);
    ECHECK(d->len == before_len + 2);
    undo(d); // past the paste, and the typing in one step
    ECHECK(d->len == before_len && memcmp(d->buf, before, before_len) == 0);
    redo(d);
    redo(d);
    ECHECK(d->len == before_len + 9);
    current = 0;
    d = D;
    d->cur = d->anchor = 0;
    insert(d, "ab", 2, OP_TYPE);
    d->anchor = 0; // select "ab", cut it
    command(CMD_CUT);
    ECHECK(memcmp(d->buf, "ab", 2) != 0);
    command(CMD_PASTE);
    ECHECK(memcmp(d->buf, "ab", 2) == 0);
    free(before);
    printf(bad ? "edit-selftest: %d failed\n" : "edit-selftest: ok\n", bad);
    return bad != 0;
}

int main(int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "--print") == 0) // edit --print PRINTER FILE: what File > Print does, with no window
    {
        static struct doc d; // big (its undo steps): not on the stack
        if (load(&d, argv[3]) < 0)
            return 1;
        snprintf(d.path, sizeof(d.path), "%s", argv[3]);
        int job = print_doc(&d, argv[2]);
        if (job >= 0)
            printf("edit: printed job %d\n", job);
        return job < 0;
    }
    bool test = argc > 1 && strcmp(argv[1], "--selftest") == 0;
    win = vui_window_new(_("Editor"), 760, 520);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    vui_box_set(root, 0, 0);
    vui_widget *bar = vui_menubar(root);
    static const char *const file_items[] = { N_("New"), N_("Open…"), N_("Save"), N_("Save As…"), N_("Print…"), N_("Close tab") };
    static const char *const edit_items[] = { N_("Undo"), N_("Redo"), N_("Cut"), N_("Copy"), N_("Paste"), N_("Select all"), N_("Find…"), N_("Go to line…") };
    static const char *const view_items[] = { N_("Line numbers") };
    vui_menubar_add(bar, N_("File"), file_items, 6, on_file, NULL);
    vui_menubar_add(bar, N_("Edit"), edit_items, 8, on_edit, NULL);
    vui_menubar_add(bar, N_("View"), view_items, 1, on_view, NULL);
    tabs_w = calloc(1, sizeof(vui_widget));
    vui_widget_init(tabs_w, root, &tabs_ops);
    area_w = calloc(1, sizeof(vui_widget));
    vui_widget_init(area_w, root, &area_ops);
    vui_name(area_w, _("Text"));
    area_w->flags |= VUI_FOCUSABLE | VUI_EXPAND | VUI_WANTS_TAB;
    area_w->cursor = 1;
    bars = vui_vbox(root);
    vui_box_set(bars, 0, 0);
    status_w = calloc(1, sizeof(vui_widget));
    vui_widget_init(status_w, root, &status_ops);
    for (int i = 1 + test; i < argc; i++)
    {
        struct doc *d = new_doc(argv[i]);
        if (d && load(d, argv[i]) < 0) // a new file: saved under that name
            d->lang = lang_of(argv[i], "");
    }
    if (ndocs == 0)
        new_doc(NULL);
    current = 0;
    if (test)
        return selftest();
    vui_on_drop(win, on_drop, NULL);
    vui_on_close(win, on_close, NULL);
    vui_focus(area_w);
    refresh();
    return vui_run(win);
}
