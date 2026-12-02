#pragma once
// Minimal libc for VEL OS user programs. Replaced by mlibc in M12.
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include "core/syscall.h"

// System calls, see kernel/core/syscall.h. On failure they return -1 and set errno,
// except exit/_exit, which don't return.
extern int errno;

__attribute__((noreturn)) void exit(int code);
__attribute__((noreturn)) void _exit(int code);
long read(int fd, void *buf, size_t len);
long write(int fd, const void *buf, size_t len);
int open(const char *path, int flags);
int close(int fd);
int pipe(int fds[2]);
int dup2(int old, int new);
int fstat(int fd, struct sys_stat *st);
int readdir(int fd, struct sys_dirent *out); // 1 = got one, 0 = no more
int fork(void);
int execve(const char *path, char *const argv[], char *const envp[]);
int execv(const char *path, char *const argv[]);
int waitpid(int pid, int *status, int options);
int wait(int *status);
int kill(int pid, int sig);
long signal(int sig, long setting); // SIG_DFL or SIG_IGN; returns the old one
int getpid(void);
int setpgid(int pid, int pgid);
int getpgid(int pid);
int tcsetpgrp(int pgid); // shortcut: no fd argument while there is one console
int sleep_ms(uint64_t ms);

#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

#define WIFEXITED(s)   (((s) & 0x7F) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xFF)
#define WIFSIGNALED(s) (((s) & 0x7F) != 0)
#define WTERMSIG(s)    ((s) & 0x7F)

// strings and memory (the compiler may also call the mem* functions on its own)
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
char *strchr(const char *s, int c);
void *memcpy(void *restrict dest, const void *restrict src, size_t n);
void *memset(void *s, int c, size_t n);
void *memmove(void *dest, const void *src, size_t n);
int memcmp(const void *a, const void *b, size_t n);

// output: %s %c %d %u %x %p %%, with an optional l (long) before d/u/x
int printf(const char *fmt, ...);
int vprintf(const char *fmt, va_list args);
int dprintf(int fd, const char *fmt, ...);     // to fd, e.g. STDERR_FILENO
int vdprintf(int fd, const char *fmt, va_list args);
int puts(const char *s); // adds a newline
