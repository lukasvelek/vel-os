// A small PDF writer (M43), for printing: text in Courier on A4 pages, or one picture scaled to fit an A4 page.
// The result is malloc'd (*len bytes); NULL if memory ran out. Header-only, like ipp.h.
// shortcut: text is ASCII (anything else prints as '?'), with no fonts beyond the PDF's built-in Courier; pictures
// are stored uncompressed; use MuPDF (M35d) or a real layout engine when documents need more
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct pdf { char *p; size_t n, cap; long offsets[16 + 2 * 512]; int objects; };

static void pdf_raw(struct pdf *d, const void *data, size_t len)
{
    if (d->p == NULL && d->cap)
        return; // ran out before
    if (d->n + len + 1 > d->cap)
    {
        size_t cap = (d->n + len) * 2 + 4096;
        char *p = realloc(d->p, cap);
        if (p == NULL)
        {
            free(d->p);
            d->p = NULL;
            d->cap = 1;
            return;
        }
        d->p = p;
        d->cap = cap;
    }
    memcpy(d->p + d->n, data, len);
    d->n += len;
}

static void pdf_printf(struct pdf *d, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    pdf_raw(d, buf, n < (int)sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

// starts object number n (numbered from 1, in order)
static void pdf_obj(struct pdf *d, int n)
{
    if (n < (int)(sizeof(d->offsets) / sizeof(d->offsets[0])))
        d->offsets[n] = (long)d->n;
    d->objects = n;
    pdf_printf(d, "%d 0 obj\n", n);
}

// the cross-reference table and trailer; object 1 is the catalog. The finished file, or NULL
static char *pdf_finish(struct pdf *d, size_t *len)
{
    long xref = (long)d->n;
    pdf_printf(d, "xref\n0 %d\n0000000000 65535 f \n", d->objects + 1);
    for (int i = 1; i <= d->objects; i++)
        pdf_printf(d, "%010ld 00000 n \n", d->offsets[i]);
    pdf_printf(d, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%ld\n%%%%EOF\n", d->objects + 1, xref);
    *len = d->n;
    return d->p;
}

// objects: 1 catalog, 2 pages, 3 font, then a page and its content for each page
#define PDF_LINES 64
#define PDF_COLUMNS 92
__attribute__((unused)) static char *pdf_text(const char *text, size_t *len)
{
    struct pdf d = { 0 };
    int lines = 0;
    for (const char *p = text, *line = text;; p++) // the lines, long ones wrapped as the pages below wrap them
    {
        if (*p == '\n' || *p == '\0' || p - line == PDF_COLUMNS)
        {
            lines++;
            line = *p == '\n' ? p + 1 : p;
        }
        if (*p == '\0')
            break;
    }
    int pages = (lines + PDF_LINES - 1) / PDF_LINES;
    if (pages > 512)
        pages = 512; // shortcut: at most 512 pages
    pdf_raw(&d, "%PDF-1.4\n", 9);
    pdf_obj(&d, 1);
    pdf_printf(&d, "<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    pdf_obj(&d, 2);
    pdf_printf(&d, "<< /Type /Pages /Count %d /Kids [", pages);
    for (int i = 0; i < pages; i++)
        pdf_printf(&d, " %d 0 R", 4 + 2 * i);
    pdf_printf(&d, " ] >>\nendobj\n");
    pdf_obj(&d, 3);
    pdf_printf(&d, "<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>\nendobj\n");
    const char *p = text;
    for (int page = 0; page < pages; page++)
    {
        pdf_obj(&d, 4 + 2 * page);
        pdf_printf(&d, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Resources << /Font << /F1 3 0 R >> >> "
                   "/Contents %d 0 R >>\nendobj\n", 5 + 2 * page);
        // the content stream, built first: its length goes before it
        struct pdf s = { 0 };
        pdf_printf(&s, "BT /F1 10 Tf 12 TL 36 806 Td\n");
        for (int l = 0; l < PDF_LINES && *p; l++)
        {
            pdf_raw(&s, "(", 1);
            int col = 0;
            for (; *p && *p != '\n' && col < PDF_COLUMNS; p++, col++)
            {
                char c = *p >= ' ' && *p < 127 ? *p : *p == '\t' ? ' ' : '?';
                if (c == '(' || c == ')' || c == '\\')
                    pdf_raw(&s, "\\", 1);
                pdf_raw(&s, &c, 1);
                if ((unsigned char)*p >= 0xC0) // a UTF-8 sequence prints as one '?'
                    while ((p[1] & 0xC0) == 0x80)
                        p++;
            }
            if (*p == '\n')
                p++;
            pdf_printf(&s, ") '\n");
        }
        pdf_printf(&s, "ET\n");
        pdf_obj(&d, 5 + 2 * page);
        pdf_printf(&d, "<< /Length %zu >>\nstream\n", s.n);
        pdf_raw(&d, s.p, s.n);
        pdf_printf(&d, "\nendstream\nendobj\n");
        free(s.p);
    }
    return pdf_finish(&d, len);
}

// pixels: w*h of 0x00RRGGBB (or 0xAARRGGBB: the alpha is dropped), centred and scaled to fit inside the margins
__attribute__((unused)) static char *pdf_image(const uint32_t *pixels, int w, int h, size_t *len)
{
    struct pdf d = { 0 };
    double scale = 523.0 / w < 770.0 / h ? 523.0 / w : 770.0 / h;
    double pw = w * scale, ph = h * scale;
    pdf_raw(&d, "%PDF-1.4\n", 9);
    pdf_obj(&d, 1);
    pdf_printf(&d, "<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    pdf_obj(&d, 2);
    pdf_printf(&d, "<< /Type /Pages /Count 1 /Kids [ 3 0 R ] >>\nendobj\n");
    pdf_obj(&d, 3);
    pdf_printf(&d, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Resources << /XObject << /Im1 5 0 R >> >> "
               "/Contents 4 0 R >>\nendobj\n");
    char content[128];
    int cn = snprintf(content, sizeof(content), "q %.2f 0 0 %.2f %.2f %.2f cm /Im1 Do Q\n", pw, ph, (595 - pw) / 2, (842 - ph) / 2);
    pdf_obj(&d, 4);
    pdf_printf(&d, "<< /Length %d >>\nstream\n%s\nendstream\nendobj\n", cn, content);
    pdf_obj(&d, 5);
    pdf_printf(&d, "<< /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceRGB /BitsPerComponent 8 "
               "/Length %ld >>\nstream\n", w, h, (long)w * h * 3);
    for (long i = 0; i < (long)w * h; i++)
    {
        uint8_t rgb[3] = { (uint8_t)(pixels[i] >> 16), (uint8_t)(pixels[i] >> 8), (uint8_t)pixels[i] };
        pdf_raw(&d, rgb, 3);
    }
    pdf_printf(&d, "\nendstream\nendobj\n");
    return pdf_finish(&d, len);
}
