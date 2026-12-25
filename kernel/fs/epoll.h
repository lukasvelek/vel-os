#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "fs/file.h"
#include "core/syscall.h"

// epoll and eventfd (M30b), as open files; see epoll.c.
struct file *epoll_new(void);
// SYS_EPOLL_ADD, _MOD or _DEL for the file `target` open as fd; 0 or -errno
int64_t epoll_control(struct file *ep, int op, int fd, struct file *target, uint32_t events, uint64_t data);
// at most max ready entries into out, waiting up to timeout_ms (-1: no limit). The number of entries, or -errno (-EINTR).
int64_t epoll_poll(struct file *ep, struct sys_epoll_event *out, uint32_t max, int64_t timeout_ms);
void epoll_forget(struct file *f);   // f is being closed: no epoll has it any more
void epoll_socket_event(int sock);   // lwIP's socket sock may be ready now (net/socket.c)
struct file *eventfd_new(uint64_t initial, bool nonblock);
// f was read from or accepted on (SYS_POLLIN), or written to (SYS_POLLOUT): its next readiness is news (EPOLLET)
void epoll_used(struct file *f, int16_t how);
bool epoll_edges(void); // is there any entry epoll_used matters to
