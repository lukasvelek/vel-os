#pragma once
#include <stdarg.h>

void kprintf(const char *fmt, ...);
void vkprintf(const char *fmt, va_list args);
__attribute__((noreturn)) void panic(const char *fmt, ...);