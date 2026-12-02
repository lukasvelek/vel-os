#pragma once
// The system call ABI, shared with user space (user/lib). Number in rax, arguments in
// rdi, rsi, rdx, r10; result in rax. Errors come back as -errno (Linux numbers).

#define SYS_EXIT       0  // exit(status)
#define SYS_WRITE      1  // write(fd, buf, len) -> bytes written
#define SYS_SLEEP_MS   2  // sleep_ms(ms) -> 0, -EINTR if a signal came first
#define SYS_READ       3  // read(fd, buf, len) -> bytes read, 0 at end of file
#define SYS_FORK       4  // fork() -> child pid in the parent, 0 in the child
#define SYS_EXECVE     5  // execve(path, argv, envp); envp is ignored for now
#define SYS_WAITPID    6  // waitpid(pid, int *status, options) -> pid, 0 with WNOHANG
#define SYS_OPEN       7  // open(path, flags) -> fd; read-only for now
#define SYS_CLOSE      8  // close(fd)
#define SYS_PIPE       9  // pipe(int fds[2]): fds[0] reads, fds[1] writes
#define SYS_DUP2       10 // dup2(old, new) -> new
#define SYS_FSTAT      11 // fstat(fd, struct sys_stat *)
#define SYS_READDIR    12 // readdir(fd, struct sys_dirent *) -> 1, 0 after the last entry
#define SYS_KILL       13 // kill(pid, sig); pid < 0 means process group -pid, 0 our own group
#define SYS_SIGNAL     14 // signal(sig, SIG_DFL or SIG_IGN) -> old setting
#define SYS_GETPID     15 // getpid()
#define SYS_SETPGID    16 // setpgid(pid, pgid); 0 for either means the process's own pid
#define SYS_GETPGID    17 // getpgid(pid); 0 means the caller
#define SYS_TCSETPGRP  18 // tcsetpgrp(pgid): the console's foreground process group (gets Ctrl-C)

#define EPERM   1
#define ENOENT  2
#define ESRCH   3
#define EINTR   4
#define EIO     5
#define E2BIG   7
#define ENOEXEC 8
#define EBADF   9
#define ECHILD  10
#define EFAULT  14
#define ENOTDIR 20
#define EISDIR  21
#define EINVAL  22
#define EMFILE  24
#define EROFS   30
#define EPIPE   32
#define ENOSYS  38

#define SIGINT  2
#define SIGKILL 9
#define SIGSEGV 11
#define SIGPIPE 13
#define SIGCHLD 17
#define NSIG    32

// signal() settings. shortcut: no handler functions yet; they need signal frames, which need
// the FPU state saving of M12
#define SIG_DFL 0
#define SIG_IGN 1

#define WNOHANG 1

// wait status, as on Linux: exit code << 8, or the number of the signal that killed it
#define W_EXITCODE(code) (((code) & 0xFF) << 8)
#define W_SIGNALED(sig)  ((sig) & 0x7F)

#define O_RDONLY 0

#define SYS_STAT_FILE       1
#define SYS_STAT_DIR        2
#define SYS_STAT_TTY        3
#define SYS_STAT_PIPE_READ  4
#define SYS_STAT_PIPE_WRITE 5

#ifndef __ASSEMBLER__
#include <stdint.h>

struct sys_stat {
    uint32_t type;  // SYS_STAT_*
    uint64_t size;  // bytes, for files
};

struct sys_dirent {
    char name[256];
    uint32_t type;  // SYS_STAT_FILE or SYS_STAT_DIR
};

void syscall_init(void); // kernel only
#endif
