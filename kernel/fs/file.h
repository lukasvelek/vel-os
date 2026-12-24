#pragma once
#include <stdint.h>
#include "core/sched.h"
#include "fs/vfs.h"

// An open file: what a file descriptor points at. Shared by fds after dup2 and fork.
struct file;

struct file_ops {
    // buf is a user pointer the caller already checked. -errno on failure.
    int64_t (*read)(struct file *f, void *buf, uint64_t len);
    int64_t (*write)(struct file *f, const void *buf, uint64_t len);
    void (*close)(struct file *f); // the last reference is gone; may be NULL
    // which of events (SYS_POLLIN, SYS_POLLOUT) would not block now, plus SYS_POLLHUP or
    // SYS_POLLERR; never sleeps. NULL: always ready. Whatever it looks at calls poll_notify on change
    int16_t (*poll)(struct file *f, int16_t events);
    // ioctl(2) (M26d); NULL: -ENOTTY. arg is a user pointer or value, unchecked
    int64_t (*ioctl)(struct file *f, uint64_t request, uint64_t arg);
};

struct file {
    uint32_t refs;
    uint32_t type;      // SYS_STAT_* (syscall.h), for fstat
    uint32_t flags;     // O_ACCMODE bits (fdopen looks at them), O_NONBLOCK, and O_APPEND for files in the vfs
    const struct file_ops *ops;
    struct vnode *vnode; // files, directories and devices: a reference, dropped at the last close
    struct mutex lock;  // guards offset for files in the vfs, whose reads and writes sleep
    uint64_t offset;    // read/write position; the entry index for directories
    void *priv;         // the pipe, for pipe ends
    char *path;         // a directory's canonical path (kmalloc'd), for the *at calls (SYS_FDPATH)
    bool written;       // inotify's IN_CLOSE_WRITE: something was written through this open
    bool flocked;       // flock was called on it: the last close drops its lock
    struct entry *watchers; // the epoll entries for it (epoll.c)
};

// poll(2)'s sleeping: poll_wait sleeps until the next poll_notify (or the deadline), unless
// one came since poll_generation returned generation.
uint64_t poll_generation(void);
void poll_wait(uint64_t generation, uint64_t deadline_ns);
void poll_notify(void); // any context, interrupts too

// The same for who watches many files (poll, epoll): between poll_begin and poll_end, poll_sleep returns after a notice
// about something in mask that came since it last returned. Bit 0: poll_notify's, the others: sockets, by number
// (net/socket.c). So a busy connection does not wake every program that waits for something else.
struct poller { uint64_t mask; const void *key; bool told; struct waitq wq; struct poller *next, **at; };
void poll_begin(struct poller *p, uint64_t mask, const void *key); // key: poll_notify_key's, or NULL
void poll_notify_key(const void *key);
void poll_sleep(struct poller *p, uint64_t deadline_ns);
void poll_end(struct poller *p);
void poll_notify_mask(uint64_t mask);

// timerfd (M50c, for Linux programs): readable once its time (timer_ns) has come; a read gives how many times it did
struct file *timerfd_new(void);
bool is_timerfd(struct file *f);
// next 0: off; interval 0: once. The old ones back: the time left, 0 if off
void timerfd_set(struct file *f, uint64_t next, uint64_t interval);
void timerfd_get(struct file *f, uint64_t *left, uint64_t *interval);

struct file *file_alloc(const struct file_ops *ops, uint32_t type);
void file_ref(struct file *f);
bool file_tryref(struct file *f); // false: its last reference is gone, it is being closed
void file_unref(struct file *f); // closes it when the last reference goes

// open(2): flags are O_ACCMODE, O_CREAT, O_EXCL, O_TRUNC, O_APPEND, O_DIRECTORY, O_NOFOLLOW (others are
// ignored); mode is a new file's permission bits, umask applied. NULL and -errno in *err on failure
struct file *file_open(const char *path, uint64_t flags, uint32_t mode, int64_t *err);
struct file *file_vnode(struct vnode *v, uint64_t flags, const char *path); // a file or directory opened already; takes the reference to v
struct file *console_open(void);  // the keyboard (through the tty) and the screen
