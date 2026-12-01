#pragma once
#include <stddef.h>
#include <limine.h>

void console_init(struct limine_framebuffer *fb);
void console_write(const char *buf, size_t len);