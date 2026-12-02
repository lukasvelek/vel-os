#pragma once
#include <stddef.h>

// starts a user process running a flat binary (code + data, no headers)
void process_spawn(const char *name, const void *code, size_t size);