// What Rust's std expects of a Linux libc and mlibc does not have, linked into every Rust program (libvelos_rust.a).
// std makes a few system calls by Linux's numbers: they become VEL OS's own here.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include "core/syscall.h"

enum { LINUX_FUTEX = 202, LINUX_GETRANDOM = 318, LINUX_GETTID = 186 };
enum { FUTEX_OP_WAIT = 0, FUTEX_OP_WAKE = 1, FUTEX_OP_WAIT_BITSET = 9, FUTEX_CLOCK_REALTIME_BIT = 256 };

static long call4(long nr, long a, long b, long c, long d)
{
    register long r10 __asm__("r10") = d;
    long r;
    __asm__ volatile ("syscall" : "=a"(r) : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
    return r;
}

static long futex(int *word, int op, int value, const struct timespec *until)
{
    unsigned long ns = ~0UL; // no timeout
    int kind = op & 127;
    if (kind == FUTEX_OP_WAKE)
        return call4(SYS_FUTEX, (long)word, SYS_FUTEX_WAKE, value, 0);
    if (kind != FUTEX_OP_WAIT && kind != FUTEX_OP_WAIT_BITSET)
        return -ENOSYS;
    if (until != NULL)
    {
        struct timespec now = { 0 };
        if (kind == FUTEX_OP_WAIT_BITSET) // a time on the clock, not a duration
            clock_gettime(op & FUTEX_CLOCK_REALTIME_BIT ? CLOCK_REALTIME : CLOCK_MONOTONIC, &now);
        __int128 left = ((__int128)until->tv_sec - now.tv_sec) * 1000000000 + until->tv_nsec - now.tv_nsec;
        ns = left <= 0 ? 0 : left >= (__int128)(~0UL - 1) ? ~0UL - 1 : (unsigned long)left;
    }
    return call4(SYS_FUTEX, (long)word, SYS_FUTEX_WAIT, value, (long)ns);
}

long syscall(long nr, ...)
{
    va_list ap;
    va_start(ap, nr);
    long a = va_arg(ap, long), b = va_arg(ap, long), c = va_arg(ap, long), d = va_arg(ap, long);
    va_end(ap);
    long r = -ENOSYS; // statx, copy_file_range, pidfd_open...: std then does it another way
    if (nr == LINUX_FUTEX)
        r = futex((int *)a, (int)b, (int)c, (const struct timespec *)d);
    else if (nr == LINUX_GETRANDOM)
        r = call4(SYS_GETRANDOM, a, b, 0, 0);
    else if (nr == LINUX_GETTID)
        return gettid();
    if (r >= 0)
        return r;
    errno = (int)-r;
    return -1;
}

ssize_t getrandom(void *buf, size_t n, unsigned flags) { return syscall(LINUX_GETRANDOM, buf, n, flags); }

int __xpg_strerror_r(int e, char *buf, size_t size)
{
    const char *text = strerror_r(e, buf, size); // GNU's: maybe not in buf
    if (text != buf && size > 0)
        strncpy(buf, text, size - 1), buf[size - 1] = 0;
    return 0;
}

int posix_spawn_file_actions_addchdir_np(posix_spawn_file_actions_t *actions, const char *path)
{
    return posix_spawn_file_actions_addchdir(actions, path);
}

// std copies through a buffer when these say no
ssize_t sendfile(int out, int in, off_t *at, size_t n) { (void)out, (void)in, (void)at, (void)n; errno = ENOSYS; return -1; }
ssize_t splice(int in, off_t *in_at, int out, off_t *out_at, size_t n, unsigned flags)
{
    (void)in, (void)in_at, (void)out, (void)out_at, (void)n, (void)flags;
    errno = ENOSYS;
    return -1;
}

// The calling thread's stack: the mapping its stack pointer is in (a thread's has a guard page below it, so it ends there).
// rustc asks, to grow the stack before a deep recursion, and std, to say "stack overflow".
int pthread_getattr_np(pthread_t thread, pthread_attr_t *attr)
{
    unsigned long here = (unsigned long)__builtin_frame_address(0), start, end;
    FILE *f = pthread_equal(thread, pthread_self()) ? fopen("/proc/self/maps", "re") : NULL;
    if (f == NULL)
        return ENOSYS;
    char line[512];
    int r = ENOENT;
    while (r != 0 && fgets(line, sizeof(line), f))
        if (sscanf(line, "%lx-%lx", &start, &end) == 2 && here >= start && here < end)
            r = 0;
    fclose(f);
    return r ? r : (r = pthread_attr_init(attr)) ? r : pthread_attr_setstack(attr, (void *)start, end - start);
}

// names a thread (the only one of its uses that std and rustc make)
int prctl(int what, ...)
{
    va_list ap;
    va_start(ap, what);
    const char *name = va_arg(ap, const char *);
    va_end(ap);
    if (what == 15) // PR_SET_NAME
        return pthread_setname_np(pthread_self(), name) == 0 ? 0 : -1;
    errno = EINVAL;
    return -1;
}

int signalfd(int fd, const sigset_t *mask, int flags) { (void)fd, (void)mask, (void)flags; errno = ENOSYS; return -1; }
int sysinfo(void *info) { (void)info; errno = ENOSYS; return -1; }
int fallocate(int fd, int mode, off_t at, off_t n) { (void)fd, (void)mode, (void)at, (void)n; errno = ENOSYS; return -1; }
int fstatfs(int fd, void *fs) { (void)fd, (void)fs; errno = ENOSYS; return -1; }
int sched_getaffinity(pid_t pid, size_t n, void *set) { (void)pid, (void)n, (void)set; errno = ENOSYS; return -1; } // std asks sysconf then
