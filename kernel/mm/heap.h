#pragma once
#include <stddef.h>

void *kmalloc(size_t size); // 16-byte aligned, not zeroed
void kfree(void *ptr);