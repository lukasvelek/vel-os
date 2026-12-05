#pragma once
// The system call ABI, shared with user space (the mlibc sysdeps in user/mlibc). Number in rax,
// arguments in rdi, rsi, rdx, r10, r8, r9; result in rax. Errors come back as -errno
// (Linux numbers). Every pointer argument is checked; a bad one gives -EFAULT.

#define SYS_EXIT        0  // exit(status)
#define SYS_WRITE       1  // write(fd, buf, len) -> bytes written
#define SYS_NANOSLEEP   2  // nanosleep(ns, uint64_t *left or NULL) -> 0; -EINTR if a signal came first, *left = ns not slept
#define SYS_READ        3  // read(fd, buf, len) -> bytes read, 0 at end of file
#define SYS_FORK        4  // fork() -> child pid in the parent, 0 in the child
#define SYS_EXECVE      5  // execve(path, argv, envp)
#define SYS_WAITPID     6  // waitpid(pid, int *status, options) -> pid, 0 with WNOHANG
#define SYS_OPEN        7  // open(path, flags, mode) -> fd; O_CREAT makes a file with mode & ~umask; O_CLOEXEC
#define SYS_CLOSE       8  // close(fd)
#define SYS_PIPE        9  // pipe(int fds[2], flags): fds[0] reads, fds[1] writes; flags 0 or O_CLOEXEC
#define SYS_DUP2        10 // dup3(old, new, flags) -> new; flags 0 or O_CLOEXEC; dup2 if old == new
#define SYS_FSTAT       11 // fstat(fd, struct sys_stat *)
#define SYS_READDIR     12 // readdir(fd, struct sys_dirent *) -> 1, 0 after the last entry
#define SYS_KILL        13 // kill(pid, sig); pid < 0 means process group -pid, 0 our own group
#define SYS_SIGACTION   14 // sigaction(sig, const struct sys_sigaction *new or NULL, struct sys_sigaction *old or NULL)
#define SYS_GETPID      15 // getpid()
#define SYS_SETPGID     16 // setpgid(pid, pgid); 0 for either means the process's own pid
#define SYS_GETPGID     17 // getpgid(pid); 0 means the caller
#define SYS_TCSETPGRP   18 // tcsetpgrp(pgid): the console's foreground process group (gets Ctrl-C)
#define SYS_SIGPROCMASK 19 // sigprocmask(how, const uint64_t *set or NULL, uint64_t *old or NULL)
#define SYS_SIGRETURN   20 // sigreturn(): only from the restorer a handler returns to
#define SYS_MMAP        21 // mmap(addr, len, prot, flags, fd, offset) -> address; anonymous, a file copied in (MAP_PRIVATE, or MAP_SHARED read-only), or SYS_SHM memory (MAP_SHARED)
#define SYS_MUNMAP      22 // munmap(addr, len)
#define SYS_BRK         23 // brk(addr) -> the new break; brk(0) reports it
#define SYS_SET_FS_BASE 24 // set_fs_base(addr): the thread pointer (TLS)
#define SYS_SEEK        25 // seek(fd, offset, whence) -> new offset; directories count entries
#define SYS_STAT        26 // stat(path, struct sys_stat *)
#define SYS_CLOCK_GET   27 // clock_get(clock) -> nanoseconds
#define SYS_GETPPID     28 // getppid() -> parent pid, 0 if none
#define SYS_DUP         29 // dup(fd) -> lowest free fd
#define SYS_TCGETPGRP   30 // tcgetpgrp() -> the console's foreground process group
#define SYS_REBOOT      31 // reboot(RB_POWER_OFF or RB_AUTOBOOT); root only; returns only on failure
#define SYS_MKDIR       32 // mkdir(path, mode): mode & ~umask
#define SYS_UNLINK      33 // unlink(path, flags): a file, or with AT_REMOVEDIR an empty directory
#define SYS_FTRUNCATE   34 // ftruncate(fd, size); fd must be open for writing
// Sockets: AF_INET only, SOCK_STREAM (TCP), SOCK_DGRAM (UDP) or SOCK_RAW (IP, e.g. ICMP for ping).
// Addresses are struct sys_sockaddr_in; addrlen pointers are uint32_t * (Linux's socklen_t):
// in, the buffer's size; out, the address's size. read and write work on connected sockets.
#define SYS_SOCKET      35 // socket(domain, type | SYS_SOCK_NONBLOCK | SYS_SOCK_CLOEXEC, protocol) -> fd; SOCK_RAW: root only
#define SYS_CONNECT     36 // connect(fd, addr, addrlen)
#define SYS_BIND        37 // bind(fd, addr, addrlen)
#define SYS_LISTEN      38 // listen(fd, backlog)
#define SYS_ACCEPT      39 // accept(fd, addr or NULL, addrlen or NULL) -> fd of the new connection
#define SYS_SENDTO      40 // sendto(fd, buf, len, flags, addr or NULL, addrlen) -> bytes sent
#define SYS_RECVFROM    41 // recvfrom(fd, buf, len, flags, addr or NULL, addrlen or NULL) -> bytes, 0 at end of stream
#define SYS_SHUTDOWN    42 // shutdown(fd, how): 0 reading, 1 writing, 2 both
#define SYS_GETSOCKNAME 43 // getsockname(fd, addr, addrlen)
#define SYS_GETPEERNAME 44 // getpeername(fd, addr, addrlen)
#define SYS_POLL        45 // poll(struct sys_pollfd *, n <= 64, timeout ms or -1) -> entries with revents
// Users: 0 is root. Ids are 32-bit; -1 (UINT32_MAX) is never one.
#define SYS_GETUID      46 // getuid() -> real user id
#define SYS_GETEUID     47 // geteuid() -> effective user id (what permissions are checked against)
#define SYS_GETGID      48 // getgid() -> real group id
#define SYS_GETEGID     49 // getegid() -> effective group id
#define SYS_SETUID      50 // setuid(uid): root sets real, effective and saved; others only effective, to real or saved
#define SYS_SETGID      51 // setgid(gid): the same for groups (root: effective user id 0)
#define SYS_CHMOD       52 // chmod(path, mode): the owner or root
#define SYS_CHOWN       53 // chown(path, uid, gid): root only; -1 keeps that id
#define SYS_UMASK       54 // umask(mask) -> the old mask
#define SYS_TTY_ECHO    55 // tty_echo(1 on, 0 off, -1 just ask) -> 1 if the console echoed typed keys before
#define SYS_MPROTECT    56 // mprotect(addr, len, prot): every page in the range must be mapped
// Paths may be relative to the working directory from here on (and in every call above).
#define SYS_CHDIR       57 // chdir(path): a directory the caller may search
#define SYS_GETCWD      58 // getcwd(buf, size) -> length with the NUL; -ERANGE if size is too small
#define SYS_RENAME      59 // rename(old, new): replaces new (a file with a file, an empty directory with a directory)
#define SYS_ACCESS      60 // access(path, R_OK | W_OK | X_OK or F_OK), checked with the real ids
#define SYS_FCNTL       61 // fcntl(fd, F_DUPFD / F_DUPFD_CLOEXEC / F_GETFD / F_SETFD / F_GETFL / F_SETFL, arg)
#define SYS_PREAD       62 // pread(fd, buf, len, offset): a file; the fd's offset stays
#define SYS_PWRITE      63 // pwrite(fd, buf, len, offset)
#define SYS_GETRANDOM   64 // getrandom(buf, len): len random bytes (RDRAND), returns len
#define SYS_SHM         65 // shm(size) -> fd of new zeroed shared memory (<= 64 MiB) for mmap(MAP_SHARED); fstat gives its size

#define SYS_STAT_FILE       1
#define SYS_STAT_DIR        2
#define SYS_STAT_TTY        3
#define SYS_STAT_PIPE_READ  4
#define SYS_STAT_PIPE_WRITE 5
#define SYS_STAT_CHR        6 // a device in /dev other than the tty
#define SYS_STAT_SOCKET     7
#define SYS_STAT_SHM        8 // from SYS_SHM

// /dev/input's events (struct sys_input_event): Linux's values
#define SYS_EV_SYN     0
#define SYS_EV_KEY     1 // code: a Linux key code (KEY_*) or button; value 1 pressed, 0 released
#define SYS_EV_REL     2 // code: SYS_REL_*; value: how far
#define SYS_REL_X      0
#define SYS_REL_Y      1
#define SYS_EV_ABS     3 // code: SYS_ABS_*; value: where, in screen pixels (Linux: device units)
#define SYS_ABS_X      0
#define SYS_ABS_Y      1
#define SYS_BTN_LEFT   0x110
#define SYS_BTN_RIGHT  0x111
#define SYS_BTN_MIDDLE 0x112

// Linux's values, named with SYS_ because lwIP's headers use the plain names for other values
#define SYS_AF_INET       2
#define SYS_SOCK_NONBLOCK 0x800
#define SYS_SOCK_CLOEXEC  0x80000
#define SYS_MSG_PEEK      0x2
#define SYS_MSG_DONTWAIT  0x40
#define SYS_MSG_NOSIGNAL  0x4000
#define SYS_POLLIN        0x1
#define SYS_POLLOUT       0x4
#define SYS_POLLERR       0x8
#define SYS_POLLHUP       0x10
#define SYS_POLLNVAL      0x20

// The constants below have the Linux values, so a libc for Linux (mlibc's abi-bits) agrees
// with them; it defines them itself (define VELOS_LIBC before including this).
#ifndef VELOS_LIBC
// wait status, as on Linux: exit code << 8, or the number of the signal that killed it
#define W_EXITCODE(code) (((code) & 0xFF) << 8)
#define W_SIGNALED(sig)  ((sig) & 0x7F)

#define EPERM   1
#define ENOENT  2
#define ESRCH   3
#define EINTR   4
#define EIO     5
#define ENXIO   6
#define E2BIG   7
#define ENOEXEC 8
#define EBADF   9
#define ECHILD  10
#define EAGAIN  11
#define ENOMEM  12
#define EACCES  13
#define EFAULT  14
#define EBUSY   16
#define EEXIST  17
#define EXDEV   18
#define ENODEV  19
#define ENOTDIR 20
#define EISDIR  21
#define EINVAL  22
#define EMFILE  24
#define ENOTTY  25
#define EFBIG   27
#define ENOSPC  28
#define EROFS   30
#define ESPIPE  29
#define EPIPE   32
#define ENAMETOOLONG 36
#define ENOSYS  38
#define ERANGE  34
#define ENOTEMPTY 39
#define ENOTSOCK 88
#define EAFNOSUPPORT 97

#define SIGILL  4
#define SIGFPE  8
#define SIGINT  2
#define SIGKILL 9
#define SIGSEGV 11
#define SIGPIPE 13
#define SIGCHLD 17
#define SIGSTOP 19
#define NSIG    64 // signals 1-63 (bit n of a 64-bit mask is signal n); 32 and up are the real-time ones

#define SIG_DFL 0
#define SIG_IGN 1
#define SA_SIGINFO   0x4
#define SA_RESTORER  0x04000000
#define SA_NODEFER   0x40000000
#define SA_RESETHAND 0x80000000
#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

#define WNOHANG 1
#define O_RDONLY    0
#define O_WRONLY    1
#define O_RDWR      2
#define O_ACCMODE   3
#define O_CREAT     0x40
#define O_EXCL      0x80
#define O_TRUNC     0x200
#define O_APPEND    0x400
#define O_DIRECTORY 0x10000
#define O_NONBLOCK  0x800
#define O_CLOEXEC   0x80000
#define F_DUPFD 0
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define F_DUPFD_CLOEXEC 1030
#define FD_CLOEXEC 1
#define AT_REMOVEDIR 0x200
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define PROT_READ  1
#define PROT_WRITE 2
#define PROT_EXEC  4
#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20
#define MAP_NORESERVE 0x4000
#define MAP_POPULATE  0x8000
#define MAP_STACK     0x20000

#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1

#define RB_AUTOBOOT  0x01234567
#define RB_POWER_OFF 0x4321fedc
#endif

#ifndef __ASSEMBLER__
#include <stdint.h>

struct sys_stat {
    uint32_t type;  // SYS_STAT_*
    uint64_t size;  // bytes, for files
    uint32_t mode;  // permission bits (07777)
    uint32_t uid, gid;
    uint32_t dev, nlink; // (dev, ino) names the file
    uint64_t ino;
    int64_t atime, mtime, ctime; // seconds since 1970
};

struct sys_dirent {
    char name[256];
    uint32_t type;  // SYS_STAT_FILE, SYS_STAT_DIR or SYS_STAT_CHR
};

// bit n of a mask is signal n
struct sys_sigaction {
    uint64_t handler;  // SIG_DFL, SIG_IGN or a function: void (int sig, siginfo *, void *)
    uint64_t mask;     // also blocked while the handler runs
    uint64_t flags;    // SA_*; a handler needs SA_RESTORER
    uint64_t restorer; // the handler returns here; it must make the SYS_SIGRETURN call
};

// Linux's struct sockaddr_in; port and addr in network byte order
struct sys_sockaddr_in {
    uint16_t family;    // SYS_AF_INET
    uint16_t port;
    uint32_t addr;
    uint8_t zero[8];
};

// Linux's struct pollfd; events are SYS_POLLIN and SYS_POLLOUT
struct sys_pollfd {
    int32_t fd;         // < 0: skipped
    int16_t events, revents;
};

// Linux's struct input_event (time since boot)
struct sys_input_event {
    int64_t sec, usec;
    uint16_t type, code; // SYS_EV_*
    int32_t value;
};

// what the second handler argument points at (the start of Linux's siginfo_t)
struct sys_siginfo {
    int32_t signo, err, code;
    int32_t pad[29];
};

#ifndef VELOS_LIBC
void syscall_init(void); // kernel only
#endif
#endif
