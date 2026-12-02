#include "libc.h"

static long syscall4(long n, long a, long b, long c, long d)
{
    long ret;
    register long r10 __asm__("r10") = d;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10)
                      : "rcx", "r11", "memory"); // syscall itself overwrites rcx and r11
    return ret;
}

void exit(int code)
{
    syscall4(SYS_EXIT, code, 0, 0, 0);
    __builtin_unreachable();
}

long write(const void *buf, size_t len) { return syscall4(SYS_WRITE, (long)buf, len, 0, 0); }
long read(void *buf, size_t len) { return syscall4(SYS_READ, (long)buf, len, 0, 0); }
void sleep_ms(uint64_t ms) { syscall4(SYS_SLEEP_MS, ms, 0, 0, 0); }
long spawn(const char *path, char *const argv[]) { return syscall4(SYS_SPAWN, (long)path, (long)argv, 0, 0); }
long wait(long pid) { return syscall4(SYS_WAIT, pid, 0, 0, 0); }

int readdir(const char *path, uint64_t index, struct sys_dirent *out)
{
    return (int)syscall4(SYS_READDIR, (long)path, index, (long)out, 0);
}

long read_file(const char *path, uint64_t offset, void *buf, size_t len)
{
    return syscall4(SYS_READ_FILE, (long)path, offset, (long)buf, len);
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

void *memcpy(void *restrict dest, const void *restrict src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;
    while (n--)
        *d++ = *s++;
    return dest;
}

void *memset(void *s, int c, size_t n)
{
    uint8_t *p = s;
    while (n--)
        *p++ = (uint8_t)c;
    return s;
}

void *memmove(void *dest, const void *src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;
    if (d < s)
        while (n--)
            *d++ = *s++;
    else
        while (n--)
            d[n] = s[n];
    return dest;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *p = a, *q = b;
    for (size_t i = 0; i < n; i++)
        if (p[i] != q[i])
            return p[i] < q[i] ? -1 : 1;
    return 0;
}

// printf collects output here and writes it in as few syscalls as possible
struct out {
    char buf[256];
    size_t len;
    int total;
};

static void out_char(struct out *o, char c)
{
    if (o->len == sizeof(o->buf))
    {
        write(o->buf, o->len);
        o->len = 0;
    }
    o->buf[o->len++] = c;
    o->total++;
}

static void out_number(struct out *o, unsigned long v, unsigned base, int negative)
{
    char digits[24];
    int n = 0;

    do
        digits[n++] = "0123456789abcdef"[v % base];
    while ((v /= base) != 0);

    if (negative)
        out_char(o, '-');
    while (n > 0)
        out_char(o, digits[--n]);
}

int vprintf(const char *fmt, va_list args)
{
    struct out o = { .len = 0, .total = 0 };

    for (; *fmt; fmt++)
    {
        if (*fmt != '%')
        {
            out_char(&o, *fmt);
            continue;
        }

        int is_long = 0;
        if (*++fmt == 'l')
        {
            is_long = 1;
            fmt++;
        }

        switch (*fmt)
        {
            case 's':
            {
                const char *s = va_arg(args, const char *);
                for (s = s ? s : "(null)"; *s; s++)
                    out_char(&o, *s);
                break;
            }
            case 'c':
                out_char(&o, (char)va_arg(args, int));
                break;
            case 'd':
            {
                long v = is_long ? va_arg(args, long) : va_arg(args, int);
                out_number(&o, v < 0 ? -(unsigned long)v : (unsigned long)v, 10, v < 0);
                break;
            }
            case 'u':
                out_number(&o, is_long ? va_arg(args, unsigned long) : va_arg(args, unsigned), 10, 0);
                break;
            case 'x':
                out_number(&o, is_long ? va_arg(args, unsigned long) : va_arg(args, unsigned), 16, 0);
                break;
            case 'p':
                out_char(&o, '0');
                out_char(&o, 'x');
                out_number(&o, (unsigned long)va_arg(args, void *), 16, 0);
                break;
            case '%':
                out_char(&o, '%');
                break;
            case '\0':
                fmt--; // a lone % at the end: stop at the terminator
                break;
            default: // unknown: print it as it was written
                out_char(&o, '%');
                out_char(&o, *fmt);
                break;
        }
    }

    if (o.len > 0)
        write(o.buf, o.len);
    return o.total;
}

int printf(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int n = vprintf(fmt, args);
    va_end(args);
    return n;
}

int puts(const char *s)
{
    return printf("%s\n", s);
}
