#pragma once
#include <unistd.h>
static inline int issetugid(void) { return getuid() != geteuid() || getgid() != getegid(); }
