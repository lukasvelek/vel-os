#pragma once
#include <stdint.h>

#define ARGS_MAX       32   // most arguments a process can be started with
#define ARGS_MAX_BYTES 2048 // their total size, NULs included (they must fit in one stack page)

// Starts the ELF executable at path as a new user process, with argv (NULL-terminated,
// in kernel memory) as its main() arguments. Returns its pid, or -1 if it can't be started.
int64_t process_spawn(const char *path, char *const argv[]);

// Waits for process pid to exit and returns its exit code (-1 if it was killed).
// Each process can be waited for once; -1 if there is no such process (left).
int64_t process_wait(int64_t pid);

__attribute__((noreturn)) void process_exit(int64_t code);
