#include <stdint.h>
#include "lib/string.h"

void *memcpy(void *restrict dest, const void *restrict src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;

    for (size_t i = 0; i < n; i++) d[i] = s[i];

    return dest;
}

void *memset(void *s, int c, size_t n)
{
    uint8_t *p = s;

    for(size_t i = 0; i < n; i++) p[i] = (uint8_t)c;

    return s;
}

void *memmove(void *dest, const void *src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;

    if (s > d)
    {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    }
    else if (s < d)
    {
        for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }

    return dest;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *p = a, *q = b;

    for (size_t i = 0; i < n; i++)
    {
        if (p[i] != q[i]) return p[i] < q[i] ? -1 : 1;
    }

    return 0;
}
size_t strlen(const char *s)
{
    size_t n = 0;

    while (s[n])
        n++;

    return n;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    for (; n > 0; n--, a++, b++)
        if (*a != *b || *a == '\0')
            return (unsigned char)*a - (unsigned char)*b;
    return 0;
}

char *strchr(const char *s, int c)
{
    for (;; s++)
    {
        if (*s == (char)c)
            return (char *)s;
        if (*s == '\0')
            return NULL;
    }
}

// lwIP's netdb.c uses it (M26f's LWIP_DNS); pads with NULs, and leaves dest unterminated if src is n or longer
char *strrchr(const char *s, int c)
{
    const char *last = NULL;
    for (;; s++)
    {
        if (*s == (char)c)
            last = s;
        if (*s == '\0')
            return (char *)last;
    }
}

char *strncpy(char *restrict dest, const char *restrict src, size_t n)
{
    size_t i = 0;
    for (; i < n && src[i]; i++)
        dest[i] = src[i];
    for (; i < n; i++)
        dest[i] = 0;
    return dest;
}
