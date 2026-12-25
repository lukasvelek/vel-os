// thumb FILE SIZE (M38a): a thumbnail of an image, at most SIZE pixels on a side (0: all of it), as a binary PPM
// on stdout, or with "rgba" as "RGBA W H\n" and four bytes a pixel, with its transparency. The decoder is where a crafted image would take over a program, so it runs under a
// system call filter: the file is read into memory first, then all that is left is writing to
// stdout and getting memory. A decoder that goes wrong can't open, connect or run anything.
// THUMB_TEST_OPEN=path (for make test) tries to open path after the filter is in, as a taken-over
// decoder would; the kernel kills it with SIGSYS.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <limits.h>
#include <unistd.h>
#include "raw_syscall.h"
#include "stb_image.h"
#include "vui/picture.h"

#define ALLOW(f, n) ((f).allow[(n) / 64] |= 1ull << ((n) % 64))

static int sandbox(void)
{
    struct sys_filter f = { .action = SYS_FILTER_KILL };
    ALLOW(f, SYS_WRITE);
    ALLOW(f, SYS_MMAP);
    ALLOW(f, SYS_MUNMAP);
    ALLOW(f, SYS_MPROTECT);
    ALLOW(f, SYS_BRK);
    if (RAW0(SYS_NO_NEW_PRIVS) < 0 || RAW1(SYS_FILTER, &f) < 0)
        return -1;
    return 0;
}

int main(int argc, char **argv)
{
    int size = argc > 2 ? atoi(argv[2]) : 0, each = argc == 4 && strcmp(argv[3], "rgba") == 0 ? 4 : 3;
    if (argc < 3 || argc != each || size < 0 || size > 4096)
    {
        fprintf(stderr, "usage: thumb FILE SIZE [rgba]\n");
        return 2;
    }
    FILE *in = fopen(argv[1], "rb");
    if (in == NULL)
    {
        perror(argv[1]);
        return 1;
    }
    size_t len = 0, cap = 65536;
    unsigned char *data = malloc(cap);
    for (size_t n; data != NULL && (n = fread(data + len, 1, cap - len, in)) > 0;)
        if ((len += n) == cap && (data = realloc(data, cap *= 2)) == NULL)
            break;
    fclose(in);
    const char *probe = getenv("THUMB_TEST_OPEN");
    if (data == NULL || sandbox() < 0)
    {
        fprintf(stderr, "thumb: cannot set up the sandbox\n");
        return 1;
    }

    // from here on no stdio: it would fstat and seek; the answer is built in memory and written with write()
    if (probe != NULL && open(probe, O_RDONLY) >= 0)
        write(2, "thumb: opened a file from the sandbox\n", 38); // never reached: the open kills it
    int w, h, n;
    unsigned char *img = NULL;
    if (len <= INT_MAX && stbi_info_from_memory(data, (int)len, &w, &h, &n) && (long)w * h <= PICTURE_MAX)
        img = stbi_load_from_memory(data, (int)len, &w, &h, &n, each);
    if (img == NULL)
    {
        write(2, "thumb: not an image\n", 20);
        return 1;
    }
    // shortcut: nearest-neighbour scaling; a box filter looks better when thumbnails are shown big
    if (size == 0)
        size = w > h ? w : h;
    int tw = w >= h ? size : (int)(((long)w * size + h - 1) / h), th = h >= w ? size : (int)(((long)h * size + w - 1) / w);
    if (w <= size && h <= size)
        tw = w, th = h;
    unsigned char *out = malloc(32 + (size_t)tw * th * each);
    if (out == NULL)
        return 1;
    size_t at = (size_t)snprintf((char *)out, 32, each == 4 ? "RGBA %d %d\n" : "P6\n%d %d\n255\n", tw, th);
    for (int y = 0; y < th; y++)
        for (int x = 0; x < tw; x++, at += each)
            memcpy(out + at, img + ((size_t)((long)y * h / th) * w + (size_t)((long)x * w / tw)) * each, each);
    for (size_t done = 0; done < at;)
    {
        ssize_t k = write(1, out + done, at - done);
        if (k <= 0)
            return 1;
        done += (size_t)k;
    }
    _exit(0); // not exit(): stdio's flush at exit would make calls the filter refuses
}
