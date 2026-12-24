#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "core/syscall.h"
#include "fs/file.h"

// BSD sockets (AF_INET and AF_INET6: TCP, UDP and raw IP) on lwIP's socket API, as open files of type
// SYS_STAT_SOCKET; read and write are recv and send. Addresses are union sys_sockaddr
// (Linux's layout). buf arguments are user pointers the caller already checked. Errors are
// -errno; a call that waits returns -EINTR when a signal comes, so Ctrl-C and kill work.

struct file *socket_open(int64_t domain, int64_t type, int64_t protocol, int64_t *err); // NULL and *err on failure
int64_t socket_connect(struct file *f, const union sys_sockaddr *addr);
int64_t socket_bind(struct file *f, const union sys_sockaddr *addr);
int64_t socket_listen(struct file *f, int64_t backlog);
// the next connection, and its address in *peer; NULL and *err on failure
struct file *socket_accept(struct file *f, union sys_sockaddr *peer, int64_t *err);
// to: NULL for a connected socket. Returns the bytes sent: all of them unless non-blocking or interrupted
int64_t socket_sendto(struct file *f, const void *buf, uint64_t len, uint64_t flags, const union sys_sockaddr *to);
// from may be NULL. Bytes received, 0 at the end of a stream
int64_t socket_recvfrom(struct file *f, void *buf, uint64_t len, uint64_t flags, union sys_sockaddr *from);
bool socket_is_stream(struct file *f); // TCP
int64_t socket_shutdown(struct file *f, int64_t how);
int64_t socket_name(struct file *f, bool peer, union sys_sockaddr *out); // getpeername or getsockname
// setsockopt or getsockopt with Linux's level and option numbers, on an int (len bytes at val, 4 or more for a get);
// the options a program usually sets that lwIP lacks are accepted and ignored. 0 or -errno; a get puts the size in *len
int64_t socket_option(struct file *f, bool set, int level, int name, void *val, uint32_t *len);

// poll(2) on n entries (a kernel copy; revents are filled in); files[i]
// is fds[i]'s open file, NULL if fds[i].fd is not open. Returns the number of entries with revents.
int64_t socket_poll(struct file *const files[], struct sys_pollfd *fds, uint64_t n, int64_t timeout_ms);
// M56: /proc/net/sockets: a line per socket with a port, "tcp listen 0.0.0.0:22 uid 0 pid 9 open /usr/bin/dropbear"
size_t socket_format(char *buf, size_t size);
int socket_number(struct file *f); // lwIP's number of it, or -1 if f is no such socket
