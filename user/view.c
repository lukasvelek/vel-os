#define _GNU_SOURCE // memmem
// Image viewer (M28f): view FILE shows a PNG, JPEG, BMP or GIF, as big as fits the window. The wheel, + and - zoom, dragging
// moves it, 0 fits it again, 1 is its own size (a double click takes turns); left and right show the folder's other
// pictures. Ctrl+C copies it, Ctrl+P prints it (M43: view --print PRINTER FILE does that without a window).
// Neither is read in this program (M38a): /bin/thumb decodes a picture in its sandbox (vui_thumbnail).
// PDF, XPS, EPUB and CBZ files (M35d) are drawn page by page by the mupdf port's mutool under a system call filter; left and right turn the page.
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>
#include <velos/theme.h>
#include <velos/vui.h>
#include "raw_syscall.h"
#include "ipp.h"
#include "pdf.h"

static uint32_t *img; // the picture as read, what printing and copying send
static int img_w, img_h;
static const char *img_name;

// M43: the picture, whole, as a PDF page (pdf.h) to the printer at uri (ipp.h); the job's id, or -1
static int print_image(const char *uri)
{
    uint32_t *px = malloc((size_t)img_w * img_h * 4);
    if (px == NULL)
        return -1;
    for (long i = 0; i < (long)img_w * img_h; i++)
        px[i] = img[i] & 0xFFFFFF;
    size_t n = 0;
    char *pdf = pdf_image(px, img_w, img_h, &n);
    free(px);
    int job = pdf ? ipp_print(uri, img_name, pdf, n) : -1;
    free(pdf);
    return job;
}

// ---- documents ----

#define PAGE_W 720
static const char *doc; // the document's path, or NULL: a picture
static int page = 1, pages;
static vui_widget *page_label, *page_canvas, *back_button, *next_button;

static int is_document(const char *file)
{
    static const char *const kinds[] = { ".pdf", ".xps", ".epub", ".cbz" };
    const char *dot = strrchr(file, '.');
    for (size_t i = 0; dot && i < sizeof(kinds) / sizeof(kinds[0]); i++)
        if (strcasecmp(dot, kinds[i]) == 0)
            return 1;
    return 0;
}

// a document that takes over mutool finds only this: read files, write what this program reads, get memory
static void only_read(void)
{
    static const uint8_t calls[] = { SYS_READ, SYS_WRITE, SYS_OPEN, SYS_CLOSE, SYS_FSTAT, SYS_STAT, SYS_LSTAT, SYS_SEEK, SYS_PREAD, SYS_READDIR, SYS_ACCESS, SYS_READLINK,
        SYS_GETCWD, SYS_MMAP, SYS_MUNMAP, SYS_MPROTECT, SYS_BRK, SYS_SET_FS_BASE, SYS_FUTEX, SYS_GETTID, SYS_GETPID, SYS_SIGACTION, SYS_SIGPROCMASK, SYS_CLOCK_GET,
        SYS_FCNTL, SYS_GETRANDOM, SYS_EXECVE };
    struct sys_filter f = { .action = SYS_FILTER_EPERM, .rules = SYS_FILTER_OPEN_RDONLY };
    for (size_t i = 0; i < sizeof(calls); i++)
        f.allow[calls[i] / 64] |= 1ull << (calls[i] % 64);
    if (RAW0(SYS_NO_NEW_PRIVS) < 0 || RAW1(SYS_FILTER, &f) < 0)
        _exit(126);
}

// what `mutool ARGS...` writes (*len bytes, malloc'd), or NULL
static char *mutool(char *const argv[], size_t *len)
{
    int p[2];
    if (pipe(p) != 0)
        return NULL;
    pid_t pid = fork();
    if (pid == 0)
    {
        const char *instead = getenv("VIEW_TEST_TOOL"); // make test: a program that tries what mutool must not
        dup2(p[1], 1);
        dup2(open("/dev/null", O_WRONLY), 2); // it warns about files it repairs
        for (int fd = 3; fd < 256; fd++)
            close(fd); // wm's channels among them
        only_read();
        execv(instead ? instead : "/usr/bin/mutool", argv);
        _exit(127);
    }
    int failed = pid < 0;
    close(p[1]);
    char *out = NULL;
    size_t n = 0, cap = 0;
    while (!failed)
    {
        if (n == cap)
        {
            char *more = realloc(out, cap = cap ? cap * 2 : 65536);
            if (more == NULL)
                break;
            out = more;
        }
        ssize_t r = read(p[0], out + n, cap - n);
        if (r <= 0)
            break;
        n += (size_t)r;
    }
    close(p[0]);
    int status = 1;
    if (failed || waitpid(pid, &status, 0) < 0 || status != 0)
    {
        free(out);
        return NULL;
    }
    *len = n;
    return out;
}

static int count_pages(void)
{
    size_t n;
    // a number past the end means the last page, and the text form says which one that is
    char *argv[] = { "mutool", "draw", "-q", "-F", "stext", "-o", "-", (char *)doc, "999999", NULL };
    char *out = mutool(argv, &n);
    int count = 0;
    char *id = out ? memmem(out, n, "id=\"page", 8) : NULL;
    if (id && id + 9 < out + n)
        count = atoi(id + 8); // a quote ends it
    free(out);
    return count;
}

// page `number`, PAGE_W wide (and no higher than h, unless h is 0), as RGB bytes; free *mem
static unsigned char *draw_page(int number, int h, int *pw, int *ph, char **mem)
{
    char no[16], width[16], height[16];
    snprintf(no, sizeof(no), "%d", number), snprintf(width, sizeof(width), "%d", PAGE_W), snprintf(height, sizeof(height), "%d", h);
    char *argv[] = { "mutool", "draw", "-q", "-c", "rgb", "-F", "ppm", "-o", "-", "-w", width, "-h", h ? height : "0", (char *)doc, no, NULL };
    size_t n;
    int at = 0;
    *mem = mutool(argv, &n);
    if (*mem == NULL || n < 16 || sscanf(*mem, "P6 %d %d 255%n", pw, ph, &at) != 2 || at == 0 || *pw <= 0 || *ph <= 0
        || *pw > 4 * PAGE_W || *ph > 40 * PAGE_W || n < (size_t)at + 1 + (size_t)*pw * *ph * 3)
    {
        free(*mem);
        return NULL;
    }
    return (unsigned char *)*mem + at + 1;
}

static int show_page(int number)
{
    int w, h, cw, ch;
    char *mem, text[64];
    uint32_t *px = vui_canvas_pixels(page_canvas, &cw, &ch);
    unsigned char *rgb = number < 1 || number > pages ? NULL : draw_page(number, ch, &w, &h, &mem);
    if (rgb == NULL)
        return 0;
    for (int y = 0; y < ch; y++)
        for (int x = 0; x < cw; x++)
        {
            const unsigned char *p = rgb + 3 * ((size_t)y * w + x);
            px[y * cw + x] = x < w && y < h ? (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2] : 0xD0D0D0;
        }
    free(mem);
    page = number;
    snprintf(text, sizeof(text), _("Page %d of %d"), page, pages);
    vui_label_set_text(page_label, text);
    vui_enable(back_button, page > 1);
    vui_enable(next_button, page < pages);
    vui_canvas_invalidate(page_canvas, 0, 0, cw, ch);
    return 1;
}

static void turn(vui_widget *w, void *ctx)
{
    (void)w;
    show_page(page + (int)(intptr_t)ctx);
}

// a PDF goes to the printer as it is; the job's id, or -1
static int print_document(const char *uri)
{
    FILE *f = fopen(doc, "r");
    char *data = NULL;
    long n = f && fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (n > 0 && fseek(f, 0, SEEK_SET) == 0 && (data = malloc((size_t)n)) != NULL && fread(data, 1, (size_t)n, f) != (size_t)n)
        n = -1;
    if (f)
        fclose(f);
    int job = data && n > 4 && memcmp(data, "%PDF", 4) == 0 ? ipp_print(uri, img_name, data, (size_t)n) : -1;
    free(data);
    return job;
}

static void printed(const char *uri, void *ctx)
{
    (void)ctx;
    char text[80];
    int job = doc ? print_document(uri) : print_image(uri);
    if (job < 0)
        snprintf(text, sizeof(text), _("The printer did not take it."));
    else
        snprintf(text, sizeof(text), _("Sent to the printer (job %d)."), job);
    vui_message_box(_("Print"), text);
}

static void on_close_key(vui_window *win, const struct vui_event *e, void *ctx)
{
    (void)ctx;
    if ((e->mods & VUI_CTRL) && e->ch == 'p' && (img || doc))
        vui_print_dialog(_("Print"), printed, NULL);
    else if (doc && (e->key == VUI_KEY_LEFT || e->key == VUI_KEY_RIGHT))
        show_page(page + (e->key == VUI_KEY_LEFT ? -1 : 1));
    else if (doc && (e->key == VUI_KEY_HOME || e->key == VUI_KEY_END))
        show_page(e->key == VUI_KEY_HOME ? 1 : pages);
    else if (e->key == VUI_KEY_ESC)
        vui_quit(win);
}

static int document_window(void)
{
    int w, h;
    char *mem;
    pages = count_pages();
    unsigned char *rgb = draw_page(1, 0, &w, &h, &mem); // the first page's shape is the canvas's; others are fitted into it
    if (rgb)
        free(mem);
    vui_window *win = vui_window_new(img_name, 0, 0);
    if (win == NULL)
        return 1;
    vui_widget *bar = vui_toolbar(win), *root = vui_root(win);
    vui_on_key(win, on_close_key, NULL);
    if (rgb == NULL)
    {
        vui_label(root, _("This document can't be read."));
        return vui_run(win);
    }
    back_button = vui_tool(bar, _("Back"), "left", turn, (void *)(intptr_t)-1);
    next_button = vui_tool(bar, _("Next"), "right", turn, (void *)(intptr_t)1);
    vui_toolbar_title(bar);
    page_label = vui_label(bar, "");
    page_canvas = vui_canvas(vui_scroll(root, 560), PAGE_W, h, NULL, NULL);
    show_page(1);
    return vui_run(win);
}

// ---- pictures ----

static char path[PATH_MAX]; // the picture's
static vui_window *pic_win;
static vui_widget *pic, *pic_label, *zoom_buttons[4];
static double zoom;         // pixels on the screen for one of the picture's; 0: all of it fits
static double mid_x, mid_y; // the place in the picture that is in the middle of the window
static int grab_x, grab_y, grabbed;
static uint32_t *shown;     // what is drawn, and for which size and palette
static int shown_w, shown_h;
static uint32_t shown_back;
static int at_file, nfiles; // which picture of its folder's this is

static double fitting(void)
{
    double x = (double)pic->w / img_w, y = (double)pic->h / img_h, s = x < y ? x : y;
    return s < 1 ? s : 1;
}

static double scale(void) { return zoom > 0 ? zoom : fitting(); }

static double within(double mid, int size, double room) // the window stays full, or the picture in its middle
{
    return size <= room ? size / 2.0 : mid < room / 2 ? room / 2 : mid > size - room / 2 ? size - room / 2 : mid;
}

// the pixels from..to of the picture that a pixel of the window shows, along one side
static void spans(int (*span)[2], int n, double mid, double s, int size)
{
    for (int i = 0; i < n; i++)
    {
        double from = mid + (i - n / 2.0) / s, to = from + 1 / s;
        span[i][0] = from < 0 ? (from > -0.001 ? 0 : -1) : (int)(from + 0.001);
        span[i][1] = (int)(to + 0.001) > span[i][0] ? (int)(to + 0.001) : span[i][0] + 1;
        if (span[i][0] < 0 || span[i][0] >= size)
            span[i][0] = span[i][1] = 0; // beside the picture
        else if (span[i][1] > size)
            span[i][1] = size;
    }
}

// the picture as the window shows it: smaller, each pixel is the average of what it covers; bigger, pixels are squares
static void render(int w, int h, uint32_t back)
{
    double s = scale();
    mid_x = within(mid_x, img_w, w / s);
    mid_y = within(mid_y, img_h, h / s);
    free(shown);
    int (*xs)[2] = malloc(sizeof(*xs) * (size_t)w), (*ys)[2] = malloc(sizeof(*ys) * (size_t)h);
    shown = malloc((size_t)w * h * 4);
    if (shown && xs && ys)
    {
        spans(xs, w, mid_x, s, img_w);
        spans(ys, h, mid_y, s, img_h);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
                unsigned long r = 0, g = 0, b = 0, n = (unsigned long)(xs[x][1] - xs[x][0]) * (ys[y][1] - ys[y][0]);
                for (int yy = ys[y][0]; n && yy < ys[y][1]; yy++)
                    for (const uint32_t *p = &img[(size_t)yy * img_w + xs[x][0]], *end = p + xs[x][1] - xs[x][0]; p < end; p++)
                        r += *p >> 16 & 255, g += *p >> 8 & 255, b += *p & 255;
                shown[(size_t)y * w + x] = n ? (uint32_t)(r / n) << 16 | (uint32_t)(g / n) << 8 | (uint32_t)(b / n) : back;
            }
        shown_w = w, shown_h = h, shown_back = back;
    }
    else
        free(shown), shown = NULL;
    free(xs), free(ys);
}

static void redraw(void)
{
    char text[96] = "";
    free(shown), shown = NULL;
    if (img)
        snprintf(text, sizeof(text), "%d \u00d7 %d    %d %%    %d / %d", img_w, img_h, (int)(scale() * 100 + 0.5), at_file, nfiles);
    vui_label_set_text(pic_label, text);
    vui_enable(back_button, nfiles > 1);
    vui_enable(next_button, nfiles > 1);
    for (int i = 0; i < 4; i++)
        vui_enable(zoom_buttons[i], img != NULL);
    vui_invalidate(pic);
}

static void zoom_at(double to, int x, int y) // what is under x, y (in the widget) stays there
{
    if (img == NULL)
        return;
    double s = scale(), dx = x - pic->w / 2.0, dy = y - pic->h / 2.0;
    double px = mid_x + dx / s, py = mid_y + dy / s;
    zoom = to <= fitting() ? 0 : to > 16 ? 16 : to;
    mid_x = px - dx / scale();
    mid_y = py - dy / scale();
    mid_x = within(mid_x, img_w, pic->w / scale());
    mid_y = within(mid_y, img_h, pic->h / scale());
    redraw();
}

static void zoom_step(int n) // in or out, at the middle
{
    zoom_at(n > 0 ? scale() * 1.25 : scale() / 1.25, pic->w / 2, pic->h / 2);
}

static int load_picture(void)
{
    free(img);
    img = vui_thumbnail(path, 0, &img_w, &img_h);
    img_name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    for (long i = 0; img && i < (long)img_w * img_h; i++) // what is transparent is on white
    {
        uint32_t p = img[i], a = p >> 24, out = 0;
        for (int k = 0; k < 24; k += 8)
            out |= (((p >> k & 255) * a + 255 * (255 - a) + 127) / 255) << k;
        img[i] = out;
    }
    zoom = 0;
    mid_x = img_w / 2.0, mid_y = img_h / 2.0;
    return img != NULL;
}

static int by_name(const char *a, const char *b)
{
    int c = strcasecmp(a, b);
    return c ? c : strcmp(a, b);
}

// the picture before (-1) or after (1) this one in its folder, by name, round and round; 0: only counts them
static void step(int way)
{
    char dir[PATH_MAX], best[256] = "", edge[256] = "";
    snprintf(dir, sizeof(dir), "%.*s", strrchr(path, '/') ? (int)(strrchr(path, '/') - path) + 1 : 2, strrchr(path, '/') ? path : "./");
    DIR *d = opendir(dir);
    at_file = 1, nfiles = 0;
    for (struct dirent *e; d && (e = readdir(d));)
    {
        if (e->d_name[0] == '.' || is_document(e->d_name) || strcmp(vui_association(e->d_name), "view") != 0)
            continue;
        int c = by_name(e->d_name, img_name);
        nfiles++;
        at_file += c < 0;
        if (c * way > 0 && (best[0] == '\0' || by_name(e->d_name, best) * way < 0))
            snprintf(best, sizeof(best), "%s", e->d_name);
        if (edge[0] == '\0' || by_name(e->d_name, edge) * way < 0)
            snprintf(edge, sizeof(edge), "%s", e->d_name);
    }
    if (d)
        closedir(d);
    const char *to = best[0] ? best : edge;
    if (way == 0 || to[0] == '\0' || strlen(dir) + strlen(to) >= sizeof(path))
        return;
    snprintf(path, sizeof(path), "%s%s", dir, to);
    load_picture();
    step(0);
    vui_window_set_title(pic_win, img_name);
    redraw();
}

static void pic_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = 200; *ph = 120; } // the least; it expands

static void pic_draw(vui_widget *w)
{
    uint32_t back = vui_palette()->content_dark;
    if (img && (shown == NULL || shown_w != w->w || shown_h != w->h || shown_back != back))
        render(w->w, w->h, back);
    if (img && shown)
        vui_blit(w->win, w->x, w->y, shown, shown_w, shown_h);
    else
    {
        const char *text = _("Not an image this viewer can read.");
        vui_fill(w->win, w->x, w->y, w->w, w->h, back);
        vui_text(w->win, w->x + (w->w - vui_text_width(text)) / 2, w->y + w->h / 2 - 8, text, vui_palette()->text);
    }
}

static int pic_event(vui_widget *w, const struct vui_event *e)
{
    if (e->type == VUI_SCROLL)
        zoom_at(e->delta > 0 ? scale() * 1.25 : scale() / 1.25, e->x - w->x, e->y - w->y);
    else if (e->type == VUI_POINTER_DOWN && e->button == 0 && e->clicks == 2) // its own size, or all of it
        zoom_at(zoom > 0 ? 0 : 1, e->x - w->x, e->y - w->y);
    else if (e->type == VUI_POINTER_DOWN && e->button == 0)
        grab_x = e->x, grab_y = e->y, grabbed = 1;
    else if (e->type == VUI_POINTER_UP)
        grabbed = 0;
    else if (e->type == VUI_POINTER_MOVE && grabbed && img)
    {
        mid_x -= (e->x - grab_x) / scale();
        mid_y -= (e->y - grab_y) / scale();
        grab_x = e->x, grab_y = e->y;
        redraw();
    }
    return e->type != VUI_KEY;
}

static void on_button(vui_widget *w, void *what)
{
    (void)w;
    switch ((int)(intptr_t)what)
    {
    case 0: step(-1); break;
    case 1: step(1); break;
    case 2: zoom_step(-1); break;
    case 3: zoom_step(1); break;
    case 4: zoom_at(0, 0, 0); break;
    case 5: zoom_at(1, pic->w / 2, pic->h / 2); break;
    }
}

static void on_pic_key(vui_window *win, const struct vui_event *e, void *ctx)
{
    if ((e->mods & VUI_CTRL) && e->ch == 'c' && img) // copy the image (M32b)
        vui_clipboard_set_image(img, img_w, img_h);
    else if (e->mods & (VUI_CTRL | VUI_ALT))
        on_close_key(win, e, ctx);
    else if (e->key == VUI_KEY_LEFT || e->key == VUI_KEY_BACKSPACE)
        step(-1);
    else if (e->key == VUI_KEY_RIGHT || e->key == VUI_KEY_SPACE)
        step(1);
    else if (e->ch == '+' || e->ch == '=')
        zoom_step(1);
    else if (e->ch == '-')
        zoom_step(-1);
    else if (e->ch == '0')
        zoom_at(0, 0, 0);
    else if (e->ch == '1')
        zoom_at(1, pic->w / 2, pic->h / 2);
    else
        on_close_key(win, e, ctx);
}

static const struct vui_ops pic_ops = { pic_measure, NULL, pic_draw, pic_event, NULL };

static int open_picture(const char *file)
{
    snprintf(path, sizeof(path), "%s", file);
    load_picture();
    int w = img ? img_w : 480, h = img ? img_h : 200; // the window: as big as the picture, within reason
    if (w > 880 || h > 560)
    {
        double s = 880.0 / w < 560.0 / h ? 880.0 / w : 560.0 / h;
        w = (int)(w * s), h = (int)(h * s);
    }
    pic_win = vui_window_new(img_name, (w < 480 ? 480 : w) + 16, (h < 200 ? 200 : h) + 60);
    if (pic_win == NULL)
        return 0;
    vui_widget *root = NULL, *bar = vui_toolbar(pic_win);
    root = vui_root(pic_win);
    vui_box_set(root, 0, 0);
    back_button = vui_tool(bar, _("Back"), "left", on_button, (void *)(intptr_t)0);
    next_button = vui_tool(bar, _("Next"), "right", on_button, (void *)(intptr_t)1);
    vui_toolbar_title(bar);
    pic_label = vui_label(bar, "");
    static const char *const zooms[][2] = { { N_("Zoom out"), "zoom-out" }, { N_("Zoom in"), "zoom-in" }, { N_("Fit"), "fit" }, { N_("Actual size"), "one-to-one" } };
    for (int i = 0; i < 4; i++)
        zoom_buttons[i] = vui_tool(bar, _(zooms[i][0]), zooms[i][1], on_button, (void *)(intptr_t)(i + 2));
    pic = calloc(1, sizeof(*pic));
    vui_widget_init(pic, root, &pic_ops);
    pic->flags |= VUI_EXPAND | VUI_FOCUSABLE;
    vui_name(pic, img_name);
    vui_on_key(pic_win, on_pic_key, NULL);
    vui_focus(pic);
    vui_update(pic_win); // laid out: the scale is known
    step(0);
    redraw();
    return 1;
}

static int picture_window(const char *file)
{
    return open_picture(file) ? vui_run(pic_win) : 1;
}

// FILE is a.png in a folder with b.PNG (the same picture), c.jpg (not a picture) and n.txt
static int selftest(const char *file)
{
    int bad = 0;
#define PCHECK(c) do { if (!(c)) { printf("view-selftest: %s (line %d)\n", #c, __LINE__); bad++; } } while (0)
    PCHECK(open_picture(file) && img && at_file == 1 && nfiles == 3);
    step(1);
    PCHECK(strcmp(img_name, "b.PNG") == 0 && img && at_file == 2);
    step(1);
    PCHECK(strcmp(img_name, "c.jpg") == 0 && img == NULL);
    vui_update(pic_win); // says so
    zoom_step(1);
    step(1);
    PCHECK(strcmp(img_name, "a.png") == 0 && img);
    step(-1);
    step(-1);
    PCHECK(strcmp(img_name, "b.PNG") == 0);

    // a picture of our own: columns of black and white, 4000 x 2000
    free(img);
    img_w = 4000, img_h = 2000;
    img = malloc((size_t)img_w * img_h * 4);
    for (long i = 0; i < (long)img_w * img_h; i++)
        img[i] = i % 2 ? 0xFFFFFF : 0;
    zoom = 0;
    redraw();
    vui_update(pic_win);
    uint32_t mid = shown ? shown[(shown_h / 2) * shown_w + shown_w / 2] : 0;
    PCHECK((mid & 255) > 80 && (mid & 255) < 175); // smaller: grey, not black or white
    zoom_at(1, 100, 50);
    double px = mid_x + (100 - pic->w / 2.0), py = mid_y + (50 - pic->h / 2.0);
    zoom_at(2, 100, 50); // what was under the pointer still is
    PCHECK(zoom == 2 && fabs(mid_x + (100 - pic->w / 2.0) / 2 - px) < 0.01 && fabs(mid_y + (50 - pic->h / 2.0) / 2 - py) < 0.01);
    vui_update(pic_win);
    int c = shown_w / 2;
    PCHECK(shown && shown[c] == shown[c + 1] ? shown[c] != shown[c + 2] : shown[c + 1] == shown[c + 2]); // squares of 2 x 2
    struct vui_event e = { .type = VUI_POINTER_DOWN, .x = 300, .y = 200, .clicks = 1 };
    double was = mid_x;
    pic_event(pic, &e);
    e.type = VUI_POINTER_MOVE, e.x = 260;
    pic_event(pic, &e);
    e.type = VUI_POINTER_UP;
    pic_event(pic, &e);
    PCHECK(fabs(mid_x - was - 20) < 0.01); // dragged 40 pixels at 200 %
    zoom_at(0.001, 0, 0);
    PCHECK(zoom == 0 && fabs(mid_x - 2000) < 0.01);
    printf(bad ? "view-selftest: %d failed\n" : "view-selftest: ok\n", bad);
    return bad != 0;
}

int main(int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "--page") == 0) // make test: draws page N of FILE and says what is on it
    {
        int w, h, dark = 0;
        char *mem;
        doc = argv[2];
        pages = count_pages();
        unsigned char *rgb = atoi(argv[3]) > pages ? NULL : draw_page(atoi(argv[3]), 0, &w, &h, &mem);
        for (long i = 0; rgb && i < (long)w * h; i++)
            dark += rgb[3 * i] < 64;
        printf("view: %d pages, %dx%d, %s\n", pages, rgb ? w : 0, rgb ? h : 0, dark > 100 ? "with text" : "empty");
        return rgb == NULL;
    }
    int print = argc == 4 && strcmp(argv[1], "--print") == 0;
    const char *file = print ? argv[3] : argv[1];
    img_name = file && strrchr(file, '/') ? strrchr(file, '/') + 1 : file;
    if (argc > 1 && is_document(file))
    {
        doc = file;
        if (!print)
            return document_window();
    }
    if (argc == 3 && strcmp(argv[1], "--selftest") == 0) // make test, under wm: FILE is in a folder of its own
        return selftest(argv[2]);
    if (print)
    {
        img = doc ? NULL : vui_thumbnail(file, 0, &img_w, &img_h);
        int job = doc ? print_document(argv[2]) : img ? print_image(argv[2]) : -1;
        if (job >= 0)
            printf("view: printed job %d\n", job);
        return job < 0;
    }
    if (argc < 2)
    {
        fprintf(stderr, "usage: view FILE\n");
        return 2;
    }
    return picture_window(file);
}
