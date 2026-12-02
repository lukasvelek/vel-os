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

int errno;

// the kernel returns -errno on failure
static long check(long result)
{
    if (result < 0 && result > -4096)
    {
        errno = (int)-result;
        return -1;
    }
    return result;
}

#define SYSCALL(n, a, b, c, d) check(syscall4(n, (long)(a), (long)(b), (long)(c), (long)(d)))

void _exit(int code)
{
    syscall4(SYS_EXIT, code, 0, 0, 0);
    __builtin_unreachable();
}

void exit(int code)
{
    _exit(code); // nothing to flush: printf writes at once
}

long read(int fd, void *buf, size_t len) { return SYSCALL(SYS_READ, fd, buf, len, 0); }
long write(int fd, const void *buf, size_t len) { return SYSCALL(SYS_WRITE, fd, buf, len, 0); }
int open(const char *path, int flags) { return (int)SYSCALL(SYS_OPEN, path, flags, 0, 0); }
int close(int fd) { return (int)SYSCALL(SYS_CLOSE, fd, 0, 0, 0); }
int pipe(int fds[2]) { return (int)SYSCALL(SYS_PIPE, fds, 0, 0, 0); }
int dup2(int old, int new) { return (int)SYSCALL(SYS_DUP2, old, new, 0, 0); }
int fstat(int fd, struct sys_stat *st) { return (int)SYSCALL(SYS_FSTAT, fd, st, 0, 0); }
int readdir(int fd, struct sys_dirent *out) { return (int)SYSCALL(SYS_READDIR, fd, out, 0, 0); }
int fork(void) { return (int)SYSCALL(SYS_FORK, 0, 0, 0, 0); }
int execve(const char *path, char *const argv[], char *const envp[]) { return (int)SYSCALL(SYS_EXECVE, path, argv, envp, 0); }
int execv(const char *path, char *const argv[]) { return execve(path, argv, NULL); }
int waitpid(int pid, int *status, int options) { return (int)SYSCALL(SYS_WAITPID, pid, status, options, 0); }
int wait(int *status) { return waitpid(-1, status, 0); }
int kill(int pid, int sig) { return (int)SYSCALL(SYS_KILL, pid, sig, 0, 0); }
long signal(int sig, long setting) { return SYSCALL(SYS_SIGNAL, sig, setting, 0, 0); }
int getpid(void) { return (int)SYSCALL(SYS_GETPID, 0, 0, 0, 0); }
int setpgid(int pid, int pgid) { return (int)SYSCALL(SYS_SETPGID, pid, pgid, 0, 0); }
int getpgid(int pid) { return (int)SYSCALL(SYS_GETPGID, pid, 0, 0, 0); }
int tcsetpgrp(int pgid) { return (int)SYSCALL(SYS_TCSETPGRP, pgid, 0, 0, 0); }
int sleep_ms(uint64_t ms) { return (int)SYSCALL(SYS_SLEEP_MS, ms, 0, 0, 0); }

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
    int fd;
    char buf[256];
    size_t len;
    int total;
};

static void out_char(struct out *o, char c)
{
    if (o->len == sizeof(o->buf))
    {
        write(o->fd, o->buf, o->len);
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

int vdprintf(int fd, const char *fmt, va_list args)
{
    struct out o = { .fd = fd, .len = 0, .total = 0 };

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
        write(o.fd, o.buf, o.len);
    return o.total;
}

int printf(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int n = vdprintf(STDOUT_FILENO, fmt, args);
    va_end(args);
    return n;
}

int puts(const char *s)
{
    return printf("%s\n", s);
}

int vprintf(const char *fmt, va_list args)
{
    return vdprintf(STDOUT_FILENO, fmt, args);
}

int dprintf(int fd, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int n = vdprintf(fd, fmt, args);
    va_end(args);
    return n;
}

int strncmp(const char *a, const char *b, size_t n)
{
    for (; n > 0; n--, a++, b++)
    {
        if (*a != *b || *a == '\0')
            return (unsigned char)*a - (unsigned char)*b;
    }
    return 0;
}
