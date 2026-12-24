#include <stdint.h>
#include "lib/string.h"

typedef uint64_t __attribute__((may_alias, aligned(1))) word; // eight bytes of anything, anywhere

// M40c: eight bytes at a time (the entries clear the direction flag; the kernel has no SSE)
static inline void copy_up(uint8_t *d, const uint8_t *s, size_t n)
{
    size_t words = n >= 64 ? n / 8 : 0; // rep takes a while to start
    if (words)
#ifdef __x86_64__
        __asm__ volatile ("rep movsq" : "+D"(d), "+S"(s), "+c"(words) : : "memory");
#else
        for (; words > 0; words--, d += 8, s += 8)
            *(volatile word *)d = *(const word *)s; // volatile: or the compiler makes this a call of memcpy
#endif
    for (size_t i = 0, rest = n >= 64 ? n % 8 : n; i < rest; i++)
        d[i] = s[i];
}

void *memcpy(void *restrict dest, const void *restrict src, size_t n)
{
    copy_up(dest, src, n);
    return dest;
}

void *memset(void *s, int c, size_t n)
{
    uint8_t *p = s;
    size_t words = n >= 64 ? n / 8 : 0;
    if (words)
#ifdef __x86_64__
        __asm__ volatile ("rep stosq" : "+D"(p), "+c"(words) : "a"(0x0101010101010101ull * (uint8_t)c) : "memory");
#else
        for (; words > 0; words--, p += 8)
            *(volatile word *)p = 0x0101010101010101ull * (uint8_t)c;
#endif
    for (size_t i = 0, rest = n >= 64 ? n % 8 : n; i < rest; i++)
        p[i] = (uint8_t)c;
    return s;
}

void *memmove(void *dest, const void *src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;

    if (s > d)
        copy_up(d, s, n); // a word is read before it is written, so an overlap this way is safe
    else if (s < d)
    {
        for (; n >= 8; n -= 8)
            *(word *)(d + n - 8) = *(const word *)(s + n - 8);
        for (; n > 0; n--)
            d[n - 1] = s[n - 1];
    }

    return dest;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *p = a, *q = b;

    for (; n >= 8 && *(const word *)p == *(const word *)q; n -= 8)
        p += 8, q += 8;
    for (size_t i = 0; i < n; i++)
        if (p[i] != q[i])
            return p[i] < q[i] ? -1 : 1;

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
