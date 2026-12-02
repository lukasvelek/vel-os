#pragma once
#include <stddef.h>
#include <stdint.h>

void *kmalloc(size_t size); // 16-byte aligned, not zeroed
void kfree(void *ptr);
uint64_t heap_pages(void); // pages the heap has taken; it never gives them back
