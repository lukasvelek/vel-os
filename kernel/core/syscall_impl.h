#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "core/syscall.h"
#include "fs/file.h"

// What syscall.c shares with the Linux calls (linux.c, M50a).
struct interrupt_frame;


// one of VEL OS's own calls (SYS_*), as a program's: pointers are the user's
int64_t syscall_native(struct interrupt_frame *f, uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6);
// a Linux program's call, number and arguments in f: its result
int64_t syscall_linux(struct interrupt_frame *f);
// the same with the call given: linux32.c turns a 32-bit program's into these. f: the caller's registers
int64_t linux_call(struct interrupt_frame *f, uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6);
int64_t syscall_linux32(struct interrupt_frame *f);
bool linux32_restartable(uint64_t nr);
struct timespec64 { int64_t sec, nsec; };
struct linux_stat {
    uint64_t dev, ino, nlink;
    uint32_t mode, uid, gid, pad0;
    uint64_t rdev;
    int64_t size, blksize, blocks;
    struct timespec64 atime, mtime, ctime;
    int64_t unused[3];
};
_Static_assert(sizeof(struct linux_stat) == 144, "Linux's struct stat");
int64_t sys_sigaltstack(uint64_t user_new, uint64_t user_old, uint64_t sp); // linux.c; sp: the caller's
bool linux_restartable(uint64_t nr); // SA_RESTART resumes it
int64_t linux_itimer(uint64_t user_new, uint64_t user_old); // SYS_ITIMER
int64_t linux_timerfd(uint64_t clock, uint64_t flags); // SYS_TIMERFD and the two after it
int64_t linux_timerfd_set(int64_t fd, bool absolute, uint64_t user_new, uint64_t user_old);
int64_t linux_timerfd_get(int64_t fd, uint64_t out);
int64_t linux_statfs(uint64_t path, int64_t fd, uint64_t out); // SYS_STATFS too; path 0: fd
int64_t sys_chroot(uint64_t user_path); // syscall.c, for Linux programs, as is:
int64_t sys_seccomp_filter(uint64_t user_prog); // user_prog: struct sock_fprog
// path, absolute and canonical, becomes the one under /compat/linux (inside the process's root) if there is something there
void linux_path(char *path, size_t root_len);

int64_t copy_from_user(void *dst, uint64_t src, size_t len); // 0 or -EFAULT
int64_t copy_to_user(uint64_t dst, const void *src, size_t len);
int64_t copy_string_from_user(char *dst, uint64_t src, size_t size); // 0, -EFAULT or -E2BIG
int64_t copy_path_from_user(char *path, uint64_t user); // path: VFS_PATH_MAX bytes; canonical
const char *inside_root(const char *path);
struct file *fd_get(int64_t fd); // with a reference
int64_t fd_install(struct file *f, bool cloexec);
int64_t stat_path(uint64_t user_path, bool follow, struct sys_stat *st);
int64_t stat_fd(int64_t fd, struct sys_stat *st);
int64_t poll_fds(struct sys_pollfd *fds, uint64_t n, int64_t timeout_ms);

static inline void file_auto_unref(struct file **f)
{
    if (*f != NULL)
        file_unref(*f);
}
#define AUTO_FILE __attribute__((cleanup(file_auto_unref)))
