#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "fs/file.h"
#include "core/syscall.h"

// epoll and eventfd (M30b), as open files; see epoll.c.
struct file *epoll_new(void);
// SYS_EPOLL_ADD, _MOD or _DEL for the file `target` open as fd; 0 or -errno
int64_t epoll_control(struct file *ep, int op, int fd, struct file *target, uint32_t events, uint64_t data);
// at most max ready entries into out, waiting up to timeout_ms (-1: no limit); lookup(fd) gives a reference
// to the file at fd in the caller's table, or NULL. The number of entries, or -errno (-EINTR).
int64_t epoll_poll(struct file *ep, struct sys_epoll_event *out, uint32_t max, int64_t timeout_ms,
                   struct file *(*lookup)(int64_t fd));
struct file *eventfd_new(uint64_t initial, bool nonblock);
