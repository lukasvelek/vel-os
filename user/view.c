#define _GNU_SOURCE // memmem
// Image viewer (M28f): view FILE shows a PNG, JPEG, BMP or GIF, scaled down to fit the window; Ctrl+C copies it,
// Ctrl+P prints it (M43: view --print PRINTER FILE does that without a window).
// Neither is read in this program (M38a): /bin/thumb decodes a picture in its sandbox (vui_thumbnail).
// PDF, XPS, EPUB and CBZ files (M35d) are drawn page by page by the mupdf port's mutool under a system call filter; left and right turn the page.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>
#include <velos/vui.h>
#include "raw_syscall.h"
#include "ipp.h"
#include "pdf.h"

static uint32_t *shown; // the scaled pixels on the canvas
static int shown_w, shown_h;
static uint32_t *img; // the picture as read, what printing sends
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
static vui_widget *page_label, *page_canvas;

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
    if ((e->mods & VUI_CTRL) && e->ch == 'c' && shown) // copy the image (M32b)
        vui_clipboard_set_image(shown, shown_w, shown_h);
    else if ((e->mods & VUI_CTRL) && e->ch == 'p' && (img || doc))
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
    vui_widget *root = vui_root(win);
    vui_on_key(win, on_close_key, NULL);
    if (rgb == NULL)
    {
        vui_label(root, _("This document can't be read."));
        return vui_run(win);
    }
    vui_widget *bar = vui_hbox(root);
    vui_button(bar, _("Back"), turn, (void *)(intptr_t)-1);
    vui_button(bar, _("Next"), turn, (void *)(intptr_t)1);
    page_label = vui_label(bar, "");
    vui_expand(page_label);
    page_canvas = vui_canvas(vui_scroll(root, 560), PAGE_W, h, NULL, NULL);
    show_page(1);
    return vui_run(win);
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
    int w = 0, h = 0;
    int print = argc == 4 && strcmp(argv[1], "--print") == 0;
    const char *file = print ? argv[3] : argv[1];
    img_name = file && strrchr(file, '/') ? strrchr(file, '/') + 1 : file;
    if (argc > 1 && is_document(file))
    {
        doc = file;
        if (!print)
            return document_window();
    }
    img = argc > 1 && !doc ? vui_thumbnail(file, 0, &w, &h) : NULL;
    img_w = w, img_h = h;
    if (print)
    {
        int job = doc ? print_document(argv[2]) : img ? print_image(argv[2]) : -1;
        if (job >= 0)
            printf("view: printed job %d\n", job);
        return job < 0;
    }
    vui_window *win = vui_window_new(argc > 1 ? argv[1] : "view", 0, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    if (img == NULL)
    {
        vui_label(root, argc > 1 ? _("Not an image this viewer can read.") : "view FILE");
        vui_on_key(win, on_close_key, NULL);
        return vui_run(win);
    }
    // shortcut: nearest-neighbour scaling to at most 640x480, no zoom or pan
    int cw = w, ch = h;
    while (cw > 640 || ch > 480)
        cw = cw * 7 / 8 + 1, ch = ch * 7 / 8 + 1;
    vui_widget *canvas = vui_canvas(root, cw, ch, NULL, NULL);
    int pw, ph;
    uint32_t *px = vui_canvas_pixels(canvas, &pw, &ph);
    for (int y = 0; y < ph; y++)
        for (int x = 0; x < pw; x++)
            px[y * pw + x] = img[(size_t)((long)y * h / ph) * w + (size_t)((long)x * w / pw)] & 0xFFFFFF; // (alpha is ignored)
    shown = px, shown_w = pw, shown_h = ph;
    vui_on_key(win, on_close_key, NULL);
    return vui_run(win);
}
