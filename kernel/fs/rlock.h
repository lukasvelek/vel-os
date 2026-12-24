#pragma once
#include <stdint.h>
#include <stdbool.h>

// POSIX record locks (M45a), per process and file (dev, ino). Ranges are [start, end), end
// UINT64_MAX for "to the end of the file". type is F_RDLCK, F_WRLCK or F_UNLCK.

// F_GETLK: a lock of another process that would block type on the range, put into *type, *start,
// *end and *owner (its pid); *type F_UNLCK if none would.
int64_t rlock_get(uint32_t dev, uint64_t ino, int64_t pid, int *type, uint64_t *start, uint64_t *end, int64_t *owner);
// F_SETLK (wait false: -EAGAIN on a conflict) and F_SETLKW (sleeps; -EINTR on a signal). F_UNLCK unlocks.
int64_t rlock_set(uint32_t dev, uint64_t ino, int64_t pid, int type, uint64_t start, uint64_t end, bool wait);
// drops pid's locks on the file, or with all every lock of pid (exit)
void rlock_release(uint32_t dev, uint64_t ino, int64_t pid, bool all);

struct file;
// flock(2): op is LOCK_SH, LOCK_EX or LOCK_UN, with LOCK_NB -EAGAIN instead of waiting (-EINTR on a signal). The lock
// belongs to the open file, so dup and fork share it, and goes with its last descriptor (file_unref)
int64_t flock_file(struct file *f, uint64_t op);
