#pragma once
#include <errno.h>
#include <stdint.h>
#include <unistd.h>
// Linux's sendfile by copying, for a program that has none in its C library
static inline ssize_t sendfile(int out, int in, off_t *at, size_t n)
{
    char buf[65536];
    ssize_t got = at ? pread(in, buf, n < sizeof(buf) ? n : sizeof(buf), *at) : read(in, buf, n < sizeof(buf) ? n : sizeof(buf));
    for (ssize_t done = 0, w; done < got; done += w)
        if ((w = write(out, buf + done, (size_t)(got - done))) < 0)
            return done ? done : -1;
    if (at && got > 0)
        *at += got;
    return got;
}
