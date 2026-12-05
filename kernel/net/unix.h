#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "fs/file.h"

// AF_UNIX stream sockets (M26e): local connections between processes, named by socket nodes in
// the VFS (bind makes one, connect looks it up), or made in pairs (socketpair). Open files of
// type SYS_STAT_SOCKET; read and write are recv and send. Files can travel with the data
// (SCM_RIGHTS): sent with a byte, they come out with it. buf arguments are user pointers the
// caller already checked, inside user_access_begin. Errors are -errno.

#define UNIX_PATH_MAX   108 // sun_path's size, its NUL included
#define UNIX_RIGHTS_MAX 16  // files in one message

bool unix_is(struct file *f);
struct file *unix_open(int64_t type, int64_t *err);  // NULL and -errno in *err
int64_t unix_socketpair(int64_t type, struct file *out[2]);
int64_t unix_bind(struct file *f, const char *path); // path absolute and canonical
int64_t unix_listen(struct file *f, int64_t backlog);
int64_t unix_connect(struct file *f, const char *path);
struct file *unix_accept(struct file *f, bool nonblock, int64_t *err);
// sends len bytes and nfiles files (their references go with them, even on failure) with the first
int64_t unix_send(struct file *f, const void *buf, uint64_t len, struct file **files, uint32_t nfiles, bool nonblock);
// receives up to len bytes; the files that came with them go into files (references for the
// caller), at most *nfiles, the count back in *nfiles; ones beyond are closed and *truncated set
int64_t unix_recv(struct file *f, void *buf, uint64_t len, struct file **files, uint32_t *nfiles, bool *truncated,
                  bool nonblock);
int64_t unix_shutdown(struct file *f, int64_t how);
int64_t unix_name(struct file *f, bool peer, char path[UNIX_PATH_MAX]); // "" if unnamed
