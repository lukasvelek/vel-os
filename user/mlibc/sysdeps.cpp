// mlibc's system layer for VEL OS: each sysdep turns a libc request into our system calls
// (kernel/core/syscall.h, installed as <velos/syscall.h>). mlibc's own headers use the Linux
// ABI (abis/linux), so errno, signal and flag numbers match the kernel's; only structures
// (stat, dirent, sigaction, signal masks) are translated here. Sysdeps return 0 or an errno.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <termios.h>
#include <bits/ensure.h>
#include <mlibc/all-sysdeps.hpp>

#define VELOS_LIBC
#include <velos/syscall.h>

#ifndef TIOCGPGRP // termios.h defines these only for some option sets; Linux values
#define TIOCGPGRP 0x540F
#define TIOCSPGRP 0x5410
#endif

namespace {

long syscall6(long n, long a = 0, long b = 0, long c = 0, long d = 0, long e = 0, long f = 0) {
	long ret;
	register long r10 asm("r10") = d;
	register long r8 asm("r8") = e;
	register long r9 asm("r9") = f;
	asm volatile("syscall"
		: "=a"(ret)
		: "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
		: "rcx", "r11", "memory");
	return ret;
}

template<typename... Args>
long sc(long n, Args... args) {
	return syscall6(n, (long)args...);
}

// a kernel result as a sysdep result: 0 or the positive errno
int err(long result) {
	return result < 0 ? (int)-result : 0;
}

// The kernel numbers signal masks by signal (bit n = signal n); Linux's sigset_t, which
// mlibc uses, has signal n at bit n - 1.
uint64_t to_kernel_mask(const sigset_t *set) {
	return (uint64_t)set->__sig[0] << 1;
}

void from_kernel_mask(uint64_t mask, sigset_t *set) {
	memset(set, 0, sizeof(*set));
	set->__sig[0] = mask >> 1;
}

void fill_stat(const struct sys_stat &st, struct stat *out) {
	memset(out, 0, sizeof(*out));
	switch (st.type) {
		case SYS_STAT_DIR:  out->st_mode = S_IFDIR; break;
		case SYS_STAT_TTY:
		case SYS_STAT_CHR:  out->st_mode = S_IFCHR; break;
		case SYS_STAT_FILE: out->st_mode = S_IFREG; break;
		case SYS_STAT_SOCKET: out->st_mode = S_IFSOCK; break;
		default:            out->st_mode = S_IFIFO; break;
	}
	out->st_mode |= st.mode;
	out->st_uid = st.uid;
	out->st_gid = st.gid;
	out->st_dev = st.dev;
	out->st_ino = st.ino;
	out->st_nlink = st.nlink;
	out->st_atim.tv_sec = st.atime;
	out->st_mtim.tv_sec = st.mtime;
	out->st_ctim.tv_sec = st.ctime;
	out->st_size = (off_t)st.size;
	out->st_blksize = 4096;
	out->st_blocks = (blkcnt_t)((st.size + 511) / 512);
}

} // namespace

extern "C" void __mlibc_signal_restore(void); // signal.S

namespace mlibc {

void Sysdeps<LibcLog>::operator()(const char *message) {
	sc(SYS_WRITE, 2, message, strlen(message));
	sc(SYS_WRITE, 2, "\n", 1);
}

void Sysdeps<LibcPanic>::operator()() {
	sysdep<LibcLog>("mlibc: panic");
	sc(SYS_EXIT, 127);
	__builtin_trap();
}

void Sysdeps<Exit>::operator()(int status) {
	sc(SYS_EXIT, status);
	__builtin_unreachable();
}

int Sysdeps<TcbSet>::operator()(void *pointer) {
	return err(sc(SYS_SET_FS_BASE, pointer));
}

// shortcut: processes have one thread, so nobody else can change *pointer or wake us; wait
// briefly and report a spurious wakeup. Add a real futex call with threads.
int Sysdeps<FutexWait>::operator()(int *pointer, int expected, const struct timespec *) {
	if (__atomic_load_n(pointer, __ATOMIC_ACQUIRE) != expected)
		return EAGAIN;
	sc(SYS_NANOSLEEP, 1000000, 0);
	return 0;
}

int Sysdeps<FutexWake>::operator()(int *, bool) {
	return 0;
}

int Sysdeps<AnonAllocate>::operator()(size_t size, void **pointer) {
	return sysdep<VmMap>(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, pointer);
}

int Sysdeps<AnonFree>::operator()(void *pointer, size_t size) {
	return sysdep<VmUnmap>(pointer, size);
}

int Sysdeps<VmMap>::operator()(void *hint, size_t size, int prot, int flags, int fd, off_t offset, void **window) {
	long r = sc(SYS_MMAP, hint, size, prot, flags, fd, offset);
	if (r < 0)
		return (int)-r;
	*window = (void *)r;
	return 0;
}

int Sysdeps<VmProtect>::operator()(void *pointer, size_t size, int prot) {
	return err(sc(SYS_MPROTECT, pointer, size, prot));
}

int Sysdeps<VmUnmap>::operator()(void *pointer, size_t size) {
	return err(sc(SYS_MUNMAP, pointer, size));
}

int Sysdeps<Open>::operator()(const char *path, int flags, mode_t mode, int *fd) {
	long r = sc(SYS_OPEN, path, flags, mode);
	if (r < 0)
		return (int)-r;
	*fd = (int)r;
	return 0;
}

int Sysdeps<Mkdir>::operator()(const char *path, mode_t mode) {
	return err(sc(SYS_MKDIR, path, mode));
}

int Sysdeps<Chmod>::operator()(const char *path, mode_t mode) {
	return err(sc(SYS_CHMOD, path, mode));
}

// shortcut: no symlinks yet, so AT_SYMLINK_NOFOLLOW changes nothing
int Sysdeps<Fchownat>::operator()(int dirfd, const char *path, uid_t uid, gid_t gid, int) {
	if (path[0] != '/' && dirfd != AT_FDCWD)
		return ENOSYS; // relative to a directory fd
	return err(sc(SYS_CHOWN, path, uid, gid));
}

int Sysdeps<Umask>::operator()(mode_t mode, mode_t *old) {
	*old = (mode_t)sc(SYS_UMASK, mode);
	return 0;
}

int Sysdeps<Rmdir>::operator()(const char *path) {
	return err(sc(SYS_UNLINK, path, AT_REMOVEDIR));
}

int Sysdeps<Unlinkat>::operator()(int dirfd, const char *path, int flags) {
	if (path[0] != '/' && dirfd != AT_FDCWD)
		return ENOSYS; // relative to a directory fd
	return err(sc(SYS_UNLINK, path, flags));
}

int Sysdeps<Ftruncate>::operator()(int fd, size_t size) {
	return err(sc(SYS_FTRUNCATE, fd, size));
}

// every write goes to the disk before it returns: nothing to flush
int Sysdeps<Fsync>::operator()(int fd) {
	struct sys_stat st;
	return err(sc(SYS_FSTAT, fd, &st));
}

int Sysdeps<OpenDir>::operator()(const char *path, int *handle) {
	int fd;
	if (int e = sysdep<Open>(path, O_RDONLY, 0, &fd))
		return e;
	struct sys_stat st;
	if (sc(SYS_FSTAT, fd, &st) < 0 || st.type != SYS_STAT_DIR) {
		sc(SYS_CLOSE, fd);
		return ENOTDIR;
	}
	*handle = fd;
	return 0;
}

// Fills buffer with struct dirent records, one kernel readdir call each.
int Sysdeps<ReadEntries>::operator()(int handle, void *buffer, size_t max_size, size_t *bytes_read) {
	size_t used = 0;
	while (max_size - used >= sizeof(struct dirent)) {
		struct sys_dirent d;
		long r = sc(SYS_READDIR, handle, &d);
		if (r < 0)
			return (int)-r;
		if (r == 0)
			break;

		auto ent = reinterpret_cast<struct dirent *>((char *)buffer + used);
		long index = sc(SYS_SEEK, handle, 0, SEEK_CUR); // the next entry's index
		ent->d_ino = (ino_t)index;
		ent->d_off = index;
		ent->d_reclen = sizeof(struct dirent);
		ent->d_type = d.type == SYS_STAT_DIR ? DT_DIR : d.type == SYS_STAT_CHR ? DT_CHR : DT_REG;
		memcpy(ent->d_name, d.name, sizeof(d.name));
		used += sizeof(struct dirent);
	}
	*bytes_read = used;
	return 0;
}

int Sysdeps<Read>::operator()(int fd, void *buf, size_t count, ssize_t *bytes_read) {
	long r = sc(SYS_READ, fd, buf, count);
	if (r < 0)
		return (int)-r;
	*bytes_read = r;
	return 0;
}

int Sysdeps<Write>::operator()(int fd, const void *buf, size_t count, ssize_t *bytes_written) {
	long r = sc(SYS_WRITE, fd, buf, count);
	if (r < 0)
		return (int)-r;
	*bytes_written = r;
	return 0;
}

int Sysdeps<Seek>::operator()(int fd, off_t offset, int whence, off_t *new_offset) {
	long r = sc(SYS_SEEK, fd, offset, whence);
	if (r < 0)
		return (int)-r;
	*new_offset = r;
	return 0;
}

int Sysdeps<Close>::operator()(int fd) {
	return err(sc(SYS_CLOSE, fd));
}

int Sysdeps<Stat>::operator()(fsfd_target target, int fd, const char *path, int, struct stat *out) {
	struct sys_stat st;
	long r;
	if (target == fsfd_target::fd || (target == fsfd_target::fd_path && path[0] == '\0'))
		r = sc(SYS_FSTAT, fd, &st);
	else if (path[0] == '/' || target == fsfd_target::path || fd == AT_FDCWD)
		r = sc(SYS_STAT, path, &st); // relative paths are the working directory's
	else
		return ENOSYS; // relative to a directory fd
	if (r < 0)
		return (int)-r;
	fill_stat(st, out);
	return 0;
}

int Sysdeps<Isatty>::operator()(int fd) {
	struct sys_stat st;
	long r = sc(SYS_FSTAT, fd, &st);
	if (r < 0)
		return (int)-r;
	return st.type == SYS_STAT_TTY ? 0 : ENOTTY;
}

// the console is VEL OS's only terminal (GNU make asks, for MAKE_TERMOUT)
int Sysdeps<Ttyname>::operator()(int fd, char *buf, size_t size) {
	if (int e = sysdep<Isatty>(fd))
		return e;
	if (size < sizeof("/dev/tty"))
		return ERANGE;
	memcpy(buf, "/dev/tty", sizeof("/dev/tty"));
	return 0;
}

// shortcut: only the console's foreground process group, which job control needs; no termios
int Sysdeps<Ioctl>::operator()(int fd, unsigned long request, void *arg, int *result) {
	if (int e = sysdep<Isatty>(fd))
		return e;
	switch (request) {
		case TIOCGPGRP:
			*(pid_t *)arg = (pid_t)sc(SYS_TCGETPGRP);
			break;
		case TIOCSPGRP:
			sc(SYS_TCSETPGRP, *(const pid_t *)arg);
			break;
		default:
			return EINVAL;
	}
	*result = 0;
	return 0;
}

// shortcut: echo is the only terminal setting (login turns it off for the password); the rest
// reads back as a canonical, signal-generating line discipline and can't be changed
int Sysdeps<Tcgetattr>::operator()(int fd, struct termios *attr) {
	if (int e = sysdep<Isatty>(fd))
		return e;
	memset(attr, 0, sizeof(*attr));
	attr->c_lflag = ICANON | ISIG | (sc(SYS_TTY_ECHO, -1) ? ECHO : 0);
	return 0;
}

int Sysdeps<Tcsetattr>::operator()(int fd, int, const struct termios *attr) {
	if (int e = sysdep<Isatty>(fd))
		return e;
	sc(SYS_TTY_ECHO, (attr->c_lflag & ECHO) ? 1 : 0);
	return 0;
}

int Sysdeps<Pipe>::operator()(int *fds, int flags) {
	return err(sc(SYS_PIPE, fds, flags));
}

int Sysdeps<Dup>::operator()(int fd, int flags, int *newfd) {
	long r = flags & O_CLOEXEC ? sc(SYS_FCNTL, fd, F_DUPFD_CLOEXEC, 0) : sc(SYS_DUP, fd);
	if (r < 0)
		return (int)-r;
	*newfd = (int)r;
	return 0;
}

int Sysdeps<Dup2>::operator()(int fd, int flags, int newfd) {
	return err(sc(SYS_DUP2, fd, newfd, flags));
}

int Sysdeps<Fcntl>::operator()(int fd, int request, va_list args, int *result) {
	switch (request) {
		case F_DUPFD:
		case F_DUPFD_CLOEXEC:
		case F_SETFD:
		case F_SETFL: {
			long r = sc(SYS_FCNTL, fd, request, va_arg(args, int));
			if (r < 0)
				return (int)-r;
			*result = (int)r;
			return 0;
		}
		case F_GETFD:
		case F_GETFL: {
			long r = sc(SYS_FCNTL, fd, request, 0);
			if (r < 0)
				return (int)-r;
			*result = (int)r;
			return 0;
		}
		// shortcut: no record locks; every lock is granted (one process at a time uses a file so far)
		case F_GETLK: {
			struct sys_stat st;
			if (long r = sc(SYS_FSTAT, fd, &st); r < 0)
				return (int)-r;
			va_arg(args, struct flock *)->l_type = F_UNLCK;
			*result = 0;
			return 0;
		}
		case F_SETLK:
		case F_SETLKW: {
			struct sys_stat st;
			*result = 0;
			return err(sc(SYS_FSTAT, fd, &st));
		}
		default:
			return EINVAL;
	}
}

int Sysdeps<Readv>::operator()(int fd, const struct iovec *iovs, int iovc, ssize_t *bytes_read) {
	ssize_t done = 0;
	for (int i = 0; i < iovc; i++) {
		long r = sc(SYS_READ, fd, iovs[i].iov_base, iovs[i].iov_len);
		if (r < 0) {
			if (done > 0)
				break;
			return (int)-r;
		}
		done += r;
		if ((size_t)r < iovs[i].iov_len)
			break;
	}
	*bytes_read = done;
	return 0;
}

int Sysdeps<Writev>::operator()(int fd, const struct iovec *iovs, int iovc, ssize_t *bytes_written) {
	ssize_t done = 0;
	for (int i = 0; i < iovc; i++) {
		long r = sc(SYS_WRITE, fd, iovs[i].iov_base, iovs[i].iov_len);
		if (r < 0) {
			if (done > 0)
				break;
			return (int)-r;
		}
		done += r;
		if ((size_t)r < iovs[i].iov_len)
			break;
	}
	*bytes_written = done;
	return 0;
}

int Sysdeps<Pread>::operator()(int fd, void *buf, size_t n, off_t off, ssize_t *bytes_read) {
	long r = sc(SYS_PREAD, fd, buf, n, off);
	if (r < 0)
		return (int)-r;
	*bytes_read = r;
	return 0;
}

// getentropy, getrandom, arc4random
int Sysdeps<GetEntropy>::operator()(void *buffer, size_t length) {
	return err(sc(SYS_GETRANDOM, buffer, length));
}

int Sysdeps<Pwrite>::operator()(int fd, const void *buf, size_t n, off_t off, ssize_t *bytes_written) {
	long r = sc(SYS_PWRITE, fd, buf, n, off);
	if (r < 0)
		return (int)-r;
	*bytes_written = r;
	return 0;
}

int Sysdeps<ClockGet>::operator()(int clock, time_t *secs, long *nanos) {
	long ns = sc(SYS_CLOCK_GET, clock == CLOCK_REALTIME ? CLOCK_REALTIME : CLOCK_MONOTONIC);
	if (ns < 0)
		return (int)-ns;
	*secs = ns / 1000000000;
	*nanos = ns % 1000000000;
	return 0;
}

int Sysdeps<Sleep>::operator()(time_t *secs, long *nanos) {
	if (*secs < 0 || *nanos < 0 || *nanos >= 1000000000)
		return EINVAL;
	unsigned long ns = *secs >= 18000000000L ? ~0UL : (unsigned long)*secs * 1000000000 + *nanos; // ~570 years at most
	unsigned long left = 0;
	long r = sc(SYS_NANOSLEEP, ns, &left);
	*secs = left / 1000000000;
	*nanos = left % 1000000000;
	return err(r);
}

int Sysdeps<Reboot>::operator()(int cmd) {
	return err(sc(SYS_REBOOT, cmd));
}

int Sysdeps<GetCwd>::operator()(char *buffer, size_t size) {
	return err(sc(SYS_GETCWD, buffer, size));
}

int Sysdeps<Chdir>::operator()(const char *path) {
	return err(sc(SYS_CHDIR, path));
}

int Sysdeps<Rename>::operator()(const char *path, const char *new_path) {
	return err(sc(SYS_RENAME, path, new_path));
}

int Sysdeps<Renameat>::operator()(int olddirfd, const char *old_path, int newdirfd, const char *new_path) {
	if ((old_path[0] != '/' && olddirfd != AT_FDCWD) || (new_path[0] != '/' && newdirfd != AT_FDCWD))
		return ENOSYS; // relative to a directory fd
	return err(sc(SYS_RENAME, old_path, new_path));
}

int Sysdeps<Access>::operator()(const char *path, int mode) {
	return err(sc(SYS_ACCESS, path, mode));
}

// shortcut: AT_EACCESS is ignored (the real ids are checked)
int Sysdeps<Faccessat>::operator()(int dirfd, const char *path, int mode, int) {
	if (path[0] != '/' && dirfd != AT_FDCWD)
		return ENOSYS; // relative to a directory fd
	return err(sc(SYS_ACCESS, path, mode));
}

int Sysdeps<Openat>::operator()(int dirfd, const char *path, int flags, mode_t mode, int *fd) {
	if (path[0] != '/' && dirfd != AT_FDCWD)
		return ENOSYS; // relative to a directory fd
	return sysdep<Open>(path, flags, mode, fd);
}

// there are no symlinks: an existing file is not one
int Sysdeps<Readlink>::operator()(const char *path, void *, size_t, ssize_t *) {
	struct sys_stat st;
	long r = sc(SYS_STAT, path, &st);
	return r < 0 ? (int)-r : EINVAL;
}

int Sysdeps<Uname>::operator()(struct utsname *buf) {
	memset(buf, 0, sizeof(*buf));
	memcpy(buf->sysname, "velos", sizeof("velos"));
	memcpy(buf->nodename, "velos", sizeof("velos"));
	memcpy(buf->release, "22", sizeof("22"));
	memcpy(buf->version, "VEL OS", sizeof("VEL OS"));
	memcpy(buf->machine, "x86_64", sizeof("x86_64"));
	return 0;
}

int Sysdeps<GetHostname>::operator()(char *buffer, size_t bufsize) {
	if (bufsize < sizeof("velos"))
		return ENAMETOOLONG;
	memcpy(buffer, "velos", sizeof("velos"));
	return 0;
}

int Sysdeps<GetRlimit>::operator()(int resource, struct rlimit *limit) {
	limit->rlim_cur = limit->rlim_max = resource == RLIMIT_NOFILE ? 64 // the kernel's FD_MAX
		: resource == RLIMIT_STACK ? 8 << 20 : RLIM_INFINITY;
	return 0;
}

int Sysdeps<Fork>::operator()(pid_t *child) {
	long r = sc(SYS_FORK);
	if (r < 0)
		return (int)-r;
	*child = (pid_t)r;
	return 0;
}

int Sysdeps<Execve>::operator()(const char *path, char *const argv[], char *const envp[]) {
	return err(sc(SYS_EXECVE, path, argv, envp));
}

int Sysdeps<Waitpid>::operator()(pid_t pid, int *status, int flags, struct rusage *ru, pid_t *ret_pid) {
	(void)ru; // shortcut: no resource accounting; wait4 callers get the struct unchanged
	long r = sc(SYS_WAITPID, pid, status, flags);
	if (r < 0)
		return (int)-r;
	*ret_pid = (pid_t)r;
	return 0;
}

int Sysdeps<Kill>::operator()(pid_t pid, int sig) {
	return err(sc(SYS_KILL, pid, sig));
}

int Sysdeps<Sigaction>::operator()(int sig, const struct sigaction *__restrict act,
		struct sigaction *__restrict old) {
	struct sys_sigaction k, k_old;
	if (act != nullptr) {
		k.handler = (uint64_t)act->sa_handler;
		k.mask = to_kernel_mask(&act->sa_mask);
		k.flags = (uint32_t)act->sa_flags | SA_RESTORER;
		k.restorer = (uint64_t)__mlibc_signal_restore;
	}
	long r = sc(SYS_SIGACTION, sig, act != nullptr ? &k : nullptr, old != nullptr ? &k_old : nullptr);
	if (r < 0)
		return (int)-r;
	if (old != nullptr) {
		memset(old, 0, sizeof(*old));
		old->sa_handler = (void (*)(int))k_old.handler;
		old->sa_flags = (int)(k_old.flags & ~(uint64_t)SA_RESTORER);
		from_kernel_mask(k_old.mask, &old->sa_mask);
	}
	return 0;
}

int Sysdeps<Sigprocmask>::operator()(int how, const sigset_t *__restrict set, sigset_t *__restrict retrieve) {
	uint64_t k_set = set != nullptr ? to_kernel_mask(set) : 0, k_old;
	long r = sc(SYS_SIGPROCMASK, how, set != nullptr ? &k_set : nullptr, retrieve != nullptr ? &k_old : nullptr);
	if (r < 0)
		return (int)-r;
	if (retrieve != nullptr)
		from_kernel_mask(k_old, retrieve);
	return 0;
}

// Sockets: mlibc's sockaddr_in, pollfd, flags and socket types have Linux's layout and values,
// which is what the kernel takes.

int Sysdeps<Socket>::operator()(int family, int type, int protocol, int *fd) {
	long r = sc(SYS_SOCKET, family, type, protocol);
	if (r < 0)
		return (int)-r;
	*fd = (int)r;
	return 0;
}

int Sysdeps<Connect>::operator()(int fd, const struct sockaddr *addr, socklen_t len) {
	return err(sc(SYS_CONNECT, fd, addr, len));
}

int Sysdeps<Bind>::operator()(int fd, const struct sockaddr *addr, socklen_t len) {
	return err(sc(SYS_BIND, fd, addr, len));
}

int Sysdeps<Listen>::operator()(int fd, int backlog) {
	return err(sc(SYS_LISTEN, fd, backlog));
}

int Sysdeps<Accept>::operator()(int fd, int *newfd, struct sockaddr *addr, socklen_t *len, int flags) {
	if (flags & ~SOCK_CLOEXEC)
		return EINVAL; // shortcut: accept4 can't make a non-blocking socket; close-on-exec doesn't exist yet
	long r = sc(SYS_ACCEPT, fd, addr, addr != nullptr ? len : nullptr);
	if (r < 0)
		return (int)-r;
	*newfd = (int)r;
	return 0;
}

int Sysdeps<Sendto>::operator()(int fd, const void *buf, size_t size, int flags, const struct sockaddr *addr,
		socklen_t len, ssize_t *sent) {
	long r = sc(SYS_SENDTO, fd, buf, size, flags, addr, len);
	if (r < 0)
		return (int)-r;
	*sent = r;
	return 0;
}

int Sysdeps<Recvfrom>::operator()(int fd, void *buf, size_t size, int flags, struct sockaddr *addr,
		socklen_t *len, ssize_t *received) {
	long r = sc(SYS_RECVFROM, fd, buf, size, flags, addr, addr != nullptr ? len : nullptr);
	if (r < 0)
		return (int)-r;
	*received = r;
	return 0;
}

int Sysdeps<Shutdown>::operator()(int fd, int how) {
	return err(sc(SYS_SHUTDOWN, fd, how));
}

int Sysdeps<Sockname>::operator()(int fd, struct sockaddr *addr, socklen_t max_len, socklen_t *len) {
	*len = max_len;
	return err(sc(SYS_GETSOCKNAME, fd, addr, len));
}

int Sysdeps<Peername>::operator()(int fd, struct sockaddr *addr, socklen_t max_len, socklen_t *len) {
	*len = max_len;
	return err(sc(SYS_GETPEERNAME, fd, addr, len));
}

int Sysdeps<Poll>::operator()(struct pollfd *fds, nfds_t count, int timeout, int *num_events) {
	long r = sc(SYS_POLL, fds, count, timeout);
	if (r < 0)
		return (int)-r;
	*num_events = (int)r;
	return 0;
}

pid_t Sysdeps<GetPid>::operator()() {
	return (pid_t)sc(SYS_GETPID);
}

pid_t Sysdeps<GetPpid>::operator()() {
	return (pid_t)sc(SYS_GETPPID);
}

int Sysdeps<GetPgid>::operator()(pid_t pid, pid_t *pgid) {
	long r = sc(SYS_GETPGID, pid);
	if (r < 0)
		return (int)-r;
	*pgid = (pid_t)r;
	return 0;
}

int Sysdeps<SetPgid>::operator()(pid_t pid, pid_t pgid) {
	return err(sc(SYS_SETPGID, pid, pgid));
}

uid_t Sysdeps<GetUid>::operator()() {
	return (uid_t)sc(SYS_GETUID);
}

uid_t Sysdeps<GetEuid>::operator()() {
	return (uid_t)sc(SYS_GETEUID);
}

gid_t Sysdeps<GetGid>::operator()() {
	return (gid_t)sc(SYS_GETGID);
}

gid_t Sysdeps<GetEgid>::operator()() {
	return (gid_t)sc(SYS_GETEGID);
}

int Sysdeps<SetUid>::operator()(uid_t uid) {
	return err(sc(SYS_SETUID, uid));
}

int Sysdeps<SetGid>::operator()(gid_t gid) {
	return err(sc(SYS_SETGID, gid));
}

} // namespace mlibc
