// lp [-d PRINTER] FILE... (M43): prints each file on the printer (an ipp:// URI; ipp.h's default without -d). A PDF
// goes as it is; anything else is taken as text and made into one (pdf.h). Prints "request id is N" for each job.
#include <stdio.h>
#include <string.h>
#include "ipp.h"
#include "pdf.h"

static char *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    char *buf = NULL;
    size_t n = 0, cap = 0, got;
    do
    {
        if (n + 4097 > cap)
        {
            char *p = realloc(buf, cap = cap * 2 + 8192);
            if (p == NULL)
            {
                free(buf);
                fclose(f);
                return NULL;
            }
            buf = p;
        }
        got = fread(buf + n, 1, 4096, f);
        n += got;
    } while (got > 0);
    fclose(f);
    buf[n] = '\0';
    *len = n;
    return buf;
}

int main(int argc, char **argv)
{
    char uri[256] = "";
    int first = 1;
    if (argc > 2 && strcmp(argv[1], "-d") == 0)
    {
        snprintf(uri, sizeof(uri), "%s", argv[2]);
        first = 3;
    }
    if (first >= argc)
    {
        fprintf(stderr, "usage: lp [-d ipp://host[:port]/path] file...\n");
        return 2;
    }
    if (!uri[0] && !ipp_default(uri, sizeof(uri)))
    {
        fprintf(stderr, "lp: no printer: give -d, or set $PRINTER or /etc/printer\n");
        return 1;
    }
    int bad = 0;
    for (int i = first; i < argc; i++)
    {
        size_t len = 0, pdf_len = 0;
        char *data = slurp(argv[i], &len);
        if (data == NULL)
        {
            perror(argv[i]);
            bad = 1;
            continue;
        }
        char *pdf = len >= 5 && memcmp(data, "%PDF-", 5) == 0 ? data : pdf_text(data, &pdf_len);
        if (pdf == data)
            pdf_len = len;
        const char *name = strrchr(argv[i], '/') ? strrchr(argv[i], '/') + 1 : argv[i];
        int job = pdf ? ipp_print(uri, name, pdf, pdf_len) : -1;
        if (job < 0)
            bad = 1;
        else
            printf("request id is %d\n", job);
        if (pdf != data)
            free(pdf);
        free(data);
    }
    return bad;
}
