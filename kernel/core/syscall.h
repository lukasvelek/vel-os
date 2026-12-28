#pragma once
// The system call ABI, shared with user space (the mlibc sysdeps in user/mlibc). Number in rax,
// arguments in rdi, rsi, rdx, r10, r8, r9; result in rax. Errors come back as -errno
// (Linux numbers). Every pointer argument is checked; a bad one gives -EFAULT.

#define SYS_EXIT        0  // exit(status): ends every thread of the process (exit_group)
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
#define SYS_MMAP        21 // mmap(addr, len, prot, flags, fd, offset) -> address; anonymous, a file's page cache pages (MAP_PRIVATE copy-on-write, or MAP_SHARED: written back at munmap and exit), or SYS_SHM memory (MAP_SHARED)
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
#define SYS_FCNTL       61 // fcntl(fd, F_DUPFD / F_DUPFD_CLOEXEC / F_GETFD / F_SETFD / F_GETFL / F_SETFL / F_GETLK / F_SETLK / F_SETLKW, arg)
#define SYS_PREAD       62 // pread(fd, buf, len, offset): a file; the fd's offset stays
#define SYS_PWRITE      63 // pwrite(fd, buf, len, offset)
#define SYS_GETRANDOM   64 // getrandom(buf, len): len random bytes (RDRAND), returns len
#define SYS_SHM         65 // shm(size) -> fd of new zeroed shared memory (<= 64 MiB) for mmap(MAP_SHARED); fstat gives its size
// Threads (M26b). A process's threads share everything but their registers, signal mask and tid.
#define SYS_CLONE       66 // clone(stack, tls) -> tid of a new thread, which returns 0 with rsp = stack and fs base = tls
#define SYS_THREAD_EXIT 67 // thread_exit(): ends the calling thread; the last one's ends the process with status 0
#define SYS_FUTEX       68 // futex(uint32_t *addr, op, val, timeout ns or UINT64_MAX): see SYS_FUTEX_*
#define SYS_GETTID      69 // gettid() -> the calling thread's id; the first thread's is the pid
#define SYS_TGKILL      70 // tgkill(pid, tid, sig): sig to one thread; pid -1: of whichever process it is
#define SYS_FUTEX_WAIT  0  // sleeps while *addr == val, until a wake, the timeout (-ETIMEDOUT) or a signal (-EINTR); -EAGAIN if *addr != val. May return 0 early
#define SYS_FUTEX_WAKE  1  // wakes the threads sleeping on addr (any process: shared memory works), up to val -> 0
// Links (M26c). Every lookup follows symlinks (8 at most in one path), except lstat's, readlink's
// and the last name of unlink, rename, link and symlink.
#define SYS_SYMLINK     71 // symlink(target, path): path becomes a symlink holding target, as given
#define SYS_LINK        72 // link(old, new): new names old's file too (not a directory; one filesystem)
#define SYS_READLINK    73 // readlink(path, buf, size) -> bytes of the target put in buf (no NUL); -EINVAL if path is no symlink
#define SYS_LSTAT       74 // lstat(path, struct sys_stat *): a symlink itself (SYS_STAT_LINK)
#define SYS_SYNC        75 // sync(): every write so far is on its disk when this returns (the block cache writes back)
// Terminals (M26d)
#define SYS_IOCTL       77 // ioctl(fd, request, arg): terminals (SYS_TC*, SYS_TIOC*, SYS_FIONREAD) and /dev/input (SYS_EVIOCGABS); -ENOTTY otherwise
#define SYS_SETSID      78 // setsid() -> the new session (the caller's pid), with no controlling terminal; -EPERM for a group leader
#define SYS_GETSID      79 // getsid(pid) -> its session; 0 means the caller
#define SYS_SOCKETPAIR  80 // socketpair(SYS_AF_UNIX, type, protocol, int fds[2])
#define SYS_SENDMSG     81 // sendmsg(fd, struct sys_msghdr *, flags) -> bytes sent; AF_UNIX: files with SYS_SCM_RIGHTS
#define SYS_RECVMSG     82 // recvmsg(fd, struct sys_msghdr *, flags) -> bytes; msg_controllen and msg_flags back
#define SYS_CLOCK_SET   83 // clock_set(CLOCK_REALTIME, nanoseconds since 1970): root only
#define SYS_EPOLL_CREATE 84 // epoll_create(flags): fd of a new epoll file (M30b)
#define SYS_EPOLL_CTL   85 // epoll_ctl(epfd, SYS_EPOLL_ADD / _DEL / _MOD, fd, struct sys_epoll_event *)
#define SYS_EPOLL_WAIT  86 // epoll_wait(epfd, struct sys_epoll_event *out, max, timeout ms or -1) -> entries; level-triggered
#define SYS_EVENTFD     87 // eventfd(initial, flags: SYS_SOCK_NONBLOCK | SYS_SOCK_CLOEXEC) -> fd; reads and writes are 8 bytes
#define SYS_SETSOCKOPT  88 // setsockopt(fd, level, name, value, len): Linux's numbers, int values
#define SYS_GETSOCKOPT  89 // getsockopt(fd, level, name, value, int *len)
#define SYS_ACCEPT4     90 // accept4(fd, addr or NULL, addrlen or NULL, flags: SYS_SOCK_NONBLOCK | SYS_SOCK_CLOEXEC)
#define SYS_SETEUID     91 // seteuid(uid): the effective user id; root: any, others: the real or saved one
#define SYS_SETEGID     92 // setegid(gid): the same for the group
#define SYS_SETGROUPS   93 // setgroups(n <= SYS_NGROUPS, const uint32_t *gids): the supplementary groups; root only
#define SYS_GETGROUPS   94 // getgroups(n, uint32_t *gids) -> how many there are (n 0: just count); -EINVAL if n is too small
#define SYS_NGROUPS     32
// System V shared memory (M45b); flags and commands are Linux's (IPC_CREAT, IPC_EXCL, SHM_RDONLY, IPC_RMID...)
#define SYS_SHMGET      95 // shmget(key, size, flags) -> id; key 0 (IPC_PRIVATE) is always a new segment
#define SYS_SHMAT       96 // shmat(id, addr or 0, flags) -> the address
#define SYS_SHMDT       97 // shmdt(addr): the attachment that starts at addr
#define SYS_SHMCTL      98 // shmctl(id, IPC_STAT / IPC_SET / IPC_RMID, struct sys_shmid_ds *)
#define SYS_UTIMENS    102 // utimens(path, atime, mtime): seconds, or SYS_UTIME_NOW / SYS_UTIME_OMIT (M37f); the owner or root
#define SYS_UTIME_NOW  (-1)
// inotify (M50a's, pulled forward): Linux's masks and struct inotify_event
#define SYS_INOTIFY_INIT 103 // inotify_init(flags: SYS_SOCK_NONBLOCK, SYS_SOCK_CLOEXEC) -> fd
#define SYS_INOTIFY_ADD  104 // inotify_add(fd, path, mask) -> watch descriptor
#define SYS_INOTIFY_RM   105 // inotify_rm(fd, wd)
// namespaces (M38b), for sandboxes; root, or after no_new_privs. Linux's flag values
#define SYS_UNSHARE     106 // unshare(SYS_CLONE_NEWNS | SYS_CLONE_NEWPID | SYS_CLONE_NEWNET): the caller and its new children
#define SYS_CLONE_NEWNS  0x00020000 // its own root: pivot_root may follow
#define SYS_CLONE_NEWPID 0x20000000 // sees and signals only its own pid namespace (/proc, kill)
#define SYS_CLONE_NEWNET 0x40000000 // no network: AF_INET and AF_INET6 sockets are refused (AF_UNIX stays)
#define SYS_PIVOT_ROOT  107 // pivot_root(dir, flags): dir becomes "/" (after SYS_CLONE_NEWNS; the working directory moves to it)
#define SYS_ROOT_RDONLY  1  // pivot_root's flag: nothing under the new root may be changed (EROFS)
// login sessions (M55a): a login's processes share an id they inherit across fork and cannot leave (setsid keeps it),
// so log out can end every one of them. Root only
#define SYS_LOGIN       108 // login(op, id, sig)
#define SYS_LOGIN_NEW    0  // -> a new id, nobody's yet
#define SYS_LOGIN_JOIN   1  // the caller (and so its children) belongs to id
#define SYS_LOGIN_KILL   2  // sig to every process of id but the caller
#define SYS_UTIME_OMIT (-2)
#define SYS_MOUNT       110 // mount(device, directory): "/dev/vdb1", its filesystem found out (ext2 to 4, FAT32, exFAT); root only (M59a)
#define SYS_UMOUNT      111 // umount(directory): -EBUSY while anything in it is in use
#define SYS_SWAP        112 // swap(device or NULL): on it, or with NULL off (everything comes back first); root only (M65)
#define SYS_RLIMIT      113 // rlimit(resource, const uint64_t new[2] or NULL, uint64_t old[2] or NULL): the soft and the hard limit
#define SYS_RLIMIT_CORE   4 // bytes of core dump: 0, none, unless the user says otherwise (coredump.c)
#define SYS_RLIMIT_NPROC  6 // processes of the user; root has no such limit (Linux's numbers)
#define SYS_RLIMIT_NOFILE 7 // file descriptors: 1024 unless root says otherwise, at most 65536
#define SYS_RLIMIT_MEMLOCK 8 // bytes a process may lock; root has no such limit
#define SYS_RLIMIT_AS     9 // bytes of address space, checked by mmap and brk
// extended attributes (M54b) of path, or with path NULL of the open file fd. flags: 0x100 a symlink itself
#define SYS_GETXATTR    117 // getxattr(path, fd, name, value, size, flags) -> its length (size 0: only that); name NULL: their names
#define SYS_SETXATTR    118 // setxattr(path, fd, name, value, size, flags): XATTR_CREATE 1, XATTR_REPLACE 2; 0x200 removes it
#define SYS_MLOCK       116 // mlock(addr, len, how): how 0 munlock, 1 mlock; 2 is mlockall(addr = the MCL_ flags, 0: munlockall)
#define SYS_MACHINE     114 // machine(what) -> 0: processors, 1: pages of memory, 2: free ones
// the firmware's (UEFI's) variables, for its boot menu (M61a); root only, -ENODEV when it did not start this machine
#define SYS_EFIVAR      119 // efivar(op, struct sys_efivar *) -> get: the length
// file permissions (M54c), once per process, inherited and never taken back: what is in the first nclosed directories does not exist
// for it and its children, but for the paths in them (and all below) that follow: nread to look at and run, nopen to change as well.
// Paths that are not there are left out
#define SYS_PATHS       120 // paths(const struct sys_paths *): after no_new_privs, or root
#define SYS_PATHS_ADD   121 // paths_add(fd): what fd has open (somebody outside sent it) may be opened by its path too
#define SYS_EFIVAR_GET    0
#define SYS_EFIVAR_SET    1 // size 0 deletes it
#define SYS_EFIVAR_NEXT   2 // name and guid become the next variable's; name "" starts, -ENOENT ends
#define SYS_ITIMER      123 // itimer(new or NULL, old or NULL): setitimer(ITIMER_REAL), and getitimer with new NULL; struct itimerval's
#define SYS_CPU_TIME    124 // cpu_time(who): nanoseconds on a cpu; who 0: this process, -1: the children it waited for
#define SYS_PPOLL       125 // ppoll(fds, n, timeout ms, mask): poll with these signals blocked (bit n: signal n) while it waits
#define SYS_MSYNC       126 // msync(addr, len): what was written to a file shared in memory is in the file when this returns
#define SYS_SIGALTSTACK 127 // sigaltstack(const stack_t *new or NULL, stack_t *old or NULL): Linux's struct, one a thread
#define SYS_SIGWAIT     128 // sigwait(set, ns): takes a pending signal of set (bit n: signal n), blocked or not; waits ns at most, -1: for ever
#define SYS_TIMERFD     129 // timerfd(clock, flags: SYS_SOCK_NONBLOCK | SYS_SOCK_CLOEXEC) -> fd that polls readable when it ran out; 129 to 131 as Linux's
#define SYS_TIMERFD_SET 130 // timerfd_set(fd, flags (1: a point in time), const struct itimerspec *new, struct itimerspec *old or NULL)
#define SYS_TIMERFD_GET 131 // timerfd_get(fd, struct itimerspec *left)
#define SYS_STATFS      122 // statfs(path or NULL, fd, int64_t out[16]): Linux's struct statfs, how full the file system is
// resource groups (M60a): a set of processes with limits, and what it used. Root only, and not inside a container. The fd
// NEW and OPEN give is what holds the group; it stays while anybody has one or a process is in it
#define SYS_GROUP       132 // group(op, fd or pid, struct sys_group *, signal)
#define SYS_GROUP_NEW     0 // group(NEW, 0, limits) -> fd of a new group below the caller's; address 1: with a network address of its own
#define SYS_GROUP_OPEN    1 // group(OPEN, pid) -> fd of the group that process is in
#define SYS_GROUP_SET     2 // other limits
#define SYS_GROUP_GET     3 // limits and use
#define SYS_GROUP_JOIN    4 // the caller and its later children are in it; -EINVAL with more than one thread
#define SYS_GROUP_KILL    5 // the signal to every process in it (0: none)
// more directories at a place (M60a), root only; umount takes both off
#define SYS_BIND_DIR    133 // bind_dir(source, target): target (a file for a file) shows what source is
#define SYS_OVERLAY     134 // overlay("top:layer:...:base", target, flags): the directories laid over each other, changes go to top.
                            // A file .wh.NAME in one hides NAME of those below, .wh..wh..opq all they have there (as in OCI images)
#define SYS_FUSE_MOUNT  135 // fuse_mount(fd of /dev/fuse, target, type: "fuse" or "fuse.NAME", flags): the program answers for target (fs/fuse.h)
#define SYS_FUSE_OTHERS   1 // every user sees it (root only); else who mounted it alone, not even root
#define SYS_FUSE_MODES    2 // the kernel checks the files' permission bits; else the program does
#define SYS_OVERLAY_RDONLY 1 // top is a layer like the others: nothing can change
#define SYS_FLOCK       115 // flock(fd, LOCK_SH / LOCK_EX / LOCK_UN, | LOCK_NB): locks the whole file for this open of it
#define SYS_PTRACE      109 // ptrace(request, tid, addr, data): Linux's requests and structures; PEEK* store the word at data
#define SYS_FDPATH     101 // fdpath(fd, buf, size) -> length: the canonical path an open directory (M37f: or file) was opened by
                           // (the C library's openat, fstatat, fchdir ... build their paths from it); -ENOTDIR for others
// the sandbox (M38a)
#define SYS_NO_NEW_PRIVS 99 // no_new_privs(): from now on this process and its children run setuid and setgid programs with their own ids
#define SYS_FILTER      100 // filter(const struct sys_filter *): narrows the calls this process and its children may make;
                            // only after no_new_privs (or as root). Filters add up: each one installed must allow a call

#define SYS_FILTER_KILL        0 // the process dies of SIGSYS
#define SYS_FILTER_EPERM       1 // the call fails with EPERM
#define SYS_FILTER_OPEN_RDONLY 1 // open only reads: no O_WRONLY, O_RDWR, O_CREAT or O_TRUNC
#define SYS_FILTER_IOCTLS      2
#define SYS_EPOLL_ADD   1
#define SYS_EPOLL_DEL   2
#define SYS_EPOLL_MOD   3
#define SYS_PAGE_PHYS   76 // page_phys(addr) -> the physical address of the page at addr, read in first (root only: for make test)

#define SYS_STAT_FILE       1
#define SYS_STAT_DIR        2
#define SYS_STAT_TTY        3
#define SYS_STAT_PIPE_READ  4
#define SYS_STAT_PIPE_WRITE 5
#define SYS_STAT_CHR        6 // a device in /dev other than the tty
#define SYS_STAT_SOCKET     7
#define SYS_STAT_SHM        8 // from SYS_SHM
#define SYS_STAT_LINK       9 // a symlink (lstat, readdir)
#define SYS_STAT_EPOLL      10
#define SYS_STAT_EVENTFD    11
#define SYS_STAT_INOTIFY    12
#define SYS_STAT_BLK        13 // a disk or partition in /dev
#define SYS_BLKRRPART    0x125F     // on a disk: read its partition table again (root)
#define SYS_BLKFLSBUF    0x1261
#define SYS_BLKSSZGET    0x1268     // uint32_t *: bytes per sector
#define SYS_BLKGETSIZE64 0x80081272 // uint64_t *: bytes
#define SYS_CRYPT_OPEN   0x40405600 // const uint8_t [64], the volume key, on an encrypted partition: /dev/NAMEc is its plain text (M36g; root)
#define SYS_CRYPT_CLOSE  0x5601     // it is gone again; -EBUSY while mounted
#define SYS_MIRROR       0x40145603 // const struct sys_mirror *, on a disk or partition: RAID 1 (M51c; root)
#define SYS_BLKDISCARD   0x1277     // uint64_t[2] on a disk: these bytes (from, how many) hold nothing any more (M59b); root
#define SYS_FITRIM       0xC0185879 // uint64_t[3] on a file or directory: start, length (then: how many bytes) and shortest run; tells the disk what is free on that filesystem; root
#define SYS_FIEMAP       0xC020660B // struct fiemap * (Linux's) on a file: where it is on the disk
#define SYS_DISK_HEALTH  0x80805602 // struct sys_disk_health * on a disk: what it says of itself (S.M.A.R.T.); root, -ENOTTY if it says nothing

// ioctl requests, Linux's numbers. arg is a pointer unless said otherwise
#define SYS_TCGETS      0x5401     // struct sys_termios *
#define SYS_TCSETS      0x5402
#define SYS_TCSETSW     0x5403     // the same: output is never queued
#define SYS_TCSETSF     0x5404     // and drops unread input
// Linux programs' (M50a): Linux's own struct termios (19 control characters), with the speeds after it in the 2s
#define SYS_LINUX_TCGETS 0x15401
#define SYS_LINUX_TCSETS 0x15402
#define SYS_LINUX_TCSETSW 0x15403
#define SYS_LINUX_TCSETSF 0x15404
#define SYS_TCFLSH      0x540B     // a value: 0 input, 1 output, 2 both
#define SYS_TIOCSCTTY   0x540E     // a value: the caller (a session leader) takes it as controlling terminal; 1: from another session (root)
#define SYS_TIOCGPGRP   0x540F     // int32_t *: the foreground process group (gets Ctrl-C)
#define SYS_TIOCSPGRP   0x5410     // int32_t *: only on the caller's controlling terminal
#define SYS_TAP_NET    0x5480     // on /dev/tap (M56): -> N of its network 10.77.N.0/24
#define SYS_TIOCGWINSZ  0x5413     // struct sys_winsize *
#define SYS_TIOCSWINSZ  0x5414     // struct sys_winsize *; the foreground group gets SIGWINCH if it changed
#define SYS_FIONREAD    0x541B     // int32_t *: bytes ready to read
#define SYS_TIOCNOTTY   0x5422     // give up the controlling terminal (a session leader's ends the session's hold)
#define SYS_TIOCGPTN    0x80045430 // uint32_t *: a pty's number N (/dev/pts/N); on the master, and the slave too
#define SYS_TIOCSPTLCK  0x40045431 // int32_t *: 0 unlocks the slave (unlockpt)
#define SYS_EVIOCGABS(axis) (0x80184540 + (axis)) // struct sys_input_absinfo *: /dev/input's pointer range; axis 0 x, 1 y

// struct sys_termios flags and c_cc indices: Linux's
#define SYS_ICRNL   0000400
#define SYS_IXON    0002000
#define SYS_OPOST   0000001
#define SYS_ONLCR   0000004
#define SYS_B38400  0000017
#define SYS_CS8     0000060
#define SYS_CREAD   0000200
#define SYS_ISIG    0000001
#define SYS_ICANON  0000002
#define SYS_ECHO    0000010
#define SYS_ECHOE   0000020
#define SYS_ECHOK   0000040
#define SYS_NOFLSH  0000200
#define SYS_ECHOCTL 0001000
#define SYS_IEXTEN  0100000
#define SYS_VINTR   0
#define SYS_VQUIT   1
#define SYS_VERASE  2
#define SYS_VKILL   3
#define SYS_VEOF    4
#define SYS_VTIME   5
#define SYS_VMIN    6
#define SYS_VSUSP   10
#define SYS_NCCS    32

// /dev/input's events (struct sys_input_event): Linux's values
#define SYS_EV_SYN     0
#define SYS_EV_KEY     1 // code: a Linux key code (KEY_*) or button; value 1 pressed, 0 released
#define SYS_EV_REL     2 // code: SYS_REL_*; value: how far
#define SYS_REL_X      0
#define SYS_REL_Y      1
#define SYS_REL_WHEEL  8 // value: notches, positive away from the user (up)
#define SYS_EV_ABS     3 // code: SYS_ABS_*; value: where, in screen pixels (Linux: device units)
#define SYS_ABS_X      0
#define SYS_ABS_Y      1
#define SYS_BTN_LEFT   0x110
#define SYS_BTN_RIGHT  0x111
#define SYS_BTN_MIDDLE 0x112

// Linux's values, named with SYS_ because lwIP's headers use the plain names for other values
#define SYS_AF_UNIX       1
#define SYS_AF_INET       2
#define SYS_AF_INET6      10
#define SYS_SOL_SOCKET    1
#define SYS_SCM_RIGHTS    1
#define SYS_MSG_CTRUNC    0x8
#define SYS_MSG_TRUNC     0x20
#define SYS_MSG_CMSG_CLOEXEC 0x40000000
#define SYS_SOCK_STREAM   1
#define SYS_SOCK_DGRAM    2
#define SYS_SOCK_SEQPACKET 5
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
#define W_STOPCODE(sig)  (((sig) << 8) | 0x7F) // stopped by sig (WUNTRACED)
#define W_CONTINUED      0xFFFF                // continued by SIGCONT (WCONTINUED)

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
#define ETXTBSY 26
#define EFBIG   27
#define ENOSPC  28
#define EROFS   30
#define EMLINK  31
#define ESPIPE  29
#define EPIPE   32
#define EDEADLK 35
#define ENAMETOOLONG 36
#define ENOSYS  38
#define ERANGE  34
#define ENODATA 61
#define ENOTEMPTY 39
#define ELOOP   40
#define ENOTSOCK 88
#define EMSGSIZE 90
#define EPROTONOSUPPORT 93
#define ENOPROTOOPT 92 // no such socket option
#define EOPNOTSUPP 95
#define EAFNOSUPPORT 97
#define EADDRINUSE 98
#define EISCONN 106
#define ENOTCONN 107
#define ETOOMANYREFS 109
#define ECONNREFUSED 111
#define ETIMEDOUT 110

#define SIGHUP  1
#define SIGQUIT 3
#define SIGWINCH 28
#define SIGILL  4
#define SIGFPE  8
#define SIGINT  2
#define SIGKILL 9
#define SIGSEGV 11
#define SIGPIPE 13
#define SIGALRM  14
#define SIGCHLD 17
#define SIGSTOP 19
#define SIGTRAP 5
#define SIGABRT 6
#define SIGBUS  7
#define SIGCONT 18
#define SIGTSTP 20
#define SIGTTIN 21
#define SIGTTOU 22
#define SIGURG  23
#define SIGSYS  31
#define NSIG    64 // signals 1-63 (bit n of a 64-bit mask is signal n); 32 and up are the real-time ones

#define SIG_DFL 0
#define SIG_IGN 1
#define SA_NOCLDSTOP 0x1
#define SA_SIGINFO   0x4
#define SA_ONSTACK   0x08000000 // on the alternate stack; only Linux programs can set one so far (M50a)
#define SS_DISABLE   2
#define SA_RESTORER  0x04000000
#define SA_RESTART   0x10000000 // read, write, waitpid, open, accept, recv/send, ioctl and lock waits go on after the handler
#define SA_NODEFER   0x40000000
#define SA_RESETHAND 0x80000000
#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

#define WNOHANG 1
#define WUNTRACED 2
#define WCONTINUED 8
#define WNOWAIT 0x1000000 // the child stays to be waited for
#define O_RDONLY    0
#define O_WRONLY    1
#define O_RDWR      2
#define O_ACCMODE   3
#define O_CREAT     0x40
#define O_EXCL      0x80
#define O_TRUNC     0x200
#define O_APPEND    0x400
#define O_NOCTTY    0x100
#define O_NONBLOCK  0x800
#define O_CLOEXEC   0x80000
#ifdef __aarch64__ // Linux has other values there
#define O_DIRECTORY 0x4000
#define O_NOFOLLOW  0x8000 // -ELOOP if the last name is a symlink
#else
#define O_DIRECTORY 0x10000
#define O_NOFOLLOW  0x20000
#endif
#define F_DUPFD 0
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define F_DUPFD_CLOEXEC 1030
#define F_GETLK  5 // record locks: arg is a struct sys_flock *
#define F_SETLK  6
#define F_SETLKW 7
#define F_RDLCK  0
#define F_WRLCK  1
#define F_UNLCK  2
#define LOCK_SH  1 // flock
#define LOCK_EX  2
#define LOCK_NB  4
#define LOCK_UN  8
#define IPC_PRIVATE 0
#define IPC_CREAT  01000
#define IPC_EXCL   02000
#define IPC_RMID   0
#define IPC_SET    1
#define IPC_STAT   2
#define SHM_RDONLY 010000
#define SHM_RND    020000
#define FD_CLOEXEC 1
#define AT_REMOVEDIR 0x200
#define AT_FDCWD (-100)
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

enum { SYS_MIRROR_CREATE = 1, // this disk and `name` become a mirror, their contents are lost; returns N of /dev/mdN
       SYS_MIRROR_START,      // on any disk: starts what is stopped and complete
       SYS_MIRROR_ADD,        // on mdN: `name` gets a copy in the place of the lost one
       SYS_MIRROR_REMOVE,     // on mdN: goes on without `name`
       SYS_MIRROR_STOP };     // on mdN: -EBUSY while mounted
struct sys_mirror {
    uint32_t op;
    char name[16]; // "vdb1"
};

struct sys_disk_health { // SYS_DISK_HEALTH, 128 bytes. All ones (-1): the disk doesn't say
    char model[41], serial[21];
    uint8_t failing;        // 1: the disk expects to fail, copy what is on it
    uint8_t wear;           // per cent of a solid state disk's life used
    int32_t celsius;
    uint32_t pad;
    uint64_t hours;         // switched on
    uint64_t bad_sectors;   // replaced or waiting for it (NVMe: errors of the medium)
    uint64_t written_mib;
    uint64_t reserved[4];
};
struct sys_paths { uint32_t nclosed, nread, nopen, pad; const char *path[32]; }; // SYS_PATHS
struct sys_efivar { char name[64]; uint8_t guid[16]; uint32_t attrs, size; uint64_t data; }; // SYS_EFIVAR
// SYS_FILTER's allow-list. exit, thread_exit and sigreturn are always allowed
struct sys_group { // SYS_GROUP
    uint64_t memory_max;  // bytes, 0: no limit; past it the group's biggest process is killed
    uint64_t tasks_max;   // processes and threads, 0: no limit
    uint64_t cpu_max;     // thousandths of one processor, 0: no limit
    uint64_t weight;      // its share when processors are short, 1 to 10000; 0: 100, as the rest of the system
    uint64_t disk_max;    // bytes a second read and written, 0: no limit
    uint64_t address;     // NEW: 1 for its own; GET: the IPv4 address (network order) or 0
    uint64_t memory, tasks, cpu_ns, disk, killed; // GET: use so far; killed: processes that ended for memory
};

struct sys_filter {
    uint64_t allow[2];          // bit n: system call n allowed
    uint32_t action;            // SYS_FILTER_KILL or SYS_FILTER_EPERM: what a call not allowed gets
    uint32_t rules;             // SYS_FILTER_OPEN_RDONLY, SYS_FILTER_IOCTLS
    uint32_t nioctl;
    uint32_t ioctl[16];         // with SYS_FILTER_IOCTLS: the ioctl requests allowed (no others)
};

struct sys_stat {
    uint32_t type;  // SYS_STAT_*
    uint64_t size;  // bytes, for files
    uint32_t mode;  // permission bits (07777)
    uint32_t uid, gid;
    uint32_t dev, nlink; // (dev, ino) names the file
    uint64_t ino;
    int64_t atime, mtime, ctime; // seconds since 1970
};

// mlibc's struct termios without the speeds (sysdeps.cpp copies the fields)
struct sys_termios {
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t line;
    uint8_t cc[SYS_NCCS];
};

struct sys_winsize { // Linux's struct winsize
    uint16_t rows, cols, xpixel, ypixel;
};

struct sys_input_absinfo { // Linux's struct input_absinfo
    int32_t value, minimum, maximum, fuzz, flat, resolution;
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

// Linux's struct sockaddr_in6; port in network byte order
struct sys_sockaddr_in6 {
    uint16_t family;    // SYS_AF_INET6
    uint16_t port;
    uint32_t flowinfo;
    uint8_t addr[16];
    uint32_t scope_id;  // the interface of a link-local address (lwIP's zone: the netif number + 1)
};

// an address of either family; sys_sockaddr_size says how much of it is used
union sys_sockaddr {
    uint16_t family;
    struct sys_sockaddr_in in;
    struct sys_sockaddr_in6 in6;
};

static inline uint32_t sys_sockaddr_size(const union sys_sockaddr *a)
{
    return a->family == SYS_AF_INET6 ? sizeof(a->in6) : sizeof(a->in);
}

// AF_UNIX's address: Linux's struct sockaddr_un
struct sys_sockaddr_un {
    uint16_t family;    // SYS_AF_UNIX
    char path[108];     // NUL-terminated, unless it fills the whole array
};

// Linux's struct msghdr and struct cmsghdr (x86-64 layout)
struct sys_iovec {
    uint64_t base, len;
};
struct sys_msghdr {
    uint64_t name;          // address (sendto's and recvfrom's), or 0
    uint32_t namelen, pad0;
    uint64_t iov;           // struct sys_iovec array
    uint32_t iovlen, pad1;
    uint64_t control;       // struct sys_cmsghdr records, each 8-byte aligned
    uint32_t controllen, pad2; // Linux: a size_t; mlibc's is 32 bits and padding it may leave unset
    int32_t flags;          // recvmsg: SYS_MSG_CTRUNC if files didn't fit
    uint32_t pad3;
};
struct sys_cmsghdr {
    uint32_t len, pad;      // the header and its data (as controllen: the low 32 bits)
    int32_t level;          // SYS_SOL_SOCKET
    int32_t type;           // SYS_SCM_RIGHTS: data is int fds[]
};

// Linux's struct pollfd; events are SYS_POLLIN and SYS_POLLOUT
struct sys_pollfd {
    int32_t fd;         // < 0: skipped
    int16_t events, revents;
};

// Linux's struct epoll_event (packed on x86_64 only): events are SYS_POLLIN, SYS_POLLOUT, SYS_POLLERR and SYS_POLLHUP
#ifdef __x86_64__
struct __attribute__((packed)) sys_epoll_event {
#else
struct sys_epoll_event {
#endif
    uint32_t events;
    uint64_t data;
};

// Linux's struct input_event (time since boot)
struct sys_input_event {
    int64_t sec, usec;
    uint16_t type, code; // SYS_EV_*
    int32_t value;
};

// what the second handler argument points at (the start of Linux's siginfo_t)
struct sys_siginfo {
    int32_t signo, err, code, pad0;
    uint64_t addr;      // si_addr: the faulting address (SIGSEGV, SIGBUS) or instruction (SIGILL, SIGFPE, SIGTRAP)
    int32_t pad[26];
};

// shmctl's IPC_STAT and IPC_SET: mlibc's struct shmid_ds (its struct ipc_perm, a 32-bit mode)
struct sys_shmid_ds {
    int32_t key;
    uint32_t uid, gid, cuid, cgid, mode;
    int32_t seq, pad0;
    uint64_t unused0[2];
    uint64_t segsz;
    int64_t atime, dtime, ctime;
    int32_t cpid, lpid;
    uint64_t nattch;     // shortcut: always 0, attachments are not counted
    uint64_t unused1[2];
};

// fcntl's record locks: Linux's struct flock on x86_64
struct sys_flock {
    int16_t type;   // F_RDLCK, F_WRLCK, F_UNLCK
    int16_t whence; // SEEK_SET, SEEK_CUR, SEEK_END
    int32_t pad0;
    int64_t start, len; // len 0: to the end of the file; negative: the bytes before start
    int32_t pid;    // F_GETLK: the owner of a lock in the way
    int32_t pad1;
};

#ifdef __aarch64__
// What a SA_SIGINFO handler's third argument points at: Linux's (and mlibc's) ucontext_t. sigreturn takes it back from here.
struct sys_ucontext {
    uint64_t flags, link;
    uint64_t stack_sp;
    int32_t stack_flags, pad0;
    uint64_t stack_size;
    uint64_t sigmask[16]; // only the first word counts
    uint64_t pad1;
    uint64_t fault_address, regs[31], sp, pc, pstate; // the machine context, 16-byte aligned
    uint64_t pad2;
    uint32_t fp_magic, fp_size, fpsr, fpcr; // Linux's struct fpsimd_context
    uint64_t vregs[64];
    uint8_t end[4096 - 528]; // zeros: no further contexts
};

// Linux's struct user_pt_regs
struct sys_user_regs {
    uint64_t regs[31], sp, pc, pstate;
};
#else
// What a SA_SIGINFO handler's third argument points at: Linux's (and mlibc's) ucontext_t on x86_64.
// The handler may change gregs and sigmask; sigreturn takes them from here.
struct sys_ucontext {
    uint64_t flags, link;
    uint64_t stack_sp;
    int32_t stack_flags, pad0;
    uint64_t stack_size;
    uint64_t gregs[23];  // REG_R8 0 .. REG_R15 7, RDI, RSI, RBP, RBX, RDX, RAX, RCX, RSP, RIP 16, EFL, CSGSFS, ERR, TRAPNO, OLDMASK, CR2
    uint64_t fpregs;     // points at the fxsave area of the frame
    uint64_t reserved1[8];
    uint64_t sigmask[16]; // mlibc's sigset_t is 1024 bits; only the first word counts
    uint8_t fpregs_mem[512];
    uint64_t ssp[4];
};

// Linux's struct user_regs_struct
struct sys_user_regs {
    uint64_t r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8, rax, rcx, rdx, rsi, rdi, orig_rax, rip, cs, eflags, rsp, ss;
    uint64_t fs_base, gs_base, ds, es, fs, gs;
};
#endif

#ifndef VELOS_LIBC
void syscall_init(void); // kernel only
#endif
#endif
