#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "fs/file.h"

// AF_UNIX sockets (M26e; datagrams and seqpacket M45a): local connections between processes, named by socket nodes in
// the VFS (bind makes one, connect looks it up), or made in pairs (socketpair). Open files of
// type SYS_STAT_SOCKET; read and write are recv and send. Files can travel with the data
// (SCM_RIGHTS): sent with a byte, they come out with it. buf arguments are user pointers the
// caller already checked, inside user_access_begin. Errors are -errno.

#define UNIX_PATH_MAX   108 // sun_path's size, its NUL included
#define UNIX_RIGHTS_MAX 16  // files in one message

struct unix_cred { int32_t pid; uint32_t uid, gid; }; // Linux's struct ucred

bool unix_is(struct file *f);
int unix_type(struct file *f);                      // SYS_SOCK_STREAM, SYS_SOCK_DGRAM or SYS_SOCK_SEQPACKET
struct file *unix_open(int64_t type, int64_t *err);  // NULL and -errno in *err
int64_t unix_socketpair(int64_t type, struct file *out[2]);
int64_t unix_bind(struct file *f, const char *path); // path absolute and canonical
int64_t unix_listen(struct file *f, int64_t backlog);
int64_t unix_connect(struct file *f, const char *path);
struct file *unix_accept(struct file *f, bool nonblock, int64_t *err);
// sends len bytes and nfiles files (their references go with them, even on failure) with the first;
// a datagram or seqpacket socket sends them as one message, a datagram one to the path to if given
int64_t unix_send(struct file *f, const char *to, const void *buf, uint64_t len, struct file **files, uint32_t nfiles, uint64_t flags); // flags: SYS_MSG_DONTWAIT, SYS_MSG_NOSIGNAL
// receives up to len bytes; the files that came with them go into files (references for the
// caller), at most *nfiles, the count back in *nfiles; ones beyond are closed (SYS_MSG_CTRUNC in *msg_flags).
// from (or NULL): who sent it, known only with unix_passcred on when it was sent.
// A message longer than len loses the rest (SYS_MSG_TRUNC). rflags: SYS_MSG_DONTWAIT, SYS_MSG_PEEK
int64_t unix_recv(struct file *f, void *buf, uint64_t len, struct file **files, uint32_t *nfiles, int32_t *msg_flags,
                  uint64_t rflags, struct unix_cred *from);
bool unix_passcred(struct file *f, int set); // SO_PASSCRED: set 0 or 1, or -1 to leave it; how it is
struct unix_cred unix_peer(struct file *f); // who connected, listened or made the pair at the other end (pid 0: nobody yet)
int64_t unix_shutdown(struct file *f, int64_t how);
int64_t unix_name(struct file *f, bool peer, char path[UNIX_PATH_MAX]); // "" if unnamed
