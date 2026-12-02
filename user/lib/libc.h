#pragma once
// Minimal libc for VEL OS user programs. Replaced by mlibc in M12.
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include "core/syscall.h"

// system calls, see kernel/core/syscall.h
__attribute__((noreturn)) void exit(int code);
long write(const void *buf, size_t len);
long read(void *buf, size_t len);
void sleep_ms(uint64_t ms);
long spawn(const char *path, char *const argv[]);
long wait(long pid);
int readdir(const char *path, uint64_t index, struct sys_dirent *out);
long read_file(const char *path, uint64_t offset, void *buf, size_t len);

// strings and memory (the compiler may also call the mem* functions on its own)
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
char *strchr(const char *s, int c);
void *memcpy(void *restrict dest, const void *restrict src, size_t n);
void *memset(void *s, int c, size_t n);
void *memmove(void *dest, const void *src, size_t n);
int memcmp(const void *a, const void *b, size_t n);

// output: %s %c %d %u %x %p %%, with an optional l (long) before d/u/x
int printf(const char *fmt, ...);
int vprintf(const char *fmt, va_list args);
int puts(const char *s); // adds a newline
