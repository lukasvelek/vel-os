// Editor (M37d): edit [FILE[:LINE[:COLUMN]]...]. Files in tabs (a dot marks unsaved changes), line numbers, the current line, syntax
// colours for C, shell, Lua and Swift, long lines on several rows (View > Wrap long lines), a selection (Shift with the arrows,
// a double click for a word, a triple one for the line, Ctrl A), cut, copy and paste, undo and redo, a find
// bar (Ctrl F), replace (Ctrl H), go to line (Ctrl G), and a status bar whose indent, line ending and language a click changes. Closing
// a tab or the window with unsaved changes asks first. edit --selftest FILE... (run by make test under wm) checks
// itself on the files it opened.
// shortcut: the whole text is one buffer per file, and undo keeps whole copies (64 steps)
#define _GNU_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <velos/settings.h>
#include <velos/theme.h>
#include <velos/vui.h>
#include <wchar.h>
#include "ipp.h"
#include "pdf.h"
#include "vui/round.h"
#include "vui/word.h"

#define ROW 20
#define PAD 8        // over the first line
#define GUTTER_PAD 10
#define TAB 4        // columns
#define BLINK 530    // ms
#define TABS_H 28
#define STATUS_H 22
#define MAX_DOCS 16
#define PAGE_UP 104  // keys vui.h has no name for
#define PAGE_DOWN 109
#define MAX_UNDO 64

enum { LANG_PLAIN, LANG_C, LANG_SHELL, LANG_LUA, LANG_SWIFT, NLANGS };
static const char *const lang_names[NLANGS] = { N_("Plain text"), "C", "Shell", "Lua", "Swift" };
enum { CL_TEXT, CL_TYPE, CL_KEYWORD, CL_STRING, CL_COMMENT, CL_NUMBER }; // KEYWORD: control words and the preprocessor

struct snap { char *buf; size_t len, cur; };

struct doc {
    char path[256];
    char *buf;
    size_t len, cap, cur, anchor; // anchor != cur: the selection between them
    size_t top;                   // where the first row shown starts
    int left;                     // columns out of view on the left, when lines do not wrap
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
static vui_widget *tabs_w, *area_w, *status_w, *bars, *find_box, *replace_box;
static bool line_numbers = true, wrapping = true;
static int bar_mode; // the bar shown: 0 none, 1 find, 2 go to line, 3 find and replace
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

// the character at s (n bytes left): its bytes, and its columns when it starts at column col
static int char_at(const char *s, size_t n, int col, int *cols)
{
    int len = 1, cp = (unsigned char)*s;
    if (cp >= 0xC0)
        for (cp &= cp >= 0xF0 ? 7 : cp >= 0xE0 ? 15 : 31; (size_t)len < n && cont(s[len]); len++)
            cp = cp << 6 | (s[len] & 63);
    *cols = cp == '\t' ? TAB - col % TAB : cp >= 0x300 && wcwidth(cp) >= 0 ? wcwidth(cp) : 1;
    return len;
}

static int cols_of(const char *s, size_t n) // of a line's first n bytes
{
    int col = 0, c;
    for (size_t i = 0; i < n; col += c)
        i += char_at(s + i, n - i, col, &c);
    return col;
}

static int px(int cols) { return cols * vui_text_width_as(VUI_MONO, "0000000000", 10) / 10; } // VUI_MONO_W, or what the scale rounds it to
static int text_w(const char *s, size_t n) { return px(cols_of(s, n)); }

// A line too long for the window goes on in the next row, from its last space that fits.
static int room = 80; // columns in a row; without wrapping no line reaches it
static int view = 80; // columns the window has room for

static size_t row_end(struct doc *d, size_t i) // of the row that starts at i: a newline, the text's end, or the next row
{
    size_t k = i, space = 0;
    for (int col = 0, c; k < d->len && d->buf[k] != '\n'; col += c)
    {
        int len = char_at(d->buf + k, d->len - k, col, &c);
        bool blank = d->buf[k] == ' ' || d->buf[k] == '\t'; // it may hang over the edge
        if (col + c > room && !blank && k > i)
            return space ? space : k;
        k += len;
        if (blank)
            space = k;
    }
    return k;
}

static bool wraps(struct doc *d, size_t end) { return end < d->len && d->buf[end] != '\n'; } // a row that ends here

static size_t row_start(struct doc *d, size_t i) // of the row i is in
{
    size_t s = line_start(d, i), e;
    while ((e = row_end(d, s)) <= i && wraps(d, e))
        s = e;
    return s;
}

static size_t step_rows(struct doc *d, size_t s, int n) // the start of the row n below this one (above: negative)
{
    for (; n < 0 && s > 0; n++)
        s = row_start(d, s - 1);
    for (; n > 0; n--)
    {
        size_t e = row_end(d, s);
        if (e == d->len)
            break;
        s = e + !wraps(d, e);
    }
    return s;
}

static size_t row_last(struct doc *d, size_t s) // the last place in the row for the cursor
{
    size_t e = row_end(d, s);
    if (wraps(d, e)) // e itself is in the next row
        while (e > s && cont(d->buf[--e]))
            ;
    return e;
}

static size_t at_x(struct doc *d, size_t start, int x) // the place in the row nearest x
{
    size_t end = row_last(d, start), i = start;
    int col = 0, c;
    while (i < end)
    {
        int len = char_at(d->buf + i, end - i, col, &c);
        if (px(2 * col + c) > 2 * x) // past the character's middle
            break;
        i += len;
        col += c;
    }
    return i;
}

static int x_of(struct doc *d, size_t i)
{
    size_t s = row_start(d, i);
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
    if (dot && strcmp(dot, ".swift") == 0)
        return LANG_SWIFT;
    if ((dot && strcmp(dot, ".sh") == 0) || strncmp(text, "#!/bin/sh", 9) == 0 || strncmp(text, "#!/bin/dash", 11) == 0)
        return LANG_SHELL;
    return LANG_PLAIN;
}

static bool one_of(const char *words, const char *s, size_t n) // words: " int char "
{
    char w[32];
    return n < sizeof(w) - 2 && snprintf(w, sizeof(w), " %.*s ", (int)n, s) > 0 && strstr(words, w);
}

static int word_class(int lang, const char *s, size_t n)
{
    static const char *const types[NLANGS] = {
        [LANG_C] = " int char void struct static const unsigned long short sizeof typedef enum union extern float double bool true false"
                   " NULL signed volatile inline size_t ssize_t int8_t int16_t int32_t int64_t uint8_t uint16_t uint32_t uint64_t ",
        [LANG_SHELL] = " export local set shift unset ", [LANG_LUA] = " false function local nil true ",
        [LANG_SWIFT] = " let var func struct class enum protocol extension actor import init deinit subscript typealias associatedtype static"
                       " public private fileprivate internal open final mutating override lazy weak unowned inout some any self Self super nil"
                       " true false Int Double Float Bool String Character Array Dictionary Set Optional Void Any " };
    static const char *const control[NLANGS] = {
        [LANG_C] = " return if else for while do switch case break continue goto default ",
        [LANG_SHELL] = " if then else elif fi for while do done case esac in function return exit until break continue ",
        [LANG_LUA] = " and break do else elseif end for goto if in not or repeat return then until while ",
        [LANG_SWIFT] = " return if else for while repeat switch case break continue default guard defer do try catch throw throws rethrows"
                       " fallthrough where in is as async await " };
    return lang == LANG_PLAIN ? CL_TEXT : one_of(types[lang], s, n) ? CL_TYPE : one_of(control[lang], s, n) ? CL_KEYWORD : CL_TEXT;
}

static bool word_char(char c) { return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }

// the class of each byte of a line; *in_comment carries a block comment from line to line.
// shortcut: Swift's block comments don't nest, and only the first line of a """ text is a string's colour; carry more than a bool when it shows
static void colour_line(int lang, const char *s, size_t n, bool *in_comment, unsigned char *cls)
{
    memset(cls, CL_TEXT, n);
    if (lang == LANG_PLAIN)
        return;
    size_t i = 0;
    bool slashes = lang == LANG_C || lang == LANG_SWIFT;
    if (slashes && !*in_comment) // #include, #if
    {
        size_t j = 0;
        while (j < n && (s[j] == ' ' || s[j] == '\t'))
            j++;
        if (j < n && s[j] == '#')
        {
            i = j + 1 + strspn(s + j + 1, " \t");
            while (i < n && word_char(s[i]))
                i++;
            i = i < n ? i : n;
            memset(cls + j, CL_KEYWORD, i - j);
        }
    }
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
        bool line_comment = (slashes && s[i] == '/' && i + 1 < n && s[i + 1] == '/') || (lang == LANG_SHELL && s[i] == '#')
                            || (lang == LANG_LUA && s[i] == '-' && i + 1 < n && s[i + 1] == '-');
        if (line_comment)
        {
            memset(cls + i, CL_COMMENT, n - i);
            return;
        }
        if (slashes && s[i] == '/' && i + 1 < n && s[i + 1] == '*')
        {
            *in_comment = true;
            cls[i] = cls[i + 1] = CL_COMMENT;
            i += 2;
            continue;
        }
        if (s[i] == '"' || (s[i] == '\'' && lang != LANG_SWIFT))
        {
            size_t j = i + 1;
            while (j < n && s[j] != s[i])
                j += s[j] == '\\' ? 2 : 1;
            j = j < n ? j + 1 : n;
            memset(cls + i, CL_STRING, j - i);
            i = j;
            continue;
        }
        if (lang == LANG_SWIFT && s[i] == '@' && i + 1 < n && word_char(s[i + 1])) // @MainActor
        {
            do
                cls[i++] = CL_KEYWORD;
            while (i < n && word_char(s[i]));
            continue;
        }
        if (word_char(s[i]) && (i == 0 || !word_char(s[i - 1])))
        {
            size_t j = i;
            while (j < n && word_char(s[j]))
                j++;
            int c = s[i] >= '0' && s[i] <= '9' ? CL_NUMBER : word_class(lang, s + i, j - i);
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

static bool selected_is(struct doc *d, const char *text)
{
    char *s = selection(d);
    bool same = s && strcmp(s, text) == 0;
    free(s);
    return same;
}

static int replace_all(struct doc *d, const char *text, const char *with) // in one undo step; how many
{
    size_t n = strlen(text), m = strlen(with), count = 0, w = 0;
    for (size_t i = 0; n > 0 && i + n <= d->len;)
        if (memcmp(d->buf + i, text, n) == 0)
            count++, i += n;
        else
            i++;
    if (count == 0)
        return 0;
    remember(d, OP_OTHER);
    size_t cap = d->len - count * n + count * m + 1, cur = 0;
    char *out = malloc(cap);
    for (size_t i = 0; i < d->len;)
    {
        if (i <= d->cur)
            cur = w;
        if (i + n <= d->len && memcmp(d->buf + i, text, n) == 0)
            memcpy(out + w, with, m), w += m, i += n;
        else
            out[w++] = d->buf[i++];
    }
    d->cur = d->anchor = d->cur == d->len ? w : cur;
    free(d->buf);
    d->buf = out;
    d->cap = cap;
    d->len = w;
    d->unsaved = true;
    d->last_op = OP_OTHER;
    return (int)count;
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

// as compilers name a place: FILE:LINE or FILE:LINE:COLUMN (counted in bytes), if there is no file of that very name.
// The numbers go off the path
static void place_of(char *path, int *line, int *column)
{
    struct stat st;
    int n[2] = { 0, 0 }, found = 0;
    char *ends[2];
    size_t len = strlen(path);
    if (stat(path, &st) == 0)
        return;
    for (char *end = path + len; found < 2; found++)
    {
        char *digits = end;
        while (digits > path && digits[-1] >= '0' && digits[-1] <= '9')
            digits--;
        if (digits == end || digits - path < 2 || digits[-1] != ':')
            break;
        n[found] = atoi(digits);
        ends[found] = end = digits - 1;
    }
    if (found == 0)
        return;
    *ends[found - 1] = '\0';
    *line = n[found - 1];
    *column = found == 2 ? n[0] : 1;
}

static void go_to(struct doc *d, int line, int column)
{
    size_t at = start_of_line(d, line > 0 ? line - 1 : 0), end = line_end(d, at);
    at += column > 1 ? (size_t)column - 1 : 0;
    at = at < end ? at : end;
    while (at > 0 && at < d->len && (d->buf[at] & 0xC0) == 0x80) // not inside a character
        at--;
    d->cur = d->anchor = at;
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

static const char *doc_name(struct doc *d)
{
    const char *slash = strrchr(d->path, '/');
    return d->path[0] == '\0' ? _("Untitled") : slash ? slash + 1 : d->path;
}

static void refresh(void)
{
    vui_invalidate(tabs_w);
    vui_invalidate(area_w);
    vui_invalidate(status_w);
    char title[300], dir[PATH_MAX] = "", full[PATH_MAX]; // "hello.c — ~/user"
    if (D->path[0])
        snprintf(dir, sizeof(dir), "%.*s", strrchr(D->path, '/') ? (int)(strrchr(D->path, '/') - D->path) + 1 : 1, strchr(D->path, '/') ? D->path : ".");
    const char *home = getenv("HOME");
    size_t h = home ? strlen(home) : 0;
    if (dir[0] == '\0' || realpath(dir, full) == NULL)
        snprintf(title, sizeof(title), "%s", doc_name(D));
    else if (h > 1 && strncmp(full, home, h) == 0 && (full[h] == '/' || full[h] == '\0'))
        snprintf(title, sizeof(title), "%s \u2014 ~%s", doc_name(D), full + h);
    else
        snprintf(title, sizeof(title), "%s \u2014 %s", doc_name(D), full);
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
    vui_button(row, _("Don't save"), on_ask_discard, NULL);
    vui_button(row, _("Cancel"), on_ask_cancel, NULL);
    vui_widget *save_button = vui_button(row, _("Save"), on_ask_save, NULL);
    vui_button_set_default(save_button);
    vui_focus(save_button);
}

static void close_tab(int i)
{
    if (!docs[i]->unsaved)
    {
        close_doc(i);
        return;
    }
    char text[320];
    snprintf(text, sizeof(text), _("Save changes to %s?"), doc_name(docs[i]));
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
        snprintf(text, sizeof(text), _("Save changes to %s?"), doc_name(docs[which]));
    else
        snprintf(text, sizeof(text), vui_trn("Save changes to %d file?", "Save changes to %d files?", n), n);
    ask_save(-1, text);
}

// ---- the tab strip ----

static int hot_x = -1; // the pointer over the strip, or -1

static int tab_at(vui_widget *w, int x, int *left) // the tab there and its left edge, or -1
{
    int at = vui_rtl() ? w->x + w->w : w->x;
    for (int i = 0; i < ndocs; i++)
    {
        int tw = vui_tab_width(doc_name(docs[i]));
        at -= vui_rtl() ? tw : 0;
        if (x >= at && x < at + tw)
            return *left = at, i;
        at += vui_rtl() ? 0 : tw;
    }
    return -1;
}

static void tabs_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = 200; *ph = TABS_H; }

static void tabs_draw(vui_widget *w)
{
    vui_fill(w->win, w->x, w->y, w->w, w->h, pal()->title_unfocused);
    vui_fill(w->win, w->x, w->y + w->h - 1, w->w, 1, pal()->outline);
    int x = vui_rtl() ? w->x + w->w : w->x, left = 0, hot = hot_x < 0 ? -1 : tab_at(w, hot_x, &left);
    for (int i = 0; i < ndocs; i++)
    {
        int tw = vui_tab_width(doc_name(docs[i]));
        x -= vui_rtl() ? tw : 0;
        bool over = i == hot && vui_tab_close_at(doc_name(docs[i]), hot_x - left);
        vui_tab_draw(w->win, x, w->y, doc_name(docs[i]), VUI_TAB_CLOSES | (i == current ? VUI_TAB_SHOWN : 0)
                     | (docs[i]->unsaved ? VUI_TAB_UNSAVED : 0) | (over ? VUI_TAB_CLOSE_HOT : 0));
        x += vui_rtl() ? 0 : tw;
    }
}

static int tabs_event(vui_widget *w, const struct vui_event *e)
{
    if (e->type == VUI_POINTER_MOVE || e->type == VUI_POINTER_LEAVE)
    {
        hot_x = e->type == VUI_POINTER_MOVE ? e->x : -1;
        vui_invalidate(w);
        return 1;
    }
    if (e->type != VUI_POINTER_DOWN || e->button != 0)
        return 0;
    int left, i = tab_at(w, e->x, &left);
    if (i >= 0 && vui_tab_close_at(doc_name(docs[i]), e->x - left))
        close_tab(i);
    else if (i >= 0)
        current = i, refresh();
    return 1;
}

static const struct vui_ops tabs_ops = { tabs_measure, NULL, tabs_draw, tabs_event, NULL };

// ---- the text ----

static bool caret_on = true; // it blinks

static int gutter(void) // up to the text: the numbers with 10 px on each side
{
    int digits = 3;
    for (int n = line_of(D, D->len) + 1; n >= 1000 && line_numbers; n /= 10)
        digits++;
    return line_numbers ? px(digits) + 2 * GUTTER_PAD : GUTTER_PAD;
}

static int rows(void) { return (area_w->h - PAD) / ROW; }

static void fit_rows(void) // to the window's width; the top is the start of a row again
{
    view = area_w->w > 0 ? (area_w->w - gutter() - 4) / px(1) : 80;
    view = view < 8 ? 8 : view;
    room = wrapping ? view : INT_MAX - TAB;
    D->left = wrapping ? 0 : D->left;
    D->top = row_start(D, D->top < D->len ? D->top : D->len);
}

static void blink(vui_window *w, void *ctx)
{
    (void)w, (void)ctx;
    size_t at = row_start(D, D->cur), s = D->top;
    int y = PAD;
    for (; s < at && y < area_w->h; y += ROW)
        s = step_rows(D, s, 1);
    int x = x_of(D, D->cur) - px(D->left);
    if (!vui_has_focus(area_w) || s != at || x < 0)
        return;
    caret_on = !caret_on;
    vui_canvas_invalidate(area_w, gutter() + x, y, 2, ROW);
}

static void restart_blink(void) // a caret that moves stays visible
{
    static int timer;
    caret_on = true;
    if (timer > 0)
        vui_timer_cancel(win, timer);
    timer = vui_timer(win, BLINK, true, blink, NULL);
}

static void show_cursor(void)
{
    fit_rows();
    size_t at = row_start(D, D->cur);
    if (at < D->top)
        D->top = at;
    size_t first = step_rows(D, at, -(rows() > 1 ? rows() - 1 : 0)); // with the cursor in the last row
    if (D->top < first)
        D->top = first;
    int col = wrapping ? 0 : cols_of(D->buf + at, D->cur - at), near = view / 4; // sideways a few columns at once
    if (col < D->left)
        D->left = col > near ? col - near : 0;
    else if (col > D->left + view)
        D->left = col - view + near;
    restart_blink();
    vui_invalidate(area_w);
    vui_invalidate(status_w);
    vui_invalidate(tabs_w);
}

static void area_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = 64 * VUI_FONT_W; *ph = 10 * ROW; } // the least; it expands

static void area_draw(vui_widget *w)
{
    const struct vel_theme *t = pal();
    struct doc *d = D;
    vui_fill(w->win, w->x, w->y, w->w, w->h, t->content_dark);
    fit_rows();
    int gx = gutter(), x0 = w->x + gx;
    bool in_comment = false;
    static unsigned char *cls; // the line's colours
    static size_t cls_cap;
    if (cls_cap < d->len + 1)
        cls = realloc(cls, cls_cap = d->len + 1);
    size_t i = d->top, ls = line_start(d, i);
    int line = 0;
    for (size_t k = 0; k < ls; line++) // the comment state at the first line shown
    {
        size_t end = line_end(d, k);
        colour_line(d->lang, d->buf + k, end - k, &in_comment, cls);
        k = end + 1;
    }
    colour_line(d->lang, d->buf + ls, line_end(d, ls) - ls, &in_comment, cls);
    int cur_line = line_of(d, d->cur);
    size_t lo = d->anchor < d->cur ? d->anchor : d->cur, hi = d->anchor < d->cur ? d->cur : d->anchor;
    const uint32_t colours[] = { [CL_TEXT] = t->text, [CL_TYPE] = t->accent, [CL_KEYWORD] = t->sand, [CL_STRING] = t->sage,
                                 [CL_COMMENT] = t->text_muted, [CL_NUMBER] = t->text };
    uint32_t selected = mix(t->content_dark, t->accent, t == &vel_theme_light ? 51 : 77); // 20 %, 30 %
    for (int r = 0; r < rows() + 1 && i <= d->len; r++)
    {
        int y = w->y + PAD + r * ROW;
        size_t end = row_end(d, i), n = end - i;
        bool more = wraps(d, end);
        const unsigned char *cl = cls + (i - ls);
        if (line == cur_line)
            vui_fill(w->win, w->x, y, w->w, ROW, t->current_line);
        if (line_numbers && i == ls)
        {
            char num[16];
            snprintf(num, sizeof(num), "%d", line + 1);
            vui_text_as(w->win, VUI_MONO, x0 - GUTTER_PAD - px((int)strlen(num)), y + 2, num, 16, line == cur_line ? t->text_secondary : t->text_faint);
        }
        if (hi > lo && hi > i && lo <= end) // the selected part of this line
        {
            size_t a = lo > i ? lo : i, b = hi < end ? hi : end;
            int from = text_w(d->buf + i, a - i) - px(d->left), to = text_w(d->buf + i, b - i) - px(d->left) + (hi > end && !more ? 4 : 0);
            from = from < 0 ? 0 : from;
            to = to > area_w->w - gx ? area_w->w - gx : to;
            if (to > from)
                vui_fill(w->win, x0 + from, y, to - from, ROW, selected);
        }
        int col = 0, c;
        size_t k = 0;
        while (k < n && col < d->left)
            k += char_at(d->buf + i + k, n - k, col, &c), col += c;
        while (k < n && col <= d->left + view) // a run of one colour, up to a tab or a wide character
        {
            size_t j = k;
            int at = col;
            while (j < n && cl[j] == cl[k] && d->buf[i + j] != '\t' && col <= d->left + view)
            {
                int len = char_at(d->buf + i + j, n - j, col, &c);
                if (c > 1 && j > k)
                    break;
                j += len;
                col += c;
                if (c > 1)
                    break;
            }
            if (j > k)
                vui_text_as(w->win, VUI_MONO, x0 + px(at - d->left), y + 2, d->buf + i + k, (int)(j - k), colours[cl[k]]);
            else
                k++, col += TAB - col % TAB;
            k = j > k ? j : k;
        }
        if (caret_on && d->cur >= i && d->cur < end + !more && vui_has_focus(w))
        {
            int x = x0 + text_w(d->buf + i, d->cur - i) - px(d->left);
            if (x >= x0)
                vui_fill(w->win, x < w->x + w->w - 2 ? x : w->x + w->w - 2, y + 1, 2, ROW - 2, t->text_strong);
        }
        i = end + !more;
        if (!more && i <= d->len) // the next line
        {
            ls = i;
            line++;
            colour_line(d->lang, d->buf + ls, line_end(d, ls) - ls, &in_comment, cls);
        }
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

enum { CMD_NEW, CMD_OPEN, CMD_SAVE, CMD_CLOSE_TAB, CMD_NONE, CMD_UNDO, CMD_REDO, CMD_CUT, CMD_COPY, CMD_PASTE,
       CMD_ALL, CMD_FIND, CMD_GOTO, CMD_SAVE_AS, CMD_NUMBERS, CMD_PRINT, CMD_REPLACE, CMD_WRAP };
static void show_bar(int mode);
static void command(int item);

static bool shortcut_key(const struct vui_event *e) // the menus'
{
    static const char keys[] = "nosw zyxcvafg"; // CMD_NEW and on
    const char *k = (e->mods & VUI_CTRL) && e->ch > ' ' && e->ch < 128 ? strchr(keys, e->ch | 0x20) : NULL;
    if ((e->mods & VUI_CTRL) && (e->ch | 0x20) == 'h')
        return command(CMD_REPLACE), true;
    if (k == NULL)
        return false;
    bool shift = e->mods & VUI_SHIFT;
    command(shift && *k == 'z' ? CMD_REDO : shift && *k == 's' ? CMD_SAVE_AS : (int)(k - keys));
    return true;
}

static void on_key(vui_window *w, const struct vui_event *e, void *ctx) // what the find bar didn't use
{
    (void)w, (void)ctx;
    if (!shortcut_key(e) && e->key == VUI_KEY_ESC)
        show_bar(0);
}

static bool third_press(const struct vui_event *e) // soon after a double click, at the same place
{
    static long long word_ms = -1; // of the double click
    static int x, y;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long now = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
    bool third = e->clicks == 1 && word_ms >= 0 && now - word_ms < vel_setting_int("double-click", 400) && abs(e->x - x) <= 4 && abs(e->y - y) <= 4;
    word_ms = e->clicks == 2 ? now : -1;
    x = e->x, y = e->y;
    return third;
}

static int area_event_input(vui_widget *w, const struct vui_event *e)
{
    struct doc *d = D;
    if (e->type == VUI_SCROLL)
    {
        fit_rows();
        size_t was = d->top;
        d->top = step_rows(d, was, -e->delta * 3);
        int moved = 0; // rows: fewer than asked for at an end of the text
        for (size_t s = was < d->top ? was : d->top, end = was < d->top ? d->top : was; s < end && moved < 3 * abs(e->delta); moved++)
            s = step_rows(d, s, 1);
        vui_glide(w, w->x, w->y + PAD, w->w, w->h - PAD, (d->top > was ? moved : -moved) * ROW);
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
        fit_rows();
        size_t s = step_rows(d, d->top, (e->y - w->y - PAD) / ROW);
        d->cur = at_x(d, s, e->x - w->x - gutter() + px(d->left));
        if (e->type == VUI_POINTER_DOWN && third_press(e)) // the line; the cursor at its start, which is in view
        {
            d->anchor = line_end(d, d->cur);
            d->anchor += d->anchor < d->len;
            d->cur = line_start(d, d->cur);
            dragging = false;
            extend = true;
        }
        else if (e->type == VUI_POINTER_DOWN && e->clicks == 2) // the word there
        {
            word_around(d->buf, d->len, d->cur, &d->anchor, &d->cur);
            dragging = false;
            extend = true;
        }
        if (!extend)
            d->anchor = d->cur;
        d->last_op = 0;
        show_cursor();
        return 1;
    }
    if (e->type != VUI_KEY)
        return 0;
    bool by_word = e->mods & VUI_CTRL; // with the arrows, Backspace and Delete; Home and End: the text's
    if (by_word && shortcut_key(e))
        return 1;
    bool shift = e->mods & VUI_SHIFT, moved = true;
    fit_rows();
    switch (e->key)
    {
    case VUI_KEY_LEFT:
        if (by_word)
            d->cur = word_left(d->buf, d->cur);
        else
            while (d->cur > 0 && cont(d->buf[--d->cur]))
                ;
        break;
    case VUI_KEY_RIGHT:
        if (by_word)
            d->cur = word_right(d->buf, d->len, d->cur);
        else if (d->cur < d->len)
            while (++d->cur < d->len && cont(d->buf[d->cur]))
                ;
        break;
    case VUI_KEY_HOME: d->cur = by_word ? 0 : row_start(d, d->cur); break;
    case VUI_KEY_END: d->cur = by_word ? d->len : row_last(d, row_start(d, d->cur)); break;
    case VUI_KEY_UP:
    case VUI_KEY_DOWN:
    case PAGE_UP:
    case PAGE_DOWN:
    {
        size_t s = row_start(d, d->cur);
        int page = rows() > 2 ? rows() - 1 : 1;
        size_t t = step_rows(d, s, e->key == VUI_KEY_UP ? -1 : e->key == VUI_KEY_DOWN ? 1 : e->key == PAGE_UP ? -page : page);
        if (t != s)
            d->cur = at_x(d, t, x_of(d, d->cur));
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
            size_t from = by_word ? word_left(d->buf, d->cur) : d->cur;
            while (!by_word && from > 0 && cont(d->buf[--from]))
                ;
            erase(d, from, d->cur);
        }
        break;
    case VUI_KEY_DELETE:
        if (d->cur < d->len || d->anchor != d->cur)
        {
            size_t to = by_word ? word_right(d->buf, d->len, d->cur) : d->cur < d->len ? d->cur + 1 : d->cur;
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
        if (e->ch < 32 || (e->mods & (VUI_ALT | VUI_CTRL)))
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

// ---- the status bar: the position on the left (a click: go to line), and four items on the right that open menus ----

static int seg_x[5], seg_w[5]; // where status_draw put them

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
    for (int s = 0, x = w->x + w->w - 12; s < 5; s++) // the right ones from the right
    {
        char text[48];
        int k = s == 4 ? 0 : 4 - s;
        status_text(k, text, sizeof(text));
        seg_w[k] = vui_text_width_as(VUI_SMALL, text, sizeof(text));
        seg_x[k] = k ? x - seg_w[k] : w->x + 12;
        x = seg_x[k] - 16;
        vui_text_as(w->win, VUI_SMALL, seg_x[k], w->y + (w->h - VUI_FONT_H) / 2 + 1, text, sizeof(text), t->text_muted);
    }
}

static void on_status_pick(int id, void *seg)
{
    static const int indents[] = { 2, 4, 8, 0 };
    if ((long)seg == 1)
        D->indent = indents[id];
    else if ((long)seg == 3 && D->crlf != id)
        D->crlf = id, D->unsaved = true;
    else if ((long)seg == 4)
        D->lang = id;
    refresh();
}

static int status_event(vui_widget *w, const struct vui_event *e)
{
    if (e->type != VUI_POINTER_DOWN || e->button != 0)
        return 0;
    long s = 0;
    while (s < 5 && (e->x < seg_x[s] - 8 || e->x >= seg_x[s] + seg_w[s] + 8))
        s++;
    if (s == 0)
        show_bar(2);
    if (s == 0 || s == 5)
        return 1;
    struct vui_menu_item items[4] = { 0 };
    char spaces[3][32];
    int n = 0;
#define ITEM(label, on) (items[n] = (struct vui_menu_item){ .text = label, .id = n, .flags = on ? VUI_MENU_CHECKED : 0 }, n++)
    if (s == 1)
    {
        for (int i = 0; i < 3; i++)
        {
            snprintf(spaces[i], sizeof(spaces[i]), _("Spaces: %d"), 2 << i);
            ITEM(spaces[i], D->indent == 2 << i);
        }
        ITEM(_("Tabs"), D->indent == 0);
    }
    else if (s == 2)
        ITEM("UTF-8", true);
    else if (s == 3)
    {
        ITEM("LF", !D->crlf);
        ITEM("CRLF", D->crlf);
    }
    else
        for (int i = 0; i < NLANGS; i++)
            ITEM(_(lang_names[i]), D->lang == i);
#undef ITEM
    vui_menu_open(w->win, seg_x[s], w->y - 4, seg_w[s], 0, 'a', items, n, on_status_pick, (void *)s);
    return 1;
}

static const struct vui_ops status_ops = { status_measure, NULL, status_draw, status_event, NULL };

// ---- the find, replace and go-to-line bar ----

static void on_replace(vui_widget *w, void *all)
{
    (void)w;
    const char *text = vui_textbox_text(find_box), *with = vui_textbox_text(replace_box);
    if (all)
    {
        char said[48];
        int n = replace_all(D, text, with);
        snprintf(said, sizeof(said), _("Replaced: %d"), n);
        vui_message_box(_("Find and replace"), said);
    }
    else
    {
        if (text[0] && selected_is(D, text)) // the match found last; else only look for one
        {
            if (with[0])
                insert(D, with, strlen(with), OP_OTHER);
            else
                erase_selection(D);
        }
        if (!find_next(D, text))
            vui_message_box(_("Find and replace"), _("Not found."));
    }
    refresh();
    show_cursor();
}

static void on_replace_enter(vui_widget *w, void *ctx) { (void)ctx; on_replace(w, NULL); }

static void on_bar_enter(vui_widget *w, void *ctx)
{
    (void)ctx;
    const char *text = vui_textbox_text(w);
    if (bar_mode != 2)
    {
        if (!find_next(D, text))
            vui_message_box(_("Find"), _("Not found."));
    }
    else
    {
        int line = atoi(text);
        if (line > 0)
            go_to(D, line, 1);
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
    char *chosen = mode == 1 || mode == 3 ? selection(D) : NULL; // what is selected is looked for
    bar_mode = mode;
    find_box = replace_box = NULL;
    if (mode)
    {
        vui_widget *row = vui_hbox(bars);
        vui_label(row, mode != 2 ? _("Find:") : _("Go to line:"));
        find_box = vui_textbox(row, mode == 1 ? 24 : mode == 3 ? 16 : 6);
        if (chosen && strlen(chosen) < 200 && !strchr(chosen, '\n'))
            vui_textbox_set_text(find_box, chosen);
        vui_textbox_on_enter(find_box, on_bar_enter, NULL);
        if (mode == 3)
        {
            vui_label(row, _("Replace with:"));
            replace_box = vui_textbox(row, 16);
            vui_textbox_on_enter(replace_box, on_replace_enter, NULL);
            vui_button(row, _("Replace"), on_replace, NULL);
            vui_button(row, _("All"), on_replace, "");
        }
        vui_button(row, _("Done"), on_bar_close, NULL);
        vui_focus(find_box);
    }
    else
        vui_focus(area_w);
    free(chosen);
    vui_changed(bars);
}

// ---- menus ----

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
    int job = pdf ? ipp_print(uri, doc_name(d), pdf, n) : -1;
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
    case CMD_REPLACE: show_bar(3); break;
    case CMD_NUMBERS: line_numbers = !line_numbers; break;
    case CMD_WRAP: wrapping = !wrapping; break;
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
    static const int map[] = { CMD_UNDO, CMD_REDO, CMD_CUT, CMD_COPY, CMD_PASTE, CMD_ALL, CMD_FIND, CMD_REPLACE, CMD_GOTO };
    command(map[item]);
}

static void on_view(int item, void *ctx)
{
    (void)ctx;
    command(item == 0 ? CMD_NUMBERS : CMD_WRAP);
}

// a file dragged here from the file manager opens in a tab (M32b)
static void on_drop(vui_window *w, int x, int y, void *ctx)
{
    (void)w, (void)x, (void)y, (void)ctx;
    char *path = vui_drop_payload();
    if (path[0] == '/') // not an app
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
    ECHECK(cls[0] == CL_TYPE && cls[17] == CL_KEYWORD && cls[32] == CL_STRING && cls[39] == CL_NUMBER && cls[strlen(line) - 1] == CL_COMMENT
           && cls[4] == CL_TEXT);
    colour_line(LANG_C, "#include <a.h>", 14, &in_comment, cls);
    ECHECK(cls[0] == CL_KEYWORD && cls[7] == CL_KEYWORD && cls[9] == CL_TEXT);
    ECHECK(cols_of("\ta\tb", 4) == 2 * TAB + 1 && cols_of("a日č", 6) == 4); // tab stops, a wide character
    line = "@main struct A { let s = \"it's\" /* a */ }";
    colour_line(LANG_SWIFT, line, strlen(line), &in_comment, cls);
    ECHECK(lang_of("a/main.swift", "") == LANG_SWIFT && cls[0] == CL_KEYWORD && cls[6] == CL_TYPE && cls[13] == CL_TEXT && cls[17] == CL_TYPE && cls[28] == CL_STRING
           && cls[34] == CL_COMMENT && cls[strlen(line) - 1] == CL_TEXT && !in_comment);
    int at_line = 0, at_column = 0;
    char place[] = "/tmp/no:1/a.swift:12:5", place2[] = "a.c:7", place3[] = "a.c";
    place_of(place, &at_line, &at_column);
    ECHECK(strcmp(place, "/tmp/no:1/a.swift") == 0 && at_line == 12 && at_column == 5);
    place_of(place2, &at_line, &at_column);
    ECHECK(strcmp(place2, "a.c") == 0 && at_line == 7 && at_column == 1);
    place_of(place3, &at_line, &at_column);
    ECHECK(strcmp(place3, "a.c") == 0 && at_line == 7);
    go_to(d, 2, 3);
    ECHECK(d->cur == start_of_line(d, 1) + 2);
    go_to(d, 1, 9999);
    ECHECK(d->cur == line_end(d, 0));
    go_to(d, 1, 1);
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
    const struct vui_event undo_key = { .type = VUI_KEY, .ch = 'z', .mods = VUI_CTRL }, redo_key = { .type = VUI_KEY, .ch = 'Z', .mods = VUI_CTRL | VUI_SHIFT };
    ECHECK(shortcut_key(&undo_key) && memcmp(d->buf, "ab", 2) != 0 && shortcut_key(&redo_key) && memcmp(d->buf, "ab", 2) == 0);
    size_t second = start_of_line(d, 0);
    ECHECK(at_x(d, second, px(1) - 1) == second + 1 && at_x(d, second, 1) == second); // the nearer side of a character
    // rows: from the last space that fits, a long word anywhere, spaces hang over, a newline ends one
    command(CMD_NEW);
    d = D;
    static const char text[] = "one two three\nabcdefghijklm   x\n";
    insert(d, text, sizeof(text) - 1, OP_OTHER);
    room = 8;
    ECHECK(row_end(d, 0) == 8 && row_end(d, 8) == 13 && row_end(d, 14) == 22 && row_end(d, 22) == 30 && row_end(d, 30) == 31);
    ECHECK(row_start(d, 7) == 0 && row_start(d, 8) == 8 && row_start(d, 13) == 8 && row_start(d, d->len) == d->len);
    ECHECK(step_rows(d, 0, 2) == 14 && step_rows(d, 0, 99) == d->len && step_rows(d, d->len, -99) == 0 && step_rows(d, 14, -1) == 8);
    ECHECK(row_last(d, 0) == 7 && row_last(d, 8) == 13 && at_x(d, 0, 9999) == 7);
    // a word at a time, and replacing
    ECHECK(word_left(d->buf, 6) == 4 && word_right(d->buf, d->len, 3) == 7);
    size_t from, to;
    word_around(d->buf, d->len, 5, &from, &to);
    ECHECK(from == 4 && to == 7);
    ECHECK(replace_all(d, "e", "EE") == 4 && strncmp(d->buf, "onEE two thrEEEE\nabcdEEf", 23) == 0 && d->cur == d->len);
    undo(d);
    ECHECK(d->len == sizeof(text) - 1 && memcmp(d->buf, text, d->len) == 0 && replace_all(d, "none", "") == 0);
    d->cur = d->anchor = 0;
    command(CMD_REPLACE);
    vui_textbox_set_text(find_box, "two");
    vui_textbox_set_text(replace_box, "2");
    on_replace(NULL, NULL); // finds it
    ECHECK(selected_is(d, "two"));
    on_bar_enter(find_box, NULL); // once more around: the same one
    ECHECK(selected_is(d, "two"));
    vui_textbox_set_text(replace_box, "");
    // without wrapping a line is one row, and the window follows the cursor sideways
    show_bar(0);
    command(CMD_NEW);
    d = D;
    for (int i = 0; i < 500; i++)
        insert(d, "word ", 5, OP_OTHER);
    insert(d, "\nlast", 5, OP_OTHER);
    command(CMD_WRAP);
    vui_update(win);
    ECHECK(row_end(d, 0) == 2500 && step_rows(d, 0, 1) == 2501 && d->left == 0);
    d->cur = d->anchor = 1200;
    show_cursor();
    vui_update(win);
    ECHECK(d->left > 0 && d->left <= 1200 && d->left + view >= 1200);
    // a press at a place, the second and the third in it: the cursor, the word, the line
    struct vui_event press = { .type = VUI_POINTER_DOWN, .x = area_w->x + gutter() + px(1202 - d->left), .y = area_w->y + PAD + 3, .clicks = 1 };
    area_event(area_w, &press);
    ECHECK(d->cur == 1202 && d->anchor == 1202);
    press.clicks = 2;
    area_event(area_w, &press);
    ECHECK(d->anchor == 1200 && d->cur == 1204);
    press.clicks = 1;
    area_event(area_w, &press);
    ECHECK(d->cur == 0 && d->anchor == 2501 && d->left == 0);
    press.y += ROW, press.x = area_w->x + gutter() + 1; // elsewhere: the first press again
    area_event(area_w, &press);
    ECHECK(d->cur == 2501 && d->anchor == 2501);
    d->left = 7;
    command(CMD_WRAP);
    ECHECK(d->left == 0 && row_end(d, 0) < 2500);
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
    static const char *const file_items[] = { N_("New") "\tCtrl N", N_("Open…") "\tCtrl O", "-" N_("Save") "\tCtrl S",
                                              N_("Save As…") "\tCtrl Shift S", "-" N_("Print…"), "-" N_("Close tab") "\tCtrl W" };
    static const char *const edit_items[] = { N_("Undo") "\tCtrl Z", N_("Redo") "\tCtrl Shift Z", "-" N_("Cut") "\tCtrl X", N_("Copy") "\tCtrl C",
                                              N_("Paste") "\tCtrl V", N_("Select all") "\tCtrl A", "-" N_("Find…") "\tCtrl F", N_("Find and replace…") "\tCtrl H", N_("Go to line…") "\tCtrl G" };
    static const char *const view_items[] = { N_("Line numbers"), N_("Wrap long lines") };
    vui_menubar_add(bar, N_("File"), file_items, 6, on_file, NULL);
    vui_menubar_add(bar, N_("Edit"), edit_items, 9, on_edit, NULL);
    vui_menubar_add(bar, N_("View"), view_items, 2, on_view, NULL);
    tabs_w = calloc(1, sizeof(vui_widget));
    vui_widget_init(tabs_w, root, &tabs_ops);
    bars = vui_vbox(root);
    vui_box_set(bars, 0, 0);
    area_w = calloc(1, sizeof(vui_widget));
    vui_widget_init(area_w, root, &area_ops);
    vui_name(area_w, _("Text"));
    area_w->flags |= VUI_FOCUSABLE | VUI_EXPAND | VUI_WANTS_TAB;
    area_w->cursor = 1;
    status_w = calloc(1, sizeof(vui_widget));
    vui_widget_init(status_w, root, &status_ops);
    for (int i = 1 + test; i < argc; i++)
    {
        int line = 0, column = 0;
        place_of(argv[i], &line, &column);
        struct doc *d = new_doc(argv[i]);
        if (d && load(d, argv[i]) < 0) // a new file: saved under that name
            d->lang = lang_of(argv[i], "");
        if (d && line > 0)
            go_to(d, line, column);
    }
    if (ndocs == 0)
        new_doc(NULL);
    current = 0;
    if (test)
        return selftest();
    vui_on_drop(win, on_drop, NULL);
    vui_on_close(win, on_close, NULL);
    vui_on_key(win, on_key, NULL);
    vui_focus(area_w);
    restart_blink();
    refresh();
    vui_update(win); // the size of the text area, for the line to show
    show_cursor();
    return vui_run(win);
}
