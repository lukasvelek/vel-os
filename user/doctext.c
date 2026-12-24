// doctext FILE (M53d): the words of a document, in lower case, each once, on stdout, separated by spaces; for indexd. Knows plain text,
// HTML and other markup, RTF, and the zipped XML of OpenDocument, Word, Excel, PowerPoint and EPUB. 1: nothing to read in it.
// A document can come from anybody, so it is read under a system call filter, as thumb does with images: the file is in memory
// first, then all that is left is writing to stdout and getting memory.
// shortcut: no PDF (its text needs a PDF library), the first 256 KiB of different words, and files of up to 16 MiB
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "raw_syscall.h"
#include "fold.h"
#include "stb_image.h"

#define MAX_FILE  (16L << 20)
#define MAX_WORDS (256 << 10)
#define SEEN      (1 << 17)

#define ALLOW(f, n) ((f).allow[(n) / 64] |= 1ull << ((n) % 64))

static char words[MAX_WORDS + 1024];
static size_t nwords;
static uint32_t seen[SEEN]; // hashes of the words there

static bool letter(uint32_t c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 0xC0 && c != 0xD7 && c != 0xF7 && !(c >= 0x2000 && c < 0x2C00) && !(c >= 0x3000 && c < 0x3040)
                                                                && !(c >= 0xFF00 && c < 0xFF10));
}

static void add_words(const unsigned char *p, size_t len, bool markup)
{
    const unsigned char *end = p + len;
    char word[256];
    size_t n = 0;
    for (uint32_t c = 1; c != 0 && nwords < MAX_WORDS;)
    {
        c = fold_next(&p, end);
        if (markup && c == '<')
        {
            // a tag parts words, but not the ones inside a word: <b>, <span>, Word's <w:r>
            static const char *const parts[] = { "/p", "/w:p", "/text:p", "/text:h", "/h", "/td", "/li", "/div", "/title", "/a:p", "/si", "br", "w:tab", "w:br", "text:tab", "text:s" };
            bool part = false;
            for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
            {
                size_t l = strlen(parts[i]);
                part |= (size_t)(end - p) > l && memcmp(p, parts[i], l) == 0 && (p[l] == '>' || p[l] == ' ' || p[l] == '/' || (p[l] >= '1' && p[l] <= '6'));
            }
            while (p < end && *p != '>')
                p++;
            p += p < end;
            if (!part)
                continue;
            c = ' ';
        }
        if (markup && c == '&') // &amp; and the rest part words; a character by its number is itself
        {
            const unsigned char *semi = memchr(p, ';', (size_t)(end - p) < 10 ? (size_t)(end - p) : 10);
            c = ' ';
            if (semi != NULL && *p == '#')
            {
                char number[12] = { 0 }, text[8] = { 0 };
                memcpy(number, p + 1, (size_t)(semi - p) - 1);
                uint32_t v = (uint32_t)(number[0] == 'x' ? strtoul(number + 1, NULL, 16) : strtoul(number, NULL, 10));
                const unsigned char *t = (unsigned char *)text;
                if (v > ' ' && v < 0x110000)
                    c = fold_next(&t, t + fold_put(text, v));
            }
            p = semi != NULL ? semi + 1 : p;
        }
        if (letter(c) && n < sizeof(word) - 5)
        {
            n += fold_put(word + n, c);
            continue;
        }
        if (n > 1)
        {
            uint32_t h = 2166136261u;
            for (size_t i = 0; i < n; i++)
                h = (h ^ (unsigned char)word[i]) * 16777619u;
            h |= h == 0;
            uint32_t at = h % SEEN;
            for (int tries = 0; tries < 64 && seen[at] != 0 && seen[at] != h; tries++)
                at = (at + 1) % SEEN;
            if (seen[at] != h)
            {
                seen[at] = h;
                memcpy(words + nwords, word, n);
                nwords += n;
                words[nwords++] = ' ';
            }
        }
        n = letter(c) ? fold_put(word, c) : 0;
    }
}

static uint32_t le(const unsigned char *p, int n)
{
    uint32_t v = 0;
    while (n-- > 0)
        v = v << 8 | p[n];
    return v;
}

static bool ends(const char *s, const char *with)
{
    size_t n = strlen(s), w = strlen(with);
    return n >= w && strcmp(s + n - w, with) == 0;
}

// the text of the files in a zip that hold a document's text
static void zip(const unsigned char *d, size_t len)
{
    size_t e = len - 22;
    while (e > 0 && len - e < 66000 && le(d + e, 4) != 0x06054B50) // the end record
        e--;
    if (le(d + e, 4) != 0x06054B50)
        return;
    size_t at = le(d + e + 16, 4);
    for (int i = 0, count = (int)le(d + e + 10, 2); i < count && at + 46 <= len && le(d + at, 4) == 0x02014B50; i++)
    {
        size_t packed = le(d + at + 20, 4), size = le(d + at + 24, 4), nlen = le(d + at + 28, 2), head = le(d + at + 42, 4);
        uint32_t method = le(d + at + 10, 2);
        char name[256];
        if (at + 46 + nlen > len)
            return;
        snprintf(name, sizeof(name), "%.*s", (int)(nlen < 255 ? nlen : 255), (const char *)d + at + 46);
        at += 46 + nlen + le(d + at + 30, 2) + le(d + at + 32, 2);
        bool text = strcmp(name, "content.xml") == 0 || strcmp(name, "word/document.xml") == 0 || strcmp(name, "word/footnotes.xml") == 0
                    || strcmp(name, "xl/sharedStrings.xml") == 0 || (strncmp(name, "ppt/slides/slide", 16) == 0 && ends(name, ".xml")) || ends(name, ".xhtml") || ends(name, ".html");
        if (!text || head + 30 > len || size > (size_t)MAX_FILE * 4)
            continue;
        size_t data = head + 30 + le(d + head + 26, 2) + le(d + head + 28, 2);
        if (data > len || packed > len - data)
            continue;
        if (method == 0)
            add_words(d + data, packed, true);
        else if (method == 8)
        {
            char *out = malloc(size + 1);
            int n = out == NULL ? -1 : stbi_zlib_decode_noheader_buffer(out, (int)size, (const char *)d + data, (int)packed);
            if (n > 0)
                add_words((unsigned char *)out, (size_t)n, true);
            free(out);
        }
    }
}

// RTF: its commands (\b, \par) and groups' marks taken out, \'xx (Windows-1252, Latin 1 but for a few) put in
static size_t rtf(unsigned char *d, size_t len, unsigned char *out)
{
    size_t n = 0;
    for (size_t i = 0; i < len; i++)
    {
        if (d[i] == '{' || d[i] == '}' || d[i] == '\r' || d[i] == '\n')
            continue;
        if (d[i] != '\\' || i + 1 >= len)
        {
            out[n++] = d[i];
            continue;
        }
        i++;
        if (d[i] == '\'' && i + 2 < len)
        {
            char hex[3] = { (char)d[i + 1], (char)d[i + 2], 0 };
            n += fold_put((char *)out + n, (uint32_t)strtoul(hex, NULL, 16));
            i += 2;
        }
        else if ((d[i] | 32) >= 'a' && (d[i] | 32) <= 'z')
        {
            size_t s = i;
            while (i < len && (d[i] | 32) >= 'a' && (d[i] | 32) <= 'z')
                i++;
            if (i - s == 1 && d[s] == 'u') // \u261?: a character by its number, and one in its place
                n += fold_put((char *)out + n, (uint32_t)(strtol((char *)d + i, NULL, 10) & 0xFFFF)), s = 0;
            else if ((i - s == 3 && memcmp(d + s, "par", 3) == 0) || (i - s == 3 && memcmp(d + s, "tab", 3) == 0) || (i - s == 4 && memcmp(d + s, "line", 4) == 0) || (i - s == 4 && memcmp(d + s, "cell", 4) == 0))
                out[n++] = ' ';
            while (i < len && (d[i] == '-' || (d[i] >= '0' && d[i] <= '9')))
                i++;
            if (i < len && d[i] != ' ' && s != 0)
                i--;
        }
    }
    return n;
}

int main(int argc, char **argv)
{
    struct stat st;
    int fd = argc == 2 ? open(argv[1], O_RDONLY | O_NONBLOCK) : -1;
    if (argc != 2)
        fprintf(stderr, "usage: doctext FILE\n");
    if (fd < 0 || fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size > MAX_FILE || st.st_size == 0)
        return 1;
    size_t len = 0, cap = (size_t)st.st_size;
    unsigned char *d = calloc(1, cap + 32); // the zeros after it end every number and signature read
    for (ssize_t n; d != NULL && len < cap && (n = read(fd, d + len, cap - len)) > 0;)
        len += (size_t)n;
    struct sys_filter f = { .action = SYS_FILTER_KILL };
    ALLOW(f, SYS_WRITE), ALLOW(f, SYS_MMAP), ALLOW(f, SYS_MUNMAP), ALLOW(f, SYS_MPROTECT), ALLOW(f, SYS_BRK);
    if (d == NULL || RAW0(SYS_NO_NEW_PRIVS) < 0 || RAW1(SYS_FILTER, &f) < 0)
        return 1;
    size_t look = len < 4096 ? len : 4096;
    if (len > 22 && memcmp(d, "PK\3\4", 4) == 0)
        zip(d, len);
    else if (len > 6 && memcmp(d, "{\\rtf", 5) == 0)
    {
        unsigned char *out = malloc(len * 2 + 8);
        if (out != NULL)
            add_words(out, rtf(d, len, out), false);
    }
    else if (memchr(d, 0, look) == NULL && memcmp(d, "%PDF", 4) != 0)
    {
        const char *dot = strrchr(argv[1], '.');
        add_words(d, len, dot != NULL && (strcmp(dot, ".html") == 0 || strcmp(dot, ".htm") == 0 || strcmp(dot, ".xml") == 0 || strcmp(dot, ".svg") == 0));
    }
    for (size_t done = 0; done < nwords;)
    {
        ssize_t k = write(1, words + done, nwords - done);
        if (k <= 0)
            _exit(1);
        done += (size_t)k;
    }
    _exit(nwords > 0 ? 0 : 1); // not exit(): stdio's flush would make calls the filter refuses
}
