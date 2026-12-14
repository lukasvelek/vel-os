#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The kernel profiler (M45b), read as /proc/profile.
void profile_sample(uint64_t rip, bool user); // from the timer interrupt
void profile_reset(void);
size_t profile_format(char *buf, size_t size); // the functions sampled most, one a line
